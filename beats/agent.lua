-- The agent: a chat, and the loop that asks the model, runs the tools it
-- wants and gives it the results until it is done (or reaches the step limit,
-- where Enter on an empty line goes on).
--
-- A chat is a file (/var/lib/beats/<name>.json): the messages in the Messages
-- format, the transcript people see, and what the user allowed for this chat.
-- Each request sends the newest two rounds of tool results in full; older
-- ones keep their first and last lines (old file reads become a note), and
-- the oldest turns go when it all passes ~200 KB.
local bsys = require "bsys"
local conf = require "conf"
local llm = require "llm"
local tools = require "tools"

local M = {}

local MAX_SEND = 200 * 1024
local LOG_MAX = 300

function M.path(name)
	return conf.STATE .. "/" .. (name or "chat") .. ".json"
end

function M.new_chat(name)
	return { name = name or "chat", messages = bsys.array(), log = bsys.array(), allow = {}, made = {},
		tokens = { input = 0, output = 0 }, started = bsys.time() }
end

function M.load(name)
	local f = io.open(M.path(name))
	if f then
		local s = f:read("a")
		f:close()
		local ok, c = pcall(bsys.json_decode, s)
		if ok and type(c) == "table" and type(c.messages) == "table" then
			c.name = name or "chat"
			c.log = c.log or bsys.array()
			c.allow = {}	-- (allowed for the rest of a chat: not after a restart)
			c.made = c.made or {}
			c.tokens = c.tokens or { input = 0, output = 0 }
			return c
		end
	end
	return M.new_chat(name)
end

function M.save(chat)
	if chat.nosave then return end
	bsys.mkdirs(conf.STATE, 448)
	local allow = chat.allow
	chat.allow = nil
	local ok, s = pcall(bsys.json_encode, chat)
	-- kept up to ~1 MB: then the oldest turns go (from a plain question on)
	while ok and #s > 1024 * 1024 and #chat.messages > 2 do
		local cut
		for i = 2, #chat.messages do
			local m = chat.messages[i]
			if m.role == "user" and type(m.content) == "string" then cut = i; break end
		end
		if not cut then break end
		local kept = bsys.array()
		for i = cut, #chat.messages do kept[#kept + 1] = chat.messages[i] end
		chat.messages = kept
		ok, s = pcall(bsys.json_encode, chat)
	end
	chat.allow = allow
	if ok then bsys.writefile(M.path(chat.name), s, 384, 0, 0) end
end

function M.log(chat, kind, text)
	local l = chat.log
	l[#l + 1] = { kind, #text > 4000 and (text:sub(1, 4000) .. " ...") or text }
	while #l > LOG_MAX do table.remove(l, 1) end
end

-- ---- the instructions ----

local function readall(p)
	local f = io.open(p)
	if not f then return nil end
	local s = f:read("a")
	f:close()
	return s
end

function M.system(cfg)
	local s = readall((BEATS_LIB or "/usr/lib/beats") .. "/system.md") or "You are Beats, an AI agent on a small Linux device."
	s = s:gsub("{HOME}", conf.HOME)
	local host = (readall("/etc/hostname") or "beatnux"):gsub("%s+", "")
	local up = (readall("/proc/uptime") or "0"):match("^(%d+)") or "0"
	local mem = readall("/proc/meminfo") or ""
	local free = tonumber(mem:match("MemAvailable:%s*(%d+)")) or 0
	s = s .. string.format("\n\nNow: %s (local time). Device: %s, Linux %s, up %d min, %.1f MB of memory free. " ..
		"You are the model %s, through %s.", os.date("%Y-%m-%d %H:%M %a"), host,
		((readall("/proc/sys/kernel/osrelease") or ""):gsub("%s+", "")), tonumber(up) // 60, free / 1024,
		cfg.model or "?", cfg.service)
	local mine = readall(conf.ETC .. "/BEATS.md")
	if mine and mine:match("%S") then
		s = s .. "\n\nThe owner's instructions (" .. conf.ETC .. "/BEATS.md):\n" .. mine:sub(1, 8000)
	end
	local notes = tools.memory()
	if notes:match("%S") then
		s = s .. "\n\nYour notes from earlier chats (the remember tool):\n" .. notes
	end
	return s
end

-- ---- what goes to the model ----

local function text_of(c)
	if type(c) == "string" then return c end
	local t = {}
	for _, b in ipairs(c or {}) do if b.type == "text" then t[#t + 1] = b.text end end
	return table.concat(t, "\n")
end

local function shorten(s)
	if #s <= 700 then return s end
	return s:sub(1, 350) .. string.format("\n[... %d bytes of old output left out ...]\n", #s - 600) .. s:sub(-250)
end

-- the messages with old tool output shortened, the oldest turns dropped to fit
local function view(chat)
	local msgs = chat.messages
	-- the rounds of tool results, newest last
	local rounds = {}
	for i, m in ipairs(msgs) do
		if m.role == "user" and type(m.content) == "table" then
			for _, b in ipairs(m.content) do
				if b.type == "tool_result" then rounds[#rounds + 1] = i; break end
			end
		end
	end
	local keep_from = rounds[#rounds - 1] or 1
	-- which tool each result answers (old reads become a note)
	local names = {}
	for _, m in ipairs(msgs) do
		if m.role == "assistant" and type(m.content) == "table" then
			for _, b in ipairs(m.content) do
				if b.type == "tool_use" then names[b.id] = b end
			end
		end
	end
	local out = bsys.array()
	for i, m in ipairs(msgs) do
		if i < keep_from and m.role == "user" and type(m.content) == "table" then
			local c = bsys.array()
			for _, b in ipairs(m.content) do
				if b.type == "tool_result" then
					local use = names[b.tool_use_id]
					local t = text_of(b.content)
					if use and (use.name == "read_file" or use.name == "read_guide") and not b.is_error then
						t = "[" .. (use.name == "read_guide" and "the guide" or tostring(use.input.path)) ..
							" was read here; read it again if you need it]"
					else
						t = shorten(t)
					end
					c[#c + 1] = { type = "tool_result", tool_use_id = b.tool_use_id, content = t, is_error = b.is_error }
				else
					c[#c + 1] = b
				end
			end
			out[#out + 1] = { role = "user", content = c }
		else
			out[#out + 1] = m
		end
	end
	-- too big: drop the oldest turns (from a plain user message on)
	local size = #bsys.json_encode(out)
	while size > MAX_SEND and #out > 2 do
		local cut = nil
		for i = 2, #out do
			if out[i].role == "user" and type(out[i].content) == "string" then cut = i; break end
		end
		if not cut then break end
		local kept = bsys.array()
		for i = cut, #out do kept[#kept + 1] = out[i] end
		out = kept
		size = #bsys.json_encode(out)
	end
	return out
end

-- ---- the loop ----

--[[ ask(chat, text, ui, ctl)
  ui: entry(kind, text)  kinds: user ai tool err info ok
      text(delta)        the AI's words as they come
      status(text)       one short line ("" when idle)
      ask(question, can_always) -> 0 no, 1 once, 2 for the rest of the chat
      file(path)         a file was written
  ctl: {fds=, pump=, cancelled=} ]]
function M.ask(chat, text, ui, ctl)
	local cfg = conf.load()
	if not cfg.key and not conf.is_local_host(cfg.host) then
		ui.entry("err", "No API key for " .. cfg.service .. " yet: set one in Beats' settings (Tab) or with `beats key`.")
		return
	end
	if not cfg.model or cfg.model == "" then
		ui.entry("err", "No model chosen: `beats model NAME` or the settings (Tab).")
		return
	end
	if text == "" then
		if not chat.can_continue then return end
		text = "Go on."
	end
	chat.can_continue = nil
	chat.messages[#chat.messages + 1] = { role = "user", content = text }
	M.log(chat, "user", text)
	ui.entry("user", text)
	M.save(chat)

	local system = M.system(cfg)
	local ctx = {
		allow = chat.allow, made = chat.made, read = {}, ctl = ctl,
		ask = function(q, can_always) return ui.ask(q, can_always) end,
		status = function(s) ui.status(s) end,
		file_changed = function(p) if ui.file then ui.file(p) end end,
	}
	local last_sig, same = nil, 0
	local ai_open = false
	local ev = {
		text = function(d)
			if not ai_open then ui.entry("ai", ""); ai_open = true end
			ui.text(d)
		end,
		think = function(n) ui.status(string.format("thinking  %.1f KB", n / 1024)) end,
		tool = function(name) ui.status("using " .. name) end,
		status = function(s) ui.status(s) end,
	}
	for step = 1, cfg.steps do
		ai_open = false
		ui.status(step == 1 and "asking" or "asking again")
		local res, err, stopped = llm.request(cfg, { system = system, messages = view(chat), tools = tools.defs },
			ev, ctl)
		if not res then
			ui.status("")
			if stopped then
				M.log(chat, "info", "stopped")
				ui.entry("info", "stopped")
			else
				M.log(chat, "err", err)
				ui.entry("err", err)
			end
			-- the question stays; drop it from the messages if nothing came of it
			local lastm = chat.messages[#chat.messages]
			if step == 1 and lastm and lastm.role == "user" and lastm.content == text then
				table.remove(chat.messages)
			end
			M.save(chat)
			return
		end
		chat.tokens.input = chat.tokens.input + res.usage.input
		chat.tokens.output = chat.tokens.output + res.usage.output
		chat.last_input = res.usage.input
		local content, uses, words = bsys.array(), {}, {}
		for _, b in ipairs(res.content) do
			if b.type == "tool_use" then uses[#uses + 1] = b end
			if b.type == "text" then words[#words + 1] = b.text end
			if b.type == "tool_use" then
				content[#content + 1] = { type = "tool_use", id = b.id, name = b.name, input = b.input }
			else
				content[#content + 1] = b
			end
		end
		if #content == 0 then content[1] = { type = "text", text = "(no answer)" } end
		chat.messages[#chat.messages + 1] = { role = "assistant", content = content }
		if #words > 0 then M.log(chat, "ai", table.concat(words, "\n")) end
		if #uses == 0 then
			if res.stop == "max_tokens" then
				ui.entry("info", "The answer reached the length limit.")
			end
			if #words == 0 then ui.entry("info", "(no answer)") end
			ui.status("")
			M.save(chat)
			return
		end
		local results = bsys.array()
		local cancelled = false
		for _, u in ipairs(uses) do
			if cancelled or ctl.cancelled() then
				cancelled = true
				results[#results + 1] = { type = "tool_result", tool_use_id = u.id, content = "stopped by the user", is_error = true }
			elseif u.bad then
				results[#results + 1] = { type = "tool_result", tool_use_id = u.id, is_error = true,
					content = res.stop == "max_tokens" and "the call was cut off by the length limit: write less at once"
						or "the arguments weren't valid JSON" }
			else
				local line = tools.summary(u.name, u.input)
				M.log(chat, "tool", line)
				ui.entry("tool", line)
				local out, is_err = tools.run(u.name, u.input, ctx)
				if is_err and type(out) == "string" then
					local first = out:match("^[^\n]*")
					M.log(chat, "err", first)
					ui.entry("err", first)
				end
				results[#results + 1] = { type = "tool_result", tool_use_id = u.id, content = out,
					is_error = is_err and true or nil }
			end
		end
		chat.messages[#chat.messages + 1] = { role = "user", content = results }
		M.save(chat)
		if cancelled or ctl.cancelled() then
			ui.status("")
			M.log(chat, "info", "stopped")
			ui.entry("info", "stopped")
			return
		end
		-- the same call three times in a row: stuck
		local sig = bsys.json_encode({ uses[1].name, uses[1].input })
		if sig == last_sig then same = same + 1 else same, last_sig = 1, sig end
		if same >= 3 then
			ui.status("")
			M.log(chat, "info", "stuck: the same step three times")
			ui.entry("info", "Stopped: it made the same step three times.")
			chat.can_continue = true
			M.save(chat)
			return
		end
	end
	ui.status("")
	chat.can_continue = true
	local msg = "Paused after " .. cfg.steps .. " steps: Enter on an empty line goes on."
	M.log(chat, "info", msg)
	ui.entry("info", msg)
	M.save(chat)
end

-- one tiny request: do the address, the key and the model work?
function M.check(ui, ctl)
	local cfg = conf.load()
	if not cfg.key and not conf.is_local_host(cfg.host) then return false, "no key for " .. cfg.service end
	local t0 = bsys.now()
	local res, err = llm.request(cfg, { system = "Answer in one word.", max_tokens = 64,
		messages = bsys.array({ { role = "user", content = "Say OK." } }) },
		{ status = ui and ui.status }, ctl)
	if not res then return false, err end
	local words = {}
	for _, b in ipairs(res.content) do if b.type == "text" then words[#words + 1] = b.text end end
	return true, string.format("%s answered in %.1f s: %s", cfg.model, (bsys.now() - t0) / 1000,
		(table.concat(words):gsub("%s+", " "):sub(1, 60)))
end

return M
