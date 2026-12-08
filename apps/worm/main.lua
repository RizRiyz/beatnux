-- Worm: steer the worm to the apples; it grows with each one.
-- Running into a wall or itself ends the round.  WASD (or the arrows) steer,
-- Enter starts, P pauses, Esc leaves.

local CELL, COLS, ROWS, TOP = 8, 40, 26, 16

local head = gfx.sprite({
  ".####.",
  "######",
  "#o##o#",
  "######",
  "######",
  ".####.",
}, { ["#"] = pal.green, o = pal.black })

local apple = gfx.sprite({
  "..#...",
  ".rrr..",
  "rrrrr.",
  "rrrrr.",
  ".rrr..",
  "......",
}, { ["#"] = pal.brown, r = pal.red })

local worm, dir, want, apple_at, step, wait, score, state
local best = (store.load() or {}).best or 0

local function free_cell()
  while true do
    local c = { x = math.random(0, COLS - 1), y = math.random(0, ROWS - 1) }
    local clear = true
    for _, s in ipairs(worm) do
      if s.x == c.x and s.y == c.y then clear = false break end
    end
    if clear then return c end
  end
end

local function new_round()
  worm = { { x = 12, y = 13 }, { x = 11, y = 13 }, { x = 10, y = 13 } }
  dir, want = { x = 1, y = 0 }, { x = 1, y = 0 }
  apple_at = free_cell()
  step, wait, score = 0.12, 0, 0
  state = "play"
end

local function turn(dx, dy)
  if dx ~= -dir.x or dy ~= -dir.y then want = { x = dx, y = dy } end
end

function key_event(name, down)
  if not down then return end
  if name == "w" or name == "up" then turn(0, -1)
  elseif name == "s" or name == "down" then turn(0, 1)
  elseif name == "a" or name == "left" then turn(-1, 0)
  elseif name == "d" or name == "right" then turn(1, 0)
  elseif name == "p" and (state == "play" or state == "paused") then
    state = state == "play" and "paused" or "play"
  elseif (name == "enter" or name == "space") and (state == "ready" or state == "over") then
    new_round()
  end
end

local function move()
  dir = want
  local h = worm[1]
  local n = { x = h.x + dir.x, y = h.y + dir.y }
  if n.x < 0 or n.y < 0 or n.x >= COLS or n.y >= ROWS then state = "over" end
  for i = 1, #worm - 1 do
    if worm[i].x == n.x and worm[i].y == n.y then state = "over" end
  end
  if state == "over" then
    if score > best then best = score; store.save({ best = best }) end
    return
  end
  table.insert(worm, 1, n)
  if n.x == apple_at.x and n.y == apple_at.y then
    score = score + 1
    step = math.max(0.05, step * 0.96)
    apple_at = free_cell()
  else
    table.remove(worm)
  end
end

function update(dt)
  if state ~= "play" then return end
  wait = wait + dt
  while wait >= step and state == "play" do
    wait = wait - step
    move()
  end
end

local function centre(y, s, c, scale)
  scale = scale or 1
  gfx.text((gfx.width - #s * 6 * scale) // 2, y, s, c, scale)
end

function draw()
  gfx.clear(pal.navy)
  gfx.fill(0, 0, gfx.width, TOP - 2, pal.black)
  gfx.text(4, 3, "Score " .. (score or 0), pal.white)
  local b = "Best " .. best
  gfx.text(gfx.width - #b * 6 - 4, 3, b, pal.yellow)
  if state == "ready" then
    centre(70, "WORM", pal.green, 4)
    centre(130, "Enter  play", pal.white)
    centre(146, "WASD  steer     P  pause     Esc  leave", pal.lightgray)
    return
  end
  gfx.draw(apple, apple_at.x * CELL + 1, TOP + apple_at.y * CELL + 1)
  for i = #worm, 2, -1 do
    local s = worm[i]
    gfx.fill(s.x * CELL + 1, TOP + s.y * CELL + 1, CELL - 2, CELL - 2, i % 2 == 0 and pal.green or pal.darkgreen)
  end
  local h = worm[1]
  gfx.draw(head, h.x * CELL + 1, TOP + h.y * CELL + 1)
  if state == "paused" then
    centre(100, "Paused", pal.white, 2)
    centre(124, "P  go on", pal.lightgray)
  elseif state == "over" then
    centre(90, "Game over", pal.white, 3)
    centre(124, "Score " .. score .. (score == best and score > 0 and "  (best!)" or ""), pal.yellow)
    centre(144, "Enter  again     Esc  leave", pal.lightgray)
  end
end

new_round()
state = "ready"
