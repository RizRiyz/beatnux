-- beats serve: the engine under Mainframe's Beats app, over stdin/stdout.
--
-- Lines, a letter, a space, then text with \n and \\ escaped:
--   engine -> app   E kind text   a new transcript entry (user ai tool err info ok)
--                   A text        more of the last entry (the AI's words as they come)
--                   S text        the status line ("" when idle)
--                   Q 0|1 text    a question: 1 if "always in this chat" may be given
--                   B 0|1         busy or not
--                   M text        "service / model" for the title
--                   C             the transcript is starting again (a new chat)
--   app -> engine   ask text      a question (an empty one goes on after a pause)
--                   stop          stop the answer
--                   D 0|1|2       the answer to Q: no, once, always in this chat
--                   new           a new chat
--                   reload        settings changed (sends M again)
local bsys = require "bsys"
local conf = require "conf"
local agent = require "agent"
local tools = require "tools"

local M = {}

local function esc(s)
	return (s:gsub("\\", "\\\\"):gsub("\n", "\\n"):gsub("\r", ""))
end

local function unesc(s)
	return (s:gsub("\\(.)", function(c) return c == "n" and "\n" or c end))
end

local function send(letter, text)
	io.stdout:write(letter, text and (" " .. esc(text)) or "", "\n")
	io.stdout:flush()
end

function M.main(name)
	io.stdout:setvbuf("full")
	tools.setup()
	local chat = agent.load(name)
	local inbuf = ""
	local queue = {}		-- commands that came while busy
	local stop, decision, closed = false, nil, false

	local function title()
		local cfg = conf.load()
		send("M", cfg.service .. " / " .. (cfg.model or "no model"))
	end

	local function replay()
		send("C")
		for _, e in ipairs(chat.log) do send("E", e[1] .. " " .. e[2]) end
		if #chat.log == 0 then
			local cfg = conf.load()
			if not cfg.key and not conf.is_local_host(cfg.host) then
				send("E", "info Set up a service first: Tab opens the settings (service, key, model).")
			end
		end
		for _, e in ipairs(tools.custom_errors) do send("E", "err " .. e) end
	end

	-- read what the app sent; while busy only stop and D matter now
	local function pump(ready)
		if not ready[0] then return end
		local d = bsys.read(0, 4096)
		if d == "" then closed = true; stop = true; return end
		if not d then return end
		inbuf = inbuf .. d
		while true do
			local nl = inbuf:find("\n", 1, true)
			if not nl then break end
			local line = inbuf:sub(1, nl - 1)
			inbuf = inbuf:sub(nl + 1)
			if line == "stop" then stop = true
			elseif line:match("^D %d") then decision = tonumber(line:sub(3, 3))
			else queue[#queue + 1] = line end
		end
	end

	local ctl = { fds = { 0 }, pump = pump, cancelled = function() return stop end }
	local ui = {
		entry = function(kind, text) send("E", kind .. " " .. text) end,
		text = function(d) send("A", d) end,
		status = function(s) send("S", s) end,
		ask = function(q, can_always)
			decision = nil
			send("Q", (can_always and "1 " or "0 ") .. q)
			while decision == nil and not stop do pump(bsys.poll({ 0 }, 1000)) end
			local d = decision or 0
			if d == 2 and not can_always then d = 1 end
			return d
		end,
	}

	-- stdin non-blocking (bsys.read returns nil when nothing is there)
	title()
	replay()
	send("B", "0")
	while not closed do
		if #queue == 0 then pump(bsys.poll({ 0 }, -1)) end
		local line = table.remove(queue, 1)
		if line then
			local verb, rest = line:match("^(%S+) ?(.*)$")
			if verb == "ask" then
				stop = false
				title()
				send("B", "1")
				local ok, err = pcall(agent.ask, chat, unesc(rest or ""), ui, ctl)
				if not ok then send("E", "err Beats failed: " .. tostring(err)) end
				send("S", "")
				send("B", "0")
			elseif verb == "new" then
				chat = agent.new_chat(name)
				agent.save(chat)
				replay()
			elseif verb == "reload" then
				title()
			end
		end
	end
	return 0
end

return M
