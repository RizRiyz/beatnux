-- beats: the command.  With no arguments at a terminal: a chat (the
-- Terminal, or over SSH).  "beats TEXT" asks once (what comes on stdin is
-- attached: dmesg | beats "anything wrong?").  "beats serve" is the engine
-- under Mainframe's Beats app.  The rest are the settings.
local bsys = require "bsys"
local conf = require "conf"

local USAGE = [[
beats                     chat (Ctrl+C stops an answer; /help)
beats TEXT...             ask once (stdin, if piped, is attached)
beats config              the settings
beats service [NAME|URL]  the services, or use one (TokenHub, Layerbeat AI, or an address)
beats url URL             the address (.../v1/messages or .../chat/completions)
beats key                 set this service's API key (typed hidden, or from stdin)
beats model [NAME]        the model in use, or use NAME (added to the list)
beats models [add|rm NAME]  the list Ctrl+M / A,D switch between
beats think on|off        let the model think first (slower)
beats steps N             model turns per question before it pauses (default 40)
beats check               one tiny request: do the address, key and model work?
beats log                 the app's chat;  beats new: start it again
]]

local function say(...) io.stdout:write(...) io.stdout:write("\n") end

local function need_root()
	local _, euid = bsys.getuid()
	if euid ~= 0 and not os.getenv("BEATS_ETC") then	-- (BEATS_ETC: tests, as anyone)
		io.stderr:write("beats: run it as root (it keeps keys only root can read)\n")
		os.exit(1)
	end
end

local function show_config()
	local cfg = conf.load()
	say("service: ", cfg.service)
	say("url:     ", cfg.url)
	say("model:   ", cfg.model or "(none)")
	say("models:  ", table.concat(cfg.models, ", "))
	say("key:     ", conf.key_hint(cfg))
	say("think:   ", cfg.think and "on" or "off")
	say("steps:   ", tostring(cfg.steps))
end

-- "k=v" lines for the app's settings page
local function show_lines()
	local cfg = conf.load()
	local names = {}
	for _, s in ipairs(conf.services) do names[#names + 1] = s.name end
	say("service=", cfg.service)
	say("services=", table.concat(names, ","))
	say("url=", cfg.url)
	say("model=", cfg.model or "")
	say("models=", table.concat(cfg.models, ","))
	say("key=", conf.key_hint(cfg))
	say("think=", cfg.think and "on" or "off")
	say("steps=", tostring(cfg.steps))
end

local function fail(msg)
	io.stderr:write("beats: ", msg, "\n")
	return 1
end

local cmd = arg[1]

if cmd == "serve" then
	need_root()
	return require("serve").main(arg[2] or "chat")
elseif cmd == "config" then
	if arg[2] == "--lines" then show_lines() else show_config() end
	return 0
elseif cmd == "service" then
	need_root()
	local v = table.concat(arg, " ", 2)
	if v == "" then
		local cfg = conf.load()
		for _, s in ipairs(conf.services) do
			say((s.name == cfg.service) and "* " or "  ", s.name, "  ", s.url)
		end
		if conf.service_name(cfg.url) == cfg.host then say("* ", cfg.url) end
		return 0
	end
	for _, s in ipairs(conf.services) do
		if s.name:lower() == v:lower() then v = s.url end
	end
	local ok, why = conf.set_url(v)
	if not ok then return fail(why) end
	show_config()
	return 0
elseif cmd == "url" then
	need_root()
	local ok, why = conf.set_url(arg[2])
	if not ok then return fail(why) end
	return 0
elseif cmd == "key" then
	need_root()
	local key
	if arg[2] then
		return fail("type the key at the prompt (or pipe it in), not on the command line: it would stay in the shell's history")
	elseif bsys.isatty(0) then
		local cfg = conf.load()
		key = bsys.getpass("API key for " .. cfg.service .. " (hidden; empty removes it): ")
	else
		key = io.read("l") or ""
	end
	local ok, why = conf.set_key(key)
	if not ok then return fail(why) end
	say("key: ", conf.key_hint(conf.load()))
	return 0
elseif cmd == "model" then
	if not arg[2] then say(conf.load().model or "(none)") return 0 end
	need_root()
	local ok, why = conf.set_model(arg[2])
	if not ok then return fail(why) end
	return 0
elseif cmd == "models" then
	if arg[2] == "add" and arg[3] then
		need_root()
		local cur = conf.load().model
		local ok, why = conf.set_model(arg[3])
		if ok and cur then conf.set_model(cur) end
		if not ok then return fail(why) end
	elseif arg[2] == "rm" and arg[3] then
		need_root()
		local ok, why = conf.remove_model(arg[3])
		if not ok then return fail(why) end
	elseif arg[2] == "next" or arg[2] == "prev" then
		need_root()
		say(conf.next_model(arg[2] == "prev" and -1 or 1))
		return 0
	end
	local cfg = conf.load()
	for _, m in ipairs(cfg.models) do say(m == cfg.model and "* " or "  ", m) end
	return 0
elseif cmd == "think" then
	need_root()
	if arg[2] ~= "on" and arg[2] ~= "off" then return fail("think on|off") end
	conf.set("think", arg[2])
	return 0
elseif cmd == "steps" then
	need_root()
	local n = math.tointeger(tonumber(arg[2] or ""))
	if not n or n < 1 or n > 200 then return fail("steps 1..200") end
	conf.set("steps", tostring(n))
	return 0
elseif cmd == "check" then
	need_root()
	local agent = require "agent"
	local ok, msg = agent.check(nil, { fds = {}, cancelled = function() return false end })
	say(ok and "ok: " or "failed: ", msg)
	return ok and 0 or 1
elseif cmd == "log" then
	need_root()
	local agent = require "agent"
	local chat = agent.load(arg[2] or "chat")
	for _, e in ipairs(chat.log) do
		local k, t = e[1], e[2]
		say(k == "user" and "> " or k == "tool" and "  - " or k == "err" and "  ! " or "", t)
	end
	return 0
elseif cmd == "new" then
	need_root()
	os.remove(require("agent").path(arg[2] or "chat"))
	return 0
elseif cmd == "help" or cmd == "-h" or cmd == "--help" then
	io.stdout:write(USAGE)
	return 0
end

need_root()
return require("cli").main(arg)
