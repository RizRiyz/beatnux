-- Beats at a terminal: a chat, or one question.
local bsys = require "bsys"
local conf = require "conf"
local agent = require "agent"
local tools = require "tools"

local M = {}

local tty = bsys.isatty(1)
local function c(code, s) return tty and ("\27[" .. code .. "m" .. s .. "\27[0m") or s end
local out = io.stdout

local function ui_for(state)
	local status_shown = false
	local function clear_status()
		if status_shown and tty then out:write("\r\27[K") end
		status_shown = false
	end
	return {
		entry = function(kind, text)
			clear_status()
			if state.ai_open then out:write("\n") state.ai_open = false end
			if kind == "user" then return end	-- (they just typed it)
			if kind == "ai" then
				state.ai_open = true
				out:write(text)
			elseif kind == "tool" then
				out:write(c("2", "  - " .. text), "\n")
			elseif kind == "err" then
				out:write(c("31", "  ! " .. text), "\n")
			else
				out:write(c("2", text), "\n")
			end
			out:flush()
		end,
		text = function(d)
			clear_status()
			out:write((d:gsub("%*%*", "")))
			out:flush()
		end,
		status = function(s)
			if not tty or state.ai_open then return end
			if s == "" then clear_status() return end
			out:write("\r\27[K", c("2", "  " .. s:sub(1, 70)))
			out:flush()
			status_shown = true
		end,
		ask = function(q, can_always)
			clear_status()
			if state.ai_open then out:write("\n") state.ai_open = false end
			out:write(c("33", "? " .. q:gsub("\n", "\n  ")), "\n")
			local f = io.open("/dev/tty", "r")
			if not f then
				out:write(c("2", "  (no terminal to ask on: refused)"), "\n")
				return 0
			end
			local prompt = can_always and "  Allow? y once, a always in this chat, N no: " or "  Allow? y yes, N no: "
			out:write(prompt)
			out:flush()
			local line = f:read("l") or ""
			f:close()
			line = line:lower()
			if line == "y" or line == "yes" then return 1 end
			if can_always and (line == "a" or line == "always") then return 2 end
			return 0
		end,
	}
end

local function ctl_sigint()
	local stop = false
	return {
		fds = {},
		pump = function() if bsys.sigint() then stop = true end end,
		cancelled = function()
			if bsys.sigint() then stop = true end
			return stop
		end,
		reset = function() stop = false; bsys.sigint() end,
	}
end

local HELP = [[
/new       start a new chat         /model [NAME]  show or switch the model
/models    the list (/model NAME)   /think on|off  thinking first
/tokens    what this chat used      /quit          leave (or Ctrl+D)
Ctrl+C stops an answer; an empty line goes on after a pause.]]

local function chat_loop()
	local cfg = conf.load()
	local chat = agent.load("term")
	out:write(c("1", "Beats"), c("2", "  " .. cfg.service .. " / " .. (cfg.model or "no model") ..
		"   /help  Ctrl+D leaves"), "\n")
	if not cfg.key and not conf.is_local_host(cfg.host) then
		out:write(c("33", "No API key yet: run `beats key` first."), "\n")
	end
	for _, e in ipairs(tools.custom_errors) do out:write(c("31", "  ! " .. e), "\n") end
	if #chat.messages > 0 then
		out:write(c("2", "(going on with the last chat: /new starts again)"), "\n")
	end
	bsys.trap_sigint(true)
	local ctl = ctl_sigint()
	while true do
		local line = bsys.readline(c("36", "> "))
		if line == nil then out:write("\n") break end
		if line == "\3" then out:write("\n") goto continue end
		line = line:match("^%s*(.-)%s*$")
		if line == "/quit" or line == "/exit" then break end
		if line == "/help" then out:write(HELP, "\n") goto continue end
		if line == "/new" then
			chat = agent.new_chat("term")
			agent.save(chat)
			out:write(c("2", "new chat"), "\n")
			goto continue
		end
		if line == "/tokens" then
			out:write(c("2", string.format("this chat: %d in, %d out; the last request sent %d",
				chat.tokens.input, chat.tokens.output, chat.last_input or 0)), "\n")
			goto continue
		end
		if line:match("^/think") then
			local v = line:match("^/think%s+(%a+)")
			if v == "on" or v == "off" then conf.set("think", v) end
			out:write(c("2", "thinking: " .. (conf.load().think and "on" or "off")), "\n")
			goto continue
		end
		if line == "/models" or line == "/model" then
			local cf = conf.load()
			for _, m in ipairs(cf.models) do out:write(c("2", (m == cf.model and "* " or "  ") .. m), "\n") end
			goto continue
		end
		if line:match("^/model%s") then
			local ok, why = conf.set_model(line:match("^/model%s+(%S+)"))
			out:write(c("2", ok and ("model: " .. conf.load().model) or why), "\n")
			goto continue
		end
		if line:match("^/") then out:write(c("2", "unknown: /help"), "\n") goto continue end
		if line == "" and not chat.can_continue then goto continue end
		do
			ctl.reset()
			local state = {}
			agent.ask(chat, line, ui_for(state), ctl)
			if state.ai_open then out:write("\n") end
		end
		::continue::
	end
	return 0
end

function M.main(args)
	tools.setup()
	if #args == 0 then
		if not bsys.isatty(0) then
			io.stderr:write("beats: a question, please (beats TEXT), or run it at a terminal\n")
			return 2
		end
		return chat_loop()
	end
	local q = table.concat(args, " ")
	if not bsys.isatty(0) then
		local data = io.read(65537) or ""
		if #data > 65536 then data = data:sub(1, 65536) .. "\n[... cut at 64 KB]" end
		if data ~= "" then q = q .. "\n\n<stdin>\n" .. data .. "\n</stdin>" end
	end
	local chat = agent.new_chat("once")
	chat.nosave = true
	bsys.trap_sigint(true)
	local state = {}
	agent.ask(chat, q, ui_for(state), ctl_sigint())
	if state.ai_open then out:write("\n") end
	return 0
end

return M
