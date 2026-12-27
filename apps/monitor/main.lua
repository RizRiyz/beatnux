-- Monitor: CPU, memory, battery, Wi-Fi and the processes, live.
-- Enter on Processes lists them; there O changes the order, X twice stops one.
-- Reads /proc and /sys every 2 s, only while it is on the screen.

local EVERY, SLOW_EVERY = 2000, 3      -- ms; Wi-Fi and the disk every 3rd time

local function read(path)
  local f = io.open(path)
  if not f then return nil end
  local s = f:read("a")
  f:close()
  return s
end

local function num(path) return tonumber((read(path) or ""):match("%-?%d+")) end

local function run(cmd)
  local f = io.popen(cmd .. " 2>/dev/null")
  if not f then return "" end
  local s = f:read("a")
  f:close()
  return s
end

local function mb(kb)
  if kb >= 1024 * 1024 then return string.format("%.1f GB", kb / 1048576) end
  if kb >= 1024 then return string.format("%.1f MB", kb / 1024) end
  return string.format("%d KB", kb)
end

local function ago(s)
  s = math.floor(s)
  local d, h, m = s // 86400, s % 86400 // 3600, s % 3600 // 60
  if d > 0 then return string.format("%dd %dh %dm", d, h, m) end
  if h > 0 then return string.format("%dh %dm", h, m) end
  return string.format("%dm %ds", m, s % 60)
end

-- ---- the numbers ----

local cpu_last                          -- { busy, total } at the last look
local cpu_pct = 0

local function cpu()
  local u, n, s, i, w, q, sq, st = (read("/proc/stat") or ""):match(
    "^cpu%s+(%d+)%s+(%d+)%s+(%d+)%s+(%d+)%s+(%d+)%s+(%d+)%s+(%d+)%s+(%d+)")
  if not u then return end
  local idle = tonumber(i) + tonumber(w)
  local total = idle + tonumber(u) + tonumber(n) + tonumber(s) + tonumber(q) + tonumber(sq) + tonumber(st)
  if cpu_last and total > cpu_last.total then
    cpu_pct = math.floor(100 * ((total - idle) - cpu_last.busy) / (total - cpu_last.total) + 0.5)
  end
  cpu_last = { busy = total - idle, total = total }
end

local mem = {}

local function memory()
  local m = read("/proc/meminfo") or ""
  local function kb(k) return tonumber(m:match(k .. ":%s+(%d+)")) or 0 end
  mem.total, mem.avail = kb("MemTotal"), kb("MemAvailable")
  mem.swap, mem.swap_free = kb("SwapTotal"), kb("SwapFree")
end

local sys = { wifi = "...", addr = "", disk = "" }

local function slow()
  local out = run("beat-wlan status; echo @; ip -4 -o addr show wlan0; echo @; df -k /data | tail -1")
  local w, a, d = out:match("^(.-)\n?@\n(.-)\n?@\n(.*)$")
  w = (w or ""):gsub("\n.*", "")
  local name, dbm = w:match("^joined%s+(.-)%s+(%-?%d+) dBm")
  if name and w:find("no link", 1, true) then
    sys.wifi = "looking for " .. name
  elseif name then
    local word = tonumber(dbm) >= -55 and "strong" or tonumber(dbm) >= -67 and "good"
      or tonumber(dbm) >= -75 and "fair" or "weak"
    sys.wifi = string.format("%s, %s (%s dBm)", name, word, dbm)
  else
    sys.wifi = w ~= "" and w or "off"
  end
  sys.addr = (a or ""):match("inet%s+([%d%.]+)") or "none"
  local size, used, free = (d or ""):match("%S+%s+(%d+)%s+(%d+)%s+(%d+)")
  sys.disk = size and string.format("%s free of %s", mb(tonumber(free)), mb(tonumber(size))) or "no card"
end

local function battery()
  if num("/sys/class/power_supply/usb/online") == 1 then return "on USB" end
  local pct = num("/sys/class/power_supply/battery/capacity")
  return pct and (pct .. " %") or "measuring..."
end

-- ---- the processes ----

local procs, last_ticks, last_total = {}, {}, nil
local order = "cpu"                     -- or "memory", "name"
local ORDERS = { cpu = "memory", memory = "name", name = "cpu" }
local me = tonumber((read("/proc/self/stat") or ""):match("^(%d+)"))
local parent = tonumber((read("/proc/self/stat") or ""):match("^%d+ %b() %S+ (%d+)"))

local function processes()
  local now, ticks, list = {}, {}, {}
  local total = cpu_last and cpu_last.total or 0
  local dt = last_total and total - last_total or 0
  for line in run("cat /proc/[0-9]*/stat"):gmatch("[^\n]+") do
    local pid, name, rest = line:match("^(%d+) (%b()) (.*)$")
    if pid then
      local f = {}
      for x in rest:gmatch("%S+") do f[#f + 1] = x end
      -- rest starts at field 3 (state): utime 14, stime 15, vsize 23, rss 24
      local vsize = tonumber(f[21]) or 0
      if vsize > 0 then                 -- (kernel threads have none)
        pid = tonumber(pid)
        local t = (tonumber(f[12]) or 0) + (tonumber(f[13]) or 0)
        ticks[pid] = t
        local pct = 0
        if dt > 0 and last_ticks[pid] then pct = math.floor(100 * (t - last_ticks[pid]) / dt + 0.5) end
        list[#list + 1] = { pid = pid, name = name:sub(2, -2), rss = (tonumber(f[22]) or 0) * 4,
          cpu = pct, state = f[1] }
      end
    end
  end
  last_ticks, last_total = ticks, total
  table.sort(list, function(a, b)
    if order == "cpu" and a.cpu ~= b.cpu then return a.cpu > b.cpu end
    if order ~= "name" and a.rss ~= b.rss then return a.rss > b.rss end
    if a.name ~= b.name then return a.name < b.name end
    return a.pid < b.pid
  end)
  procs = list
end

-- ---- the pages ----

local main = ui.page{ title = "Monitor", hint = "Enter  processes     Esc  close" }

main:label{ x = 10, y = 8, text = "CPU", size = 12, color = "dim" }
local cpu_bar = main:bar{ x = 52, y = 11, w = 180, h = 8, max = 100 }
local cpu_text = main:label{ x = 242, y = 6, text = "", size = 14 }
main:label{ x = 10, y = 30, text = "RAM", size = 12, color = "dim" }
local ram_bar = main:bar{ x = 52, y = 33, w = 180, h = 8, max = 1000 }
local ram_text = main:label{ x = 242, y = 28, text = "", size = 14 }

local ROWS = { "Memory", "Swap", "Battery", "Wi-Fi", "Address", "SD card", "Up for", "Load", "Processes" }

local proc_page

main:list{
  y = 52,
  count = #ROWS,
  row = function(i)
    local r = ROWS[i]
    if r == "Memory" then
      return r, mem.total and (mb(mem.avail) .. " free of " .. mb(mem.total)) or "", "list"
    elseif r == "Swap" then
      if not mem.swap or mem.swap == 0 then return r, "off", "loop" end
      return r, mb(mem.swap - mem.swap_free) .. " used of " .. mb(mem.swap), "loop"
    elseif r == "Battery" then return r, battery(), "charge"
    elseif r == "Wi-Fi" then return r, sys.wifi, "wifi"
    elseif r == "Address" then return r, sys.addr, "home"
    elseif r == "SD card" then return r, sys.disk, "save"
    elseif r == "Up for" then
      return r, ago(tonumber((read("/proc/uptime") or "0"):match("^[%d%.]+")) or 0), "bell"
    elseif r == "Load" then
      return r, ((read("/proc/loadavg") or ""):match("^(%S+ %S+ %S+)") or ""), "eye"
    else
      return r, tostring(#procs > 0 and #procs or ""), "play"
    end
  end,
  pick = function(i)
    if ROWS[i] == "Processes" then proc_page() end
  end,
}

local function show_numbers()
  cpu_bar:set(cpu_pct)
  cpu_text:set(cpu_pct .. " %")
  if mem.total and mem.total > 0 then
    local used = mem.total - mem.avail
    ram_bar:set(math.floor(1000 * used / mem.total))
    ram_text:set(mb(used))
  end
end

local plist, armed, shown_procs

local function proc_row(i)
  local p = procs[i]
  local d = string.format("%s  %d%%", mb(p.rss), p.cpu)
  return string.format("%s  %d", p.name, p.pid), d, p.state == "R" and "play" or "file"
end

local function can_stop(p)
  if p.pid == 1 then return false, "init can't be stopped" end
  if p.pid == me then return false, "that's this app: Esc closes it" end
  if p.pid == parent or p.name == "mainframe" then return false, "Mainframe can't be stopped from here" end
  return true
end

proc_page = function()
  shown_procs = true
  plist = ui.page{ title = "Processes", hint = "O  order: CPU     X  stop     Esc  back" }
  plist:list{
    empty = "Reading...",
    count = function() return #procs end,
    row = proc_row,
  }
  plist.on_key = function(name)
    local i = plist:selected()
    if name ~= "x" then armed = nil end
    if name == "o" then
      order = ORDERS[order]
      plist:hint("O  order: " .. (order == "cpu" and "CPU" or order) .. "     X  stop     Esc  back")
      processes()
      plist:refresh()
      plist:select(1)
      return true
    elseif name == "x" and i then
      local p = procs[i]
      local ok, why = can_stop(p)
      if not ok then plist:news(why) armed = nil return true end
      if armed == p.pid then
        armed = nil
        os.execute("kill " .. p.pid)
        plist:news("Asked " .. p.name .. " (" .. p.pid .. ") to stop")
      else
        armed = p.pid
        plist:news("X again stops " .. p.name .. " (" .. p.pid .. ")")
      end
      return true
    end
  end
  plist.back = function() shown_procs = false end
  processes()
  ui.show(plist)
  plist:select(1)
end

local tick = 0
local function refresh()
  if not app.shown() then return end
  cpu()
  memory()
  if tick % SLOW_EVERY == 0 then
    slow()
    if not shown_procs then processes() end   -- (for the count)
  end
  tick = tick + 1
  show_numbers()
  if shown_procs then
    -- keep the chosen process chosen as the order changes
    local sel = plist:selected()
    local pid = sel and procs[sel] and procs[sel].pid
    processes()
    plist:refresh()
    if pid then
      for i, p in ipairs(procs) do if p.pid == pid then plist:select(i) break end end
    end
  else
    main:refresh()
  end
end

cpu()
memory()
processes()
refresh()
ui.every(EVERY, refresh)
ui.show(main)
