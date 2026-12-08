-- Notes: short notes, kept in the app's folder.
-- Enter opens one; N makes a new one; R renames; X twice deletes.

local notes = store.load() or {}
local armed            -- the note X was pressed on once

local function save() store.save(notes) end

local function when(t) return os.date("%d %b %H:%M", t) end

local list = ui.page{ title = "Notes",
  hint = "Enter  open    N  new    R  rename    X  delete" }

local function open(i)
  local n = notes[i]
  ui.editor{ title = n.title, text = n.text, done = function(text)
    if text ~= n.text then
      n.text, n.time = text, os.time()
      table.remove(notes, i)
      table.insert(notes, 1, n)
      save()
    end
    list:refresh()
    list:select(1)
  end }
end

list:list{
  empty = "No notes yet: N makes one",
  count = function() return #notes end,
  row = function(i) return notes[i].title, when(notes[i].time), "file" end,
  pick = open,
}

list.on_key = function(name)
  local i = list:selected()
  if name ~= "x" then armed = nil end
  if name == "n" then
    ui.input("New note", "", function(title)
      if not title or title == "" then return end
      table.insert(notes, 1, { title = title, text = "", time = os.time() })
      save()
      list:refresh()
      list:select(1)
      open(1)
    end)
    return true
  elseif name == "r" and i then
    ui.input("Rename", notes[i].title, function(title)
      if title and title ~= "" then
        notes[i].title = title
        save()
        list:refresh()
      end
    end)
    return true
  elseif name == "x" and i then
    if armed == i then
      local t = notes[i].title
      table.remove(notes, i)
      armed = nil
      save()
      list:refresh()
      list:news("Deleted \"" .. t .. "\"")
    else
      armed = i
      list:news("X again deletes \"" .. notes[i].title .. "\"")
    end
    return true
  end
end

ui.show(list)
