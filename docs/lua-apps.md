# Lua apps and games for Mainframe

Write an app or a game as a few Lua files, put the folder on the SD card, and
it shows up in Mainframe's launcher. Nothing to build or flash.

```
/data/apps/worm/          an app is a folder
    app.lua               what it is (the launcher reads this)
    main.lua              the program
    save.dat              what store.save() keeps (made for you)
    ...                   anything else it needs: sprites, more .lua files
```

Apps in `/data/apps` (the SD card) are yours. The ones that come with Beatnux
live in `/usr/share/mainframe/apps` (Calculator, Monitor, Notes and Worm: read them, they are short).
The launcher picks up a new folder when you go back to it.

Lua is 5.5 (`lua` on the command line is the same interpreter).

## app.lua

```lua
return {
  name = "Worm",      -- in the launcher and the status bar (up to 23 characters)
  kind = "game",      -- "game" (gfx, keys, a loop) or "app" (pages, lists, text); default "app"
  fps = 30,           -- games: frames a second, 1-60 (default 30)
  icon = "play",      -- optional, see Icons
}
```

`app.lua` is read with nothing but plain Lua values: no functions run there.

## A game

```lua
local x, y = 150, 100

function update(dt)                 -- dt: seconds since the last frame
  if key.down("a") then x = x - 120 * dt end
  if key.down("d") then x = x + 120 * dt end
  if key.down("w") then y = y - 120 * dt end
  if key.down("s") then y = y + 120 * dt end
end

function draw()
  gfx.clear(pal.navy)
  gfx.fill(x, y, 16, 16, pal.yellow)
  gfx.text(4, 4, "WASD to move", pal.white)
end
```

Mainframe calls `update(dt)` then `draw()` once a frame, at the game's `fps`.
While the game is not on screen they are not called at all (it uses no CPU in
the background); it carries on where it was when you come back. A game draws
into its own picture; at the end of each frame only the rows that changed go to
the screen, so small moving things are cheap and a 16x16 sprite moves at 60 fps.

The screen for a game is `gfx.width` x `gfx.height` (320 x 224: the status bar
takes the top 16 rows). (0, 0) is the top left.

Optional functions a game can have:

| Function | Called |
|---|---|
| `init()` | once, after main.lua ran |
| `update(dt)`, `draw()` | every frame |
| `key_event(name, down)` | at once, for each key pressed (`down` true) or let go (false) |
| `back()` | when Esc is pressed: return `true` to stay (to pause, say); otherwise the game closes |
| `on_close()` | before it closes, however it closes: save here |

### gfx

Colours are numbers: `rgb(255, 128, 0)`, `rgb("#ff8000")`, or one of the 16 in
`pal`: `black white red orange yellow green darkgreen cyan blue navy purple pink
brown gray darkgray lightgray` (also `pal[1]` to `pal[16]`).

| Call | Does |
|---|---|
| `gfx.clear([c])` | the whole screen in c (black) |
| `gfx.pixel(x, y, c)` | one pixel |
| `gfx.line(x0, y0, x1, y1, c)` | a line |
| `gfx.rect(x, y, w, h, c)` / `gfx.fill(x, y, w, h, c)` | a box's outline / a filled box |
| `gfx.circle(x, y, r, c [, filled])` | a circle |
| `gfx.text(x, y, text, c [, scale])` | text in the 6x10 console font, scale 1-4; `\n` starts a line; returns its width |
| `gfx.sprite(rows, colours)` | a sprite from strings (below) |
| `gfx.load("hero.spr")` | a sprite from a file in the app's folder |
| `gfx.draw(sprite, x, y [, flip])` | draw it; flip `"x"`, `"y"` or `"xy"` mirrors it |
| `gfx.map(rows, tiles, x, y, tw, th)` | a tile map: `rows` are strings, `tiles[char]` is a sprite or a colour, tiles tw x th (8 x 8) |
| `gfx.camera([x, y])` | everything drawn after it, text too, is shifted by -x, -y (for scrolling worlds); `gfx.camera()` resets it; returns the old values |
| `gfx.fps(n)` | change the frame rate |

A sprite from strings: each character is a pixel; `.` and space are
see-through, every other character is looked up in the colour table.

```lua
local ship = gfx.sprite({
  "..#..",
  ".###.",
  "##o##",
}, { ["#"] = pal.lightgray, o = pal.red })
gfx.draw(ship, 100, 80)
print(ship.w, ship.h)   -- 5  3
```

Sprites from pictures: `tools/png2spr.py hero.png hero.spr` on a computer (in
this repository; plain Python). Pixels more than half transparent become
see-through.

### key

| Call | Gives |
|---|---|
| `key.down(name)` | true while the key is held |
| `key.pressed(name)` | true if it was pressed since the last `update` |

Names: `a`-`z`, `0`-`9`, `space enter esc backspace tab up down left right
delete home end minus equal comma dot slash semicolon apostrophe leftbrace
rightbrace backslash grave`. The board's keyboard has no arrow keys of its own:
use WASD (the arrows are on WASD with the nav key, so accept both). Esc is
for leaving (see `back()`).

## An app

```lua
local items = { "Apples", "Bread", "Tea" }

local page = ui.page{ title = "Shopping", hint = "Enter  tick     N  new     Esc  close" }

page:list{
  count = function() return #items end,
  row = function(i) return items[i], nil, "list" end,   -- text, detail on the right, icon
  pick = function(i) page:news("Got " .. items[i]) end, -- Enter
  empty = "Nothing to buy",
}

page.on_key = function(name)
  if name == "n" then
    ui.input("New item", "", function(text)
      if text and text ~= "" then table.insert(items, text); page:refresh() end
    end)
    return true            -- the key was used
  end
end

ui.show(page)
```

The keys work like Mainframe's own apps: W/S (or the arrows) move in a list,
A/D change the value in a row in place (`adjust`), Enter picks, Esc goes back a
page and closes the app from the first one.

| Call | Does |
|---|---|
| `ui.page{ title =, hint = }` | a page (the title goes in the status bar, the hint at the bottom) |
| `ui.show(page)` | show it on top of the pages before it; Esc comes back |
| `ui.back()` | back a page (from the first: close) |
| `ui.input(title, text, function(text) end)` | ask for a line of text; `nil` if cancelled |
| `ui.editor{ title =, text =, done = function(text) end }` | a full page for editing text; Esc ends it and gives the text |
| `ui.every(ms, f)` / `ui.after(ms, f)` | call f every ms / once; both return a timer with `:stop()` |
| `page:list{ count =, row =, pick =, adjust =, empty = }` | the page's list (one per page). `count` a number or a function; `row(i)` returns text, detail, icon; `pick(i)` on Enter; `adjust(i, step)` on A (-1) / D (+1) |
| `page:refresh()` | the list again (after the data changed) |
| `page:selected()` / `page:select(i)` | the chosen row / choose one |
| `page:news(text)` | a short message in the hint line, until the next key |
| `page:hint(text)` / `page:title(text)` | change them |
| `page:label{ x =, y =, text =, size = 12/14/20, color = "text"/"dim"/"accent", w = }` | a label (it wraps if `w` is given); `:set(text)`, `:show(bool)` |
| `page:bar{ x =, y =, w =, h =, max = }` | a progress bar; `:set(value)` |
| `page.on_key = function(name, char) end` | keys the list did not use; `char` is the character the key types (or nil); return true if you used it |
| `page.back = function() end` | Esc on this page: return true to stay |

Mainframe's apps do not pop up choices: change a value in place with A/D, and
for something that cannot be undone ask for the key twice (Notes deletes with
X, X), with `page:news` saying what the second press will do.

## Both

| Call | Does |
|---|---|
| `store.save(table)` / `store.load()` | keep a table (numbers, strings, booleans, tables) in the app's folder / get it back (`nil` the first time) |
| `file.read(name)` / `file.write(name, text)` | a file in the app's folder: its text, or `nil, error` / write it whole |
| `file.list([folder])` | the names in the app's folder (folders end in `/`) |
| `file.remove(name)` / `file.mkdir(name)` | |
| `require("enemies")` | run `enemies.lua` from the app's folder (once) and give what it returns |
| `app.quit()` | close |
| `app.title(text)` | the status bar's title |
| `app.ms()` | a clock in milliseconds |
| `app.shown()` | true while the app is on the screen (its `ui.every` timers keep running when it is not: skip work then) |
| `app.name` | the name from app.lua |
| `print(...)` | to Mainframe's log (stderr), for finding bugs |

Plus Lua's own `string`, `table`, `math`, `utf8`, `coroutine`, and from `os`:
`time`, `date`, `clock`, `difftime`.

## When something goes wrong

A Lua error shows on the app's screen with the file and line, and the lines
that led to it; Esc closes the app. A function that runs for more than 5 s
(an endless loop) stops with an error. An app can use up to 3 MB of memory.

## What an app may do

Apps run in a sandbox: they can only read and write files in their own folder
(names of letters, digits, `.`, `_`, `-` and spaces; `..`, `/` at the start and
links are refused), and they get no `io`, no `os.execute` or `os.remove`, no
`load` of compiled chunks, no `debug` library and no network. The sandbox is
Lua's own: it keeps an app's Lua code inside its folder, but the app is still
a process of the user, not a separate account.

The apps that come with Beatnux may ask for the whole standard library
(`system = true` in their app.lua); an app on the SD card cannot.

## Icons

`play list edit file image audio video home bell folder save settings keyboard
mail eye charge gps wifi warning loop trash ok plus`. Without one, a game gets
`play` and an app `file`.
