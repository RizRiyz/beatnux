-- Beats' tools, and what keeps them safe.
--
-- The agent works as the user "beats" (uid 900, home /home/beats): its
-- commands run as that user, so Linux itself stops them changing the system,
-- reading root's files or (a firewall rule for that uid) reaching the local
-- network.  What needs more asks the person on the device: a command as root,
-- changing a file outside its home, a root-only file, a local-network address,
-- a screenshot.  The secrets (keys, the Wi-Fi passwords, SSH keys, Beats' own
-- settings) are never given out, asked or not.
local bsys = require "bsys"
local conf = require "conf"

local M = {}
local UID, HOME = conf.UID, conf.HOME

M.defs = {
	{ name = "run",
	  description = "Run a shell command (BusyBox sh; Linux on this device) as the unprivileged user beats, " ..
		"in its home " .. HOME .. ". It can read most of the system and write its home and /tmp; it can't " ..
		"reach the local network. Set root=true only for a command that must change the system: the user " ..
		"approves it on the device. No input: commands that wait for typing fail. Returns the exit status " ..
		"and the output (stdout and stderr). Time limit: timeout seconds (default 60, at most 600).",
	  input_schema = { type = "object", properties = {
		command = { type = "string" },
		timeout = { type = "integer" },
		root = { type = "boolean" } }, required = { "command" } } },
	{ name = "read_file",
	  description = "Read a text file. A relative path is in " .. HOME .. ". Long files: offset (the first line, " ..
		"from 1) and limit (lines).",
	  input_schema = { type = "object", properties = {
		path = { type = "string" }, offset = { type = "integer" }, limit = { type = "integer" } },
		required = { "path" } } },
	{ name = "write_file",
	  description = "Write a whole text file (made, or replaced), folders made as needed. Your home, /tmp and " ..
		"new apps in /data/apps need no approval; other places ask the user. A .lua file is syntax-checked.",
	  input_schema = { type = "object", properties = {
		path = { type = "string" }, content = { type = "string" } }, required = { "path", "content" } } },
	{ name = "edit_file",
	  description = "Change part of a text file: old_text (exactly as in the file, once, unless all=true) " ..
		"becomes new_text. Read the file first.",
	  input_schema = { type = "object", properties = {
		path = { type = "string" }, old_text = { type = "string" }, new_text = { type = "string" },
		all = { type = "boolean" } }, required = { "path", "old_text", "new_text" } } },
	{ name = "web_fetch",
	  description = "Get a web page as text (its title, words and first links) or an API's answer (JSON, text) " ..
		"as it is, following redirects; up to 256 KB. There is no search engine: use addresses you know. " ..
		"Local-network addresses ask the user first.",
	  input_schema = { type = "object", properties = {
		url = { type = "string" }, raw = { type = "boolean" } }, required = { "url" } } },
	{ name = "screenshot",
	  description = "Look at the device's screen (320x240) now. The user approves each one.",
	  input_schema = { type = "object", properties = {} } },
	{ name = "read_guide",
	  description = "The guide to writing apps and games for Mainframe (the desktop) in Lua: read it before " ..
		"writing, changing or explaining an app.",
	  input_schema = { type = "object", properties = { topic = { type = "string", enum = { "lua-apps" } } } } },
	{ name = "remember",
	  description = "Keep a short note for later chats (the user's preferences, facts about this device). " ..
		"replace=true replaces all the notes with text.",
	  input_schema = { type = "object", properties = {
		text = { type = "string" }, replace = { type = "boolean" } }, required = { "text" } } },
}

-- the files the tools never touch (and the agent's user can't read)
local SECRET = { "/etc/beats", conf.STATE, "/var/lib/beats", "/data/.beats", "/etc/shadow", "/etc/gshadow", "/etc/wifi.conf",
	"/etc/wifi.conf.new", "/etc/wifi-eap.conf", "/etc/wifi-ap.conf", "/etc/wifi-share", "/etc/dropbear",
	"/root/.ssh", "/proc/kcore", "/dev" }
M.SECRET = SECRET

local function under(p, dir)
	return p == dir or p:sub(1, #dir + 1) == dir .. "/"
end

local function secret(p)
	for _, s in ipairs(SECRET) do if under(p, s) then return true end end
	return p:match("^/proc/%d+/environ$") or p:match("^/proc/self/environ$") or p:match("^/proc/%d+/mem$")
end

-- the real path: symlinks resolved as far as the path exists
local function resolve(path)
	if type(path) ~= "string" or path == "" then return nil, "no path" end
	if path:sub(1, 1) ~= "/" then path = HOME .. "/" .. path end
	local full = bsys.realpath(path)
	if full then return full end
	local dir, name = path:match("^(.*)/([^/]+)$")
	if not dir or name == "." or name == ".." then return nil, "not a file path" end
	if dir == "" then dir = "/" end
	local d, err = resolve(dir)
	if not d then return nil, err end
	return (d == "/" and "" or d) .. "/" .. name
end

local function as_beats(fn, ...)
	bsys.seteuid(UID)
	local r = table.pack(pcall(fn, ...))
	bsys.seteuid(0)
	if not r[1] then error(r[2], 0) end
	return table.unpack(r, 2, r.n)
end

-- ---- a command, as beats or root ----

local fw_done = false
-- the agent's user can't reach the local network (DNS still works)
local function firewall()
	if fw_done then return end
	fw_done = true
	local pid, fd = bsys.spawn({ "nft", "list", "table", "inet", "beats" }, {})
	if not pid then return end
	while bsys.read(fd) ~= "" do bsys.poll({ fd }, 200) end
	bsys.close(fd)
	if bsys.wait(pid, true) == 0 then return end
	local rules = ([[
table inet beats {
	chain out {
		type filter hook output priority 0; policy accept;
		meta skuid %d udp dport 53 accept
		meta skuid %d tcp dport 53 accept
		meta skuid %d ip daddr { 127.0.0.0/8, 10.0.0.0/8, 172.16.0.0/12, 192.168.0.0/16, 169.254.0.0/16, 100.64.0.0/10 } reject
		meta skuid %d ip6 daddr { ::1, fc00::/7, fe80::/10 } reject
	}
}
]]):format(UID, UID, UID, UID)
	pid, fd = bsys.spawn({ "nft", "-f", "/proc/self/fd/3" }, { fd3 = rules })
	if not pid then return end
	while bsys.read(fd) ~= "" do bsys.poll({ fd }, 200) end
	bsys.close(fd)
	bsys.wait(pid, true)
end

-- the agent's user and its home
function M.setup()
	bsys.mkdirs(HOME, 448, UID, UID)
	local st = bsys.stat(HOME)
	if st and st.uid ~= UID then bsys.chown(HOME, UID, UID) end
	bsys.mkdirs(conf.STATE, 448)
	-- the secrets: root only, so the agent's commands can't read them
	for _, p in ipairs({ "/etc/wifi.conf", "/etc/wifi-eap.conf", "/etc/wifi-ap.conf", "/etc/wifi-share",
		conf.ETC .. "/keys" }) do
		local s = bsys.stat(p)
		if s and s.mode & 63 ~= 0 then bsys.chmod(p, s.mode & 448) end
	end
end

local ENV = { "PATH=/usr/bin:/bin:/usr/sbin:/sbin:/data/bin", "HOME=" .. HOME, "USER=beats", "LOGNAME=beats",
	"SHELL=/bin/sh", "TERM=dumb", "LANG=C.UTF-8", "TZ=" .. (os.getenv("TZ") or "") }

-- run(cmd, {root=, timeout=s, max=bytes}, ctl, ev) -> code, output, why (timeout/stopped)
function M.sh(cmd, o, ctl)
	o = o or {}
	if not o.root then firewall() end
	local env = {}
	for _, e in ipairs(ENV) do env[#env + 1] = e end
	if o.root then env[3] = "HOME=/root"; env[4] = "USER=root"; env[5] = "LOGNAME=root" end
	local pid, fd = bsys.spawn({ "/bin/sh", "-c", cmd }, {
		uid = not o.root and UID or nil, gid = not o.root and UID or nil,
		cwd = o.cwd or (o.root and "/root" or HOME), env = env,
		nproc = not o.root and 48 or nil, fsize = 64 * 1024 * 1024 })
	if not pid then return -1, "can't start it: " .. tostring(fd) end
	local max = o.max or 65536
	local head, tail, total = {}, "", 0
	local headn = 0
	local deadline = bsys.now() + (o.timeout or 60) * 1000
	local why
	while true do
		if ctl and ctl.cancelled() then why = "stopped"; break end
		if bsys.now() > deadline then why = "timeout"; break end
		local fds = { fd }
		for _, x in ipairs(ctl and ctl.fds or {}) do fds[#fds + 1] = x end
		local ready = bsys.poll(fds, 250)
		if ctl and ctl.pump then ctl.pump(ready) end
		if ready[fd] then
			local c = bsys.read(fd, 16384)
			if c == "" then break end
			if c then
				total = total + #c
				if headn < max // 4 then
					head[#head + 1] = c
					headn = headn + #c
				else
					tail = tail .. c
					if #tail > max then tail = tail:sub(-max * 3 // 4) end
				end
			end
		end
	end
	if why then bsys.kill(-pid, 9) end
	bsys.close(fd)
	local code = bsys.wait(pid, true)
	local out = table.concat(head)
	if tail ~= "" then
		local shown = #out + #tail
		if total > shown then
			out = out .. string.format("\n[... %d bytes left out ...]\n", total - shown) .. tail
		else
			out = out .. tail
		end
	end
	return code, out, why
end

-- ---- tools ----

-- ask the person (ctx.ask returns 0 no, 1 once, 2 for the rest of the chat)
local function allowed(ctx, kind, question)
	if ctx.allow[kind] then return true end
	local d = ctx.ask(question, kind ~= "screenshot")
	if d == 2 then ctx.allow[kind] = true end
	return d >= 1
end

local T = {}

function T.run(inp, ctx)
	local cmd = inp.command
	if type(cmd) ~= "string" or cmd:match("^%s*$") then return "no command", true end
	local root = inp.root == true
	if root and not allowed(ctx, "root", "Run as root:\n" .. cmd) then
		return "The user refused to run this as root. Don't try another way around it.", true
	end
	local t = math.tointeger(inp.timeout) or 60
	t = math.max(1, math.min(t, 600))
	ctx.status((root and "root: " or "running: ") .. cmd:gsub("%s+", " "):sub(1, 60))
	local code, out, why = M.sh(cmd, { root = root, timeout = t }, ctx.ctl)
	if why == "stopped" then return "stopped by the user", true end
	local head = why == "timeout" and ("stopped after " .. t .. " s (the time limit)") or ("exit " .. tostring(code))
	if code ~= 0 and not root and out:find("[Pp]ermission denied") then
		head = head .. " (as the user beats: root=true if it must change the system)"
	end
	return head .. "\n" .. (out ~= "" and out or "(no output)"), code ~= 0
end

local function read_ok(ctx, p)
	if secret(p) then return false, "That file is private (keys, passwords or Beats' own settings)." end
	local st = bsys.stat(p)
	if not st then return false, "No such file: " .. p end
	if st.type == "dir" then return false, p .. " is a folder: use run with ls" end
	if as_beats(bsys.access, p, "r") then return true end
	if not allowed(ctx, "read", "Read a file only root can read:\n" .. p) then
		return false, "The user refused to show that file."
	end
	return true
end

function T.read_file(inp, ctx)
	local p, err = resolve(inp.path)
	if not p then return err, true end
	local ok, why = read_ok(ctx, p)
	if not ok then return why, true end
	local data, e = bsys.readfile(p, 4 * 1024 * 1024)
	if not data then return "can't read " .. p .. ": " .. tostring(e), true end
	if data:find("\0", 1, true) then return p .. " isn't a text file (" .. #data .. " bytes)", true end
	local off = math.max(1, math.tointeger(inp.offset) or 1)
	local lim = math.tointeger(inp.limit)
	local lines, n, out, size = 0, 0, {}, 0
	local cut = false
	for line in (data .. (data:sub(-1) == "\n" and "" or "\n")):gmatch("(.-)\n") do
		lines = lines + 1
		if lines >= off and (not lim or n < lim) then
			if size + #line > 60000 then cut = true; break end
			out[#out + 1] = line
			n = n + 1
			size = size + #line + 1
		end
	end
	local text = table.concat(out, "\n")
	if cut or (lim and off + n - 1 < lines) or off > 1 then
		text = text .. string.format("\n[lines %d-%d of %d%s]", off, off + n - 1, lines,
			cut and "; more: offset" or "")
	end
	ctx.read[p] = true
	return text ~= "" and text or "(empty file)"
end

local function write_ok(ctx, p, exists)
	if secret(p) then return false, "That file is private: Beats can't change it." end
	if under(p, HOME) or under(p, "/tmp") or ctx.made[p] then return true end
	if not exists and under(p, "/data/apps") then return true end
	if under(p, "/proc") or under(p, "/sys") then return false, "Not with a file tool: use run (root=true)." end
	local q = (exists and "Change " or "Make ") .. p
	if not allowed(ctx, "write", q) then return false, "The user refused that change." end
	return true
end

-- every write leaves room: a quarter of a small disk, 1 MB of a big one
local function free_enough(p, n)
	local dir = p:match("^(.*)/[^/]*$")
	local free, total = bsys.statvfs(dir ~= "" and dir or "/")
	if not free then return true end
	local keep = math.max(128 * 1024, math.min(1024 * 1024, total // 4))
	if free - n < keep then
		return false, string.format("not enough space there (%d KB free; Beats leaves %d KB)", free // 1024, keep // 1024)
	end
	return true
end

local function lua_check(p, content)
	if not p:match("%.lua$") then return "" end
	local f, err = load(content, "=" .. p:match("[^/]*$"), "t")
	if f then return " (Lua: no syntax errors)" end
	return "\nLua syntax error: " .. tostring(err)
end

local function save(ctx, p, content)
	local st = bsys.stat(p)
	local exists = st ~= nil
	if exists and st.type ~= "file" then return false, p .. " isn't a file" end
	local ok, why = write_ok(ctx, p, exists)
	if not ok then return false, why end
	ok, why = free_enough(p, #content)
	if not ok then return false, why end
	local dir = p:match("^(.*)/[^/]*$")
	local mine = under(p, HOME)
	if dir ~= "" and not bsys.stat(dir) then
		local okd, e = bsys.mkdirs(dir, 493, mine and UID or -1, mine and UID or -1)
		if not okd then return false, "can't make " .. dir .. ": " .. tostring(e) end
	end
	local uid = (not exists and mine) and UID or -1
	local okw, e = bsys.writefile(p, content, nil, uid, uid)
	if not okw then return false, "can't write " .. p .. ": " .. tostring(e) end
	if not exists then ctx.made[p] = true end
	ctx.wrote = (ctx.wrote or 0) + 1
	ctx.file_changed(p)
	return true, exists
end

function T.write_file(inp, ctx)
	local p, err = resolve(inp.path)
	if not p then return err, true end
	if type(inp.content) ~= "string" then return "no content", true end
	if #inp.content > 2 * 1024 * 1024 then return "too big (2 MB at most)", true end
	local ok, info = save(ctx, p, inp.content)
	if not ok then return info, true end
	return (info and "replaced " or "wrote ") .. p .. " (" .. #inp.content .. " bytes)" .. lua_check(p, inp.content)
end

function T.edit_file(inp, ctx)
	local p, err = resolve(inp.path)
	if not p then return err, true end
	local old, new = inp.old_text, inp.new_text
	if type(old) ~= "string" or old == "" or type(new) ~= "string" then return "old_text and new_text, please", true end
	local okr, why = read_ok(ctx, p)
	if not okr then return why, true end
	local data, e = bsys.readfile(p, 4 * 1024 * 1024)
	if not data then return "can't read " .. p .. ": " .. tostring(e), true end
	local count, at = 0, 1
	while true do
		local s, f = data:find(old, at, true)
		if not s then break end
		count = count + 1
		at = f + 1
	end
	if count == 0 then return "old_text isn't in " .. p .. " (read it again: it must match exactly)", true end
	if count > 1 and not inp.all then
		return "old_text is in " .. p .. " " .. count .. " times: give more of the text around it, or all=true", true
	end
	local out, pos = {}, 1
	while true do
		local s, f = data:find(old, pos, true)
		if not s then break end
		out[#out + 1] = data:sub(pos, s - 1)
		out[#out + 1] = new
		pos = f + 1
		if not inp.all then break end
	end
	out[#out + 1] = data:sub(pos)
	local content = table.concat(out)
	local ok, info = save(ctx, p, content)
	if not ok then return info, true end
	return "changed " .. p .. (count > 1 and (" (" .. count .. " places)") or "") .. lua_check(p, content)
end

-- ---- the web ----

local ENT = { amp = "&", lt = "<", gt = ">", quot = '"', apos = "'", nbsp = " ", mdash = "-", ndash = "-",
	hellip = "...", rsquo = "'", lsquo = "'", rdquo = '"', ldquo = '"', copy = "(c)" }

local function utf8c(n)
	local ok, c = pcall(utf8.char, n)
	return ok and c or "?"
end

local function entities(s)
	return (s:gsub("&(#?[xX]?)(%w+);", function(h, v)
		if h == "#" then return utf8c(tonumber(v) or 63) end
		if h == "#x" or h == "#X" then return utf8c(tonumber(v, 16) or 63) end
		return ENT[v] or ("&" .. v .. ";")
	end))
end

local function page_text(html, base)
	local title = html:match("<[Tt][Ii][Tt][Ll][Ee][^>]*>(.-)</[Tt][Ii][Tt][Ll][Ee]>")
	local s = html:gsub("<!%-%-.-%-%->", "")
	for _, tag in ipairs({ "script", "style", "noscript", "svg", "head", "template" }) do
		s = s:gsub("<" .. tag .. "[%s>].-</" .. tag .. ">", " ")
		s = s:gsub("<" .. tag:upper() .. "[%s>].-</" .. tag:upper() .. ">", " ")
	end
	local links, seen = {}, {}
	for href0, text0 in s:gmatch("<[aA]%s[^>]-href%s*=%s*[\"']([^\"']+)[\"'][^>]*>(.-)</[aA]>") do
		local href, text = href0, text0
		if #links >= 25 then break end
		text = entities(text:gsub("<[^>]*>", "")):gsub("%s+", " "):match("^%s*(.-)%s*$")
		if text ~= "" and not href:match("^#") and not href:match("^javascript:") and not seen[href] then
			seen[href] = true
			if href:match("^/") then href = (base:match("^(%a+://[^/]+)") or "") .. href end
			links[#links + 1] = text:sub(1, 60) .. " -> " .. href
		end
	end
	s = s:gsub("<[Bb][Rr][^>]*>", "\n")
	s = s:gsub("</?[PpDdLlHhTtUuOo][%w]*[^>]*>", "\n")
	s = s:gsub("<[^>]*>", "")
	s = entities(s)
	s = s:gsub("[ \t\r]+", " "):gsub(" ?\n[ \n]*", "\n"):match("^%s*(.-)%s*$")
	local out = {}
	if title then out[#out + 1] = "Title: " .. entities(title):gsub("%s+", " ") end
	out[#out + 1] = s:sub(1, 24000) .. (#s > 24000 and "\n[... the rest of the page left out]" or "")
	if #links > 0 then out[#out + 1] = "\nLinks:\n" .. table.concat(links, "\n") end
	return table.concat(out, "\n")
end

function T.web_fetch(inp, ctx)
	local url = inp.url
	if type(url) ~= "string" or not url:match("^https?://[^%s]+$") then return "an http:// or https:// address, please", true end
	local host = conf.host(url)
	local lan = conf.is_local_host(host)
	if lan and not allowed(ctx, "lan", "Open an address on your local network:\n" .. url) then
		return "The user refused to open that local address.", true
	end
	ctx.status("fetching " .. host)
	local q = "'" .. url:gsub("'", "'\\''") .. "'"
	local cmd = "curl -sS -L --max-redirs 5 --max-filesize 262144 -m 30 -A 'Mozilla/5.0 (Beats on Beatnux)' " ..
		"-w '\\n@@beats-http %{http_code} %{url_effective} %{content_type}\\n' " .. q
	-- as beats (the firewall keeps it off the local network), or root once allowed
	local code, out, why = M.sh(cmd, { root = lan, timeout = 35, max = 300000 }, ctx.ctl)
	if why == "stopped" then return "stopped by the user", true end
	local body, hc, eff, ct = out:match("^(.*)\n@@beats%-http (%d+) (%S*) ?([^\n]*)\n?$")
	if not body then
		local msg = out:gsub("%s+", " "):sub(1, 200)
		if not lan and code == 7 then msg = msg .. " (if it points into the local network: Beats can't go there without asking)" end
		return "couldn't fetch it: " .. msg, true
	end
	hc = tonumber(hc)
	local head = "HTTP " .. hc .. (eff ~= "" and eff ~= url and (" (from " .. eff .. ")") or "") .. "\n"
	if not inp.raw and (ct:find("html") or (ct == "" and body:find("<html", 1, true))) then
		return head .. page_text(body, eff ~= "" and eff or url), hc >= 400 or hc == 0
	end
	if body:find("\0", 1, true) then return head .. "(not text: " .. ct .. ", " .. #body .. " bytes)", hc >= 400 end
	if #body > 40000 then body = body:sub(1, 40000) .. "\n[... cut at 40 KB]" end
	return head .. body, hc >= 400 or hc == 0
end

function T.screenshot(inp, ctx)
	if not allowed(ctx, "screenshot", "Show the screen to the AI (it may show private things)?") then
		return "The user refused the screenshot.", true
	end
	local f = io.open("/dev/fb0", "rb")
	if not f then return "can't read the screen (/dev/fb0)", true end
	local px = f:read(320 * 240 * 2)
	f:close()
	if not px or #px < 320 * 240 * 2 then return "the screen didn't read", true end
	local png = bsys.png565(px, 320, 240, 640)
	return { { type = "text", text = "The screen now (320x240)." },
		{ type = "image", source = { type = "base64", media_type = "image/png", data = bsys.base64(png) } } }
end

function T.read_guide(inp, ctx)
	local f = io.open((BEATS_LIB or "/usr/lib/beats") .. "/lua-apps.md")
	if not f then return "the guide isn't installed", true end
	local s = f:read("a")
	f:close()
	return s
end

M.MEMORY = conf.STATE .. "/memory.md"

function M.memory()
	local f = io.open(M.MEMORY)
	if not f then return "" end
	local s = f:read("a")
	f:close()
	return s
end

function T.remember(inp, ctx)
	if type(inp.text) ~= "string" or inp.text == "" then return "no text", true end
	local s = inp.replace and inp.text or (M.memory() .. "- " .. inp.text:gsub("\n", " ") .. "\n")
	if #s > 4096 then return "the notes would pass 4 KB: replace them with a shorter version (replace=true)", true end
	bsys.mkdirs(conf.STATE, 448)
	local ok, e = bsys.writefile(M.MEMORY, s, 384, 0, 0)
	if not ok then return "can't save: " .. tostring(e), true end
	return "noted"
end

-- ---- your own tools: /etc/beats/tools/*.lua ----
-- each returns {name=, description=, input_schema=, run=function(input, ctx)
-- return text [, is_error] end}; ctx.ask(question) and ctx.sh(cmd, {root=})
-- are there.  They run as root, inside Beats: only root's own files count
M.custom_errors = {}
local function load_custom()
	local dir = conf.ETC .. "/tools"
	local names = bsys.listdir(dir)
	if not names then return end
	table.sort(names)
	for _, n in ipairs(names) do
		local p = dir .. "/" .. n
		local st = bsys.stat(p)
		if n:match("%.lua$") and st and st.type == "file" then
			if st.uid ~= 0 or st.mode & 18 ~= 0 then
				M.custom_errors[#M.custom_errors + 1] = n .. ": not loaded (must be root's and not writable by others)"
			else
				local ok, t = pcall(dofile, p)
				if ok and type(t) == "table" and type(t.name) == "string" and type(t.run) == "function" and not T[t.name] then
					M.defs[#M.defs + 1] = { name = t.name, description = t.description or t.name,
						input_schema = t.input_schema or { type = "object", properties = {} } }
					T[t.name] = function(inp, ctx) return t.run(inp, ctx) end
				else
					M.custom_errors[#M.custom_errors + 1] = n .. ": " .. (ok and "needs name and run" or tostring(t))
				end
			end
		end
	end
end
load_custom()

-- a line for the transcript: what the tool is doing
function M.summary(name, inp)
	local function s(v) return tostring(v or ""):gsub("%s+", " "):sub(1, 120) end
	if name == "run" then return (inp.root and "# " or "$ ") .. s(inp.command) end
	if name == "read_file" then return "read " .. s(inp.path) end
	if name == "write_file" then return "write " .. s(inp.path) end
	if name == "edit_file" then return "edit " .. s(inp.path) end
	if name == "web_fetch" then return "fetch " .. s(inp.url) end
	if name == "read_guide" then return "read the app guide" end
	if name == "remember" then return "remember: " .. s(inp.text) end
	return name
end

-- run(name, input, ctx) -> content (a string or blocks), is_error
function M.run(name, inp, ctx)
	local f = T[name]
	if not f then return "there is no tool " .. tostring(name), true end
	if type(inp) ~= "table" then inp = {} end
	ctx.sh = function(cmd, o) return M.sh(cmd, o, ctx.ctl) end
	local ok, out, err = pcall(f, inp, ctx)
	if not ok then return "the tool failed: " .. tostring(out), true end
	return out, err
end

return M
