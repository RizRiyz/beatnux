-- Beats' settings: the service (its address), the model, the key.
--
-- /etc/beats/config   key=value lines, readable by all: url, think, steps,
--                     max_tokens, and per service (by host) model@HOST and
--                     models@HOST (the list to switch between)
-- /etc/beats/keys     HOST=KEY lines, root only (0600): each service keeps its
--                     own key, so a key only ever goes to the service it was
--                     entered for
local bsys = require "bsys"

local M = {}

-- the agent's home (its work) and Beats' state (the chats, its notes: root
-- only) go on the SD card when there is one: the root's flash is small
local function data_mounted()
	local f = io.open("/proc/mounts")
	if not f then return false end
	local s = f:read("a")
	f:close()
	return s:find(" /data ", 1, true) ~= nil
end
local card = data_mounted()

M.ETC = os.getenv("BEATS_ETC") or "/etc/beats"
M.STATE = os.getenv("BEATS_STATE") or (card and "/data/.beats" or "/var/lib/beats")
M.UID = 900			-- the user the agent's commands run as
M.HOME = card and "/data/beats" or "/home/beats"

M.services = {
	{ name = "TokenHub", url = "https://tokenhub-intl.tencentcloudmaas.com/v1/messages",
	  model = "hy4-flash", more = { "deepseek/deepseek-flash", "deepseek-v4.1-flash-1017" } },
	{ name = "Layerbeat AI", url = "https://ai.layerbeat.com/v1/chat/completions",
	  model = "deepseek-v4.1-flash", more = { "deepseek-v4.1-flash-uncensored" } },
}

local function read_kv(path)
	local t, order = {}, {}
	local f = io.open(path)
	if not f then return t, order end
	for line in f:lines() do
		local k, v = line:match("^%s*([^=#%s][^=]-)%s*=%s*(.-)%s*$")
		if k then
			if t[k] == nil then order[#order + 1] = k end
			t[k] = v
		end
	end
	f:close()
	return t, order
end

local function write_kv(path, t, mode)
	local keys = {}
	for k in pairs(t) do keys[#keys + 1] = k end
	table.sort(keys)
	local out = {}
	for _, k in ipairs(keys) do
		if t[k] ~= nil and t[k] ~= "" then out[#out + 1] = k .. "=" .. t[k] end
	end
	bsys.mkdirs(M.ETC, 493)
	local ok, err = bsys.writefile(path, table.concat(out, "\n") .. "\n", mode, 0, 0)
	if not ok then error("can't save " .. path .. ": " .. tostring(err), 0) end
end

function M.host(url)
	return (url or ""):match("^%a+://([^/?#]+)") or ""
end

-- a private or local address: http:// is allowed only there (a server on your
-- own network, like Ollama or llama.cpp)
function M.is_local_host(host)
	host = (host or ""):lower():gsub(":%d+$", ""):gsub("^%[(.*)%]$", "%1")
	if host == "localhost" or host:match("%.local$") or host:match("%.lan$") or host:match("%.home$") then
		return true
	end
	local a, b = host:match("^(%d+)%.(%d+)%.%d+%.%d+$")
	a, b = tonumber(a), tonumber(b)
	if a then
		return a == 10 or a == 127 or (a == 192 and b == 168) or (a == 172 and b >= 16 and b <= 31)
			or (a == 169 and b == 254) or (a == 100 and b >= 64 and b <= 127)
	end
	if host:find(":") then	-- IPv6
		return host == "::1" or host:match("^f[cd]") ~= nil or host:match("^fe[89ab]") ~= nil
	end
	return not host:find("%.")	-- a bare name: on the local network
end

function M.check_url(url)
	if type(url) ~= "string" or url:find("[%s\"\\]") then return false, "not an address" end
	local scheme, host = url:match("^(%a+)://([^/?#]+)")
	if not scheme then return false, "an address starts with https://" end
	scheme = scheme:lower()
	if scheme == "https" then return true end
	if scheme == "http" and M.is_local_host(host) then return true end
	if scheme == "http" then
		return false, "http:// only on your own network (the key would travel unencrypted); use https://"
	end
	return false, "an address starts with https://"
end

function M.oai(url)
	return (url or ""):find("/chat/completions", 1, true) ~= nil
end

function M.service_name(url)
	for _, s in ipairs(M.services) do
		if M.host(s.url) == M.host(url) then return s.name end
	end
	return M.host(url)
end

local function split(s)
	local t = {}
	for item in (s or ""):gmatch("[^,]+") do
		local m = item:match("^%s*(.-)%s*$")
		if m ~= "" then t[#t + 1] = m end
	end
	return t
end

function M.load()
	local c = read_kv(M.ETC .. "/config")
	local cfg = {
		url = c.url or M.services[1].url,
		think = c.think == "on",
		steps = tonumber(c.steps) or 40,
		max_tokens = tonumber(c.max_tokens) or 8192,
		raw = c,
	}
	cfg.host = M.host(cfg.url)
	cfg.service = M.service_name(cfg.url)
	local preset
	for _, s in ipairs(M.services) do
		if M.host(s.url) == cfg.host then preset = s end
	end
	cfg.models = split(c["models@" .. cfg.host])
	cfg.model = c["model@" .. cfg.host]
	if (not cfg.model or cfg.model == "") and preset then cfg.model = preset.model end
	if #cfg.models == 0 and preset then
		cfg.models = { preset.model }
		for _, m in ipairs(preset.more or {}) do cfg.models[#cfg.models + 1] = m end
	end
	if cfg.model and cfg.model ~= "" then
		local has = false
		for _, m in ipairs(cfg.models) do has = has or m == cfg.model end
		if not has then table.insert(cfg.models, 1, cfg.model) end
	end
	-- the key: only root can read it
	local keys = read_kv(M.ETC .. "/keys")
	cfg.key = keys[cfg.host]
	if cfg.key == "" then cfg.key = nil end
	return cfg
end

local function save_raw(c)
	write_kv(M.ETC .. "/config", c, 420)
end

function M.set(name, value)
	local c = read_kv(M.ETC .. "/config")
	c[name] = value
	save_raw(c)
end

function M.set_url(url)
	local ok, why = M.check_url(url)
	if not ok then return false, why end
	M.set("url", url)
	return true
end

function M.set_model(model)
	if type(model) ~= "string" or not model:match("^[%w%._:/@%-]+$") then return false, "not a model name" end
	local cfg = M.load()
	local c = read_kv(M.ETC .. "/config")
	c["model@" .. cfg.host] = model
	local has = false
	for _, m in ipairs(cfg.models) do has = has or m == model end
	if not has then cfg.models[#cfg.models + 1] = model end
	c["models@" .. cfg.host] = table.concat(cfg.models, ",")
	save_raw(c)
	return true
end

function M.remove_model(model)
	local cfg = M.load()
	if model == cfg.model then return false, "that one is in use" end
	local left = {}
	for _, m in ipairs(cfg.models) do if m ~= model then left[#left + 1] = m end end
	local c = read_kv(M.ETC .. "/config")
	c["models@" .. cfg.host] = table.concat(left, ",")
	save_raw(c)
	return true
end

function M.next_model(dir)
	local cfg = M.load()
	if #cfg.models < 2 then return cfg.model end
	local i = 1
	for k, m in ipairs(cfg.models) do if m == cfg.model then i = k end end
	i = (i - 1 + (dir or 1)) % #cfg.models + 1
	M.set_model(cfg.models[i])
	return cfg.models[i]
end

function M.set_key(key)
	key = (key or ""):match("^%s*(.-)%s*$")
	if key:find("[%s\"\\]") then return false, "a key has no spaces or quotes" end
	local cfg = M.load()
	local keys = read_kv(M.ETC .. "/keys")
	keys[cfg.host] = key ~= "" and key or nil
	write_kv(M.ETC .. "/keys", keys, 384)
	return true
end

-- the key as it may be shown: its last 4 characters
function M.key_hint(cfg)
	if not cfg.key then return "none" end
	return "..." .. cfg.key:sub(-4)
end

return M
