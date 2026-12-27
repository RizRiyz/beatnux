-- Calculator: the keys type the symbol printed on them, so no Fn is needed
-- (W E R = 1 2 3, S D F = 4 5 6, Z X C = 7 8 9, Space = 0, O + I - A * G /,
-- T ( Y ), V % (remainder), H ^ (power), . the point).  Fn still works.
-- Enter works it out, del deletes, Q clears, P puts in the last answer,
-- Tab switches decimal / hex / binary (hex digits: Shift + A-F).

local KEYS = {
  w = "1", e = "2", r = "3", s = "4", d = "5", f = "6", z = "7", x = "8", c = "9",
  space = "0", o = "+", i = "-", a = "*", g = "/", t = "(", y = ")", v = "%", h = "^",
  dot = ".",
}
local BASES = { "dec", "hex", "bin" }
local NAMES = { dec = "DEC", hex = "HEX", bin = "BIN" }
local HISTORY = 5

local saved = store.load() or {}
local history = saved.history or {}      -- { { expr =, result = } }, newest last
local base = saved.base or "dec"
local expr = ""
local ans                                -- the last answer, a number

local function save() store.save({ history = history, base = base }) end

-- ---- numbers as text ----

local function int_of(x)
  if x ~= x or x == math.huge or x == -math.huge then return nil end
  if math.type(x) == "integer" then return x end
  if x == math.floor(x) and math.abs(x) < 2^53 then return math.tointeger(x) end
end

local function in_base(n, b)             -- an integer in hex or binary
  local neg = n < 0
  if neg then n = -n end
  local s
  if b == "hex" then
    s = "0x" .. string.format("%X", n)
  else
    local d = {}
    repeat d[#d + 1] = tostring(n % 2); n = n // 2 until n == 0
    s = "0b" .. string.reverse(table.concat(d))
  end
  return neg and "-" .. s or s
end

local function show(x, b)
  b = b or base
  local n = int_of(x)
  if b ~= "dec" and n then return in_base(n, b) end
  if n then return tostring(n) end
  if x ~= x then return "not a number" end
  if x == math.huge then return "too big" end
  if x == -math.huge then return "-too big" end
  return (string.format("%.10g", x):gsub("e%+?", "e"))
end

-- ---- working it out: + - * / % ^, brackets, unary minus ----

local function tokens(s)
  local t, i = {}, 1
  while i <= #s do
    local ch = s:sub(i, i)
    if ch == " " then
      i = i + 1
    elseif s:sub(i, i + 2) == "ans" then
      if not ans then return nil, "no answer yet" end
      t[#t + 1] = { k = "n", v = ans }; i = i + 3
    elseif ch:match("[%+%-%*/%%%^%(%)]") then
      t[#t + 1] = { k = ch }; i = i + 1
    else
      local num, v
      if base == "hex" then
        num = s:match("^%x+", i); v = num and tonumber(num, 16)
      elseif base == "bin" then
        num = s:match("^[01]+", i); v = num and tonumber(num, 2)
      else
        num = s:match("^%d*%.?%d+", i) or s:match("^%d+%.?", i); v = num and tonumber(num)
      end
      if not v then return nil, "can't read \"" .. ch .. "\"" end
      t[#t + 1] = { k = "n", v = v }; i = i + #num
    end
  end
  return t
end

local function exact(r, f)               -- whole numbers stay whole until they would wrap
  if math.type(r) == "integer" and math.abs(f) >= 2^62 then return f end
  return r
end

local function evaluate(s)
  local t, err = tokens(s)
  if not t then return nil, err end
  if #t == 0 then return nil end
  local p = 1
  local function peek() return t[p] and t[p].k end
  local sum
  local function atom()
    local k = peek()
    if k == "n" then p = p + 1; return t[p - 1].v end
    if k == "-" then p = p + 1; return -atom() end
    if k == "+" then p = p + 1; return atom() end
    if k == "(" then
      p = p + 1
      local v = sum()
      if peek() ~= ")" then error("a ) is missing", 0) end
      p = p + 1
      return v
    end
    error(k and ("\"" .. k .. "\" in the wrong place") or "not finished", 0)
  end
  local function power()                 -- right to left: 2^3^2 = 2^9
    local v = atom()
    if peek() == "^" then
      p = p + 1
      local e = power()
      local r = v ^ e
      local iv, ie = int_of(v), int_of(e)
      if iv and ie and ie >= 0 and math.abs(r) < 2^53 then r = math.tointeger(r) or r end
      return r
    end
    return v
  end
  local function product()
    local v = power()
    while peek() == "*" or peek() == "/" or peek() == "%" do
      local op = peek(); p = p + 1
      local r = power()
      if op == "*" then v = exact(v * r, (v + 0.0) * r)
      elseif r == 0 then error(op == "/" and "can't divide by 0" or "remainder of 0", 0)
      elseif op == "/" then
        v = v / r
        if base ~= "dec" then v = math.tointeger(v // 1) or v // 1 end   -- whole numbers in hex/bin
      else v = math.fmod(v, r) end
    end
    return v
  end
  sum = function()
    local v = product()
    while peek() == "+" or peek() == "-" do
      local op = peek(); p = p + 1
      local r = product()
      if op == "+" then v = exact(v + r, (v + 0.0) + r) else v = exact(v - r, (v + 0.0) - r) end
    end
    return v
  end
  local ok, v = pcall(function()
    local v = sum()
    if p <= #t then error(peek() == ")" and "one ) too many" or "\"" .. peek() .. "\" in the wrong place", 0) end
    return v
  end)
  if not ok then return nil, v end
  return v
end

-- ---- the page ----

local page = ui.page{ title = "Calculator",
  hint = "Enter  =    del  back    Q  clear    P  ans    Tab  base" }

local lines = {}
for i = 1, HISTORY do
  lines[i] = page:label{ x = 12, y = 4 + (i - 1) * 19, text = "", size = 14, color = "dim", w = 296 }
end
local base_label = page:label{ x = 274, y = 102, text = "", size = 12, color = "accent" }
local expr_label = page:label{ x = 12, y = 118, text = "", size = 20, w = 296 }
local result_label = page:label{ x = 12, y = 146, text = "", size = 20, color = "accent", w = 296 }
local other_label = page:label{ x = 12, y = 174, text = "", size = 12, color = "dim", w = 296 }

local function others(v)                 -- the answer in the other two bases
  local n = int_of(v)
  if not n then return "" end
  local out = {}
  for _, b in ipairs(BASES) do
    if b ~= base then out[#out + 1] = show(n, b) end
  end
  return table.concat(out, "    ")
end

local function redraw()
  for i = 1, HISTORY do
    local h = history[#history - HISTORY + i]
    lines[i]:set(h and (h.expr .. "  =  " .. h.result) or "")
  end
  base_label:set(NAMES[base])
  expr_label:set(expr == "" and "0" or expr .. "_")
  local v, err = evaluate(expr)
  if v then
    result_label:set("= " .. show(v))
    other_label:set(others(v))
  else
    result_label:set("")
    other_label:set("")
  end
end

local function enter()
  if expr == "" then return end
  local v, err = evaluate(expr)
  if not v then page:news(err or "not finished") return end
  local text = show(v)
  history[#history + 1] = { expr = expr, result = text }
  while #history > 50 do table.remove(history, 1) end
  ans = v
  expr = ""
  save()
  redraw()
  result_label:set("= " .. text)
  other_label:set(others(v))
end

local function type_text(s)
  if #expr < 60 then expr = expr .. s end
  redraw()
end

page.on_key = function(name, char)
  if name == "enter" then enter() return true end
  if name == "backspace" or name == "delete" then
    expr = expr:sub(-3) == "ans" and expr:sub(1, -4) or expr:sub(1, -2)
    redraw()
    return true
  end
  if name == "tab" then
    for i, b in ipairs(BASES) do
      if b == base then base = BASES[i % #BASES + 1] break end
    end
    expr = ""
    save()
    redraw()
    page:news("Numbers now in " .. ({ dec = "decimal", hex = "hex: Shift + A-F for the letters", bin = "binary" })[base])
    return true
  end
  -- Fn (or a computer's keyboard) types the symbol itself
  if char and char:match("^[%d%+%-%*/%%%^%(%)%.]$") then type_text(char) return true end
  -- hex digits: capitals A-F
  if base == "hex" and char and char:match("^[A-F]$") then type_text(char) return true end
  if name == "q" then expr = "" redraw() return true end
  if name == "p" then
    if ans then type_text("ans") else page:news("No answer yet") end
    return true
  end
  local k = KEYS[name]
  if k then type_text(k) return true end
end

redraw()
ui.show(page)
page:news("Keys type the symbols printed on them: no Fn needed")
