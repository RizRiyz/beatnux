# Beats: the AI agent

Beats is a general-purpose AI agent that lives on the board. You bring the
model: any service that speaks the Anthropic Messages API (an address ending
in `/v1/messages`) or the OpenAI Chat Completions API (ending in
`/chat/completions`), including a server on your own network (Ollama,
llama.cpp, LM Studio). It answers questions and does things on the device with
Linux's own tools, asking you first for anything that changes the system.

Open **Beats** in Mainframe's launcher, or type `beats` in the Terminal or over
SSH.

## Setting it up

| Setting | In the app (Tab) | In a shell |
|---|---|---|
| Service | A/D: TokenHub, Layerbeat AI, or Enter on Address for any other | `beats service NAME` |
| Address | Enter, then type it | `beats url URL` |
| API key | Enter (typed hidden; only its last 4 characters show) | `beats key` (asks, hidden; or `echo KEY \| beats key`) |
| Model | A/D through the list, Enter types a new one | `beats model NAME`, `beats models [add\|rm NAME]` |
| Think first | A/D | `beats think on\|off` |
| Test | Enter: one tiny request, the result in words | `beats check` |

Each service keeps its own key and models, so switching services never sends
one provider's key to another. The key is kept in `/etc/beats/keys`, readable
only by root (not encrypted). A long key is easiest to paste over SSH:
`ssh root@beatnux.local beats key`.

`http://` addresses are allowed only on your own network (a key must not travel
unencrypted over the internet); everything else needs `https://`.

## Using it

| Keys (app) | |
|---|---|
| typing, Enter | ask (an empty line goes on after a pause) |
| Esc / Ctrl+C | stop the answer (Esc when idle closes the app) |
| Ctrl+W / Ctrl+S | scroll the transcript up / down |
| Ctrl+N | a new chat |
| Ctrl+M | the next model on the list |
| Tab | settings |

In the Terminal: `beats` starts a chat (`/new`, `/model NAME`, `/models`,
`/think on|off`, `/tokens`, `/quit`; Ctrl+C stops an answer). `beats TEXT`
asks once, and whatever comes on stdin is attached:

```sh
dmesg | tail -50 | beats "anything wrong here?"
beats "what's using the memory?"
```

The app's chat and the Terminal's are separate and both are kept across
restarts (`/data/.beats`, or `/var/lib/beats` without a card); `beats log`
prints the app's.

## What it can do

| Tool | |
|---|---|
| `run` | a shell command (BusyBox sh), 60 s by default, up to 600 |
| `read_file`, `write_file`, `edit_file` | text files; a `.lua` file is syntax-checked when written |
| `web_fetch` | a page as text (title, words, first links) or an API's answer, up to 256 KB. No search engine |
| `screenshot` | the screen, as a picture (models that see pictures) |
| `read_guide` | the Lua app guide ([lua-apps.md](lua-apps.md)): it can write Mainframe apps and games |
| `remember` | a short note kept for later chats (4 KB at most) |

One question runs up to 40 model turns (`beats steps N`), then pauses; Enter
on an empty line goes on. The same step three times in a row stops it. Each
request sends the newest two rounds of tool output in full and shortens older
ones, and the oldest turns go when a request would pass 200 KB.

## How it is kept safe

Beats uses Linux itself rather than guessing which commands are harmless:

- **Its own user.** Its commands run as `beats` (uid 900), not root, in its home
  (`/data/beats`, or `/home/beats` without a card). They can read most of the
  system but write only their home and `/tmp`, and they are limited (no more
  than 48 processes, 64 MB per file).
- **No local network.** A firewall rule (`nft list table inet beats`) rejects
  the `beats` user's connections into private address ranges and to the board
  itself, so a web page can't steer it at your router. DNS still works.
- **You approve on the device:** a command as root, changing a file outside its
  home (new apps in `/data/apps` are fine), reading a root-only file, a
  local-network address, a screenshot (every time). Enter allows once, A allows
  that kind for the rest of the chat, Esc refuses. In the app only a real key
  press answers: keys injected for tests are ignored.
- **Secrets stay secret.** The tools never read or write `/etc/beats`, Beats'
  chats and notes, `/etc/shadow`, the Wi-Fi files or SSH keys, even with
  approval; Beats makes the Wi-Fi files root-only so its user can't read them.

A command you allow as root can do anything root can: read what it is about to
run.

## Making it yours

- `/etc/beats/BEATS.md`: your own instructions, added to every chat (up to 8 KB).
- `/etc/beats/tools/*.lua`: your own tools. Each file returns a table:

```lua
return {
  name = "battery",
  description = "The battery's charge, in percent.",
  input_schema = { type = "object", properties = {} },
  run = function(input, ctx)
    local code, out = ctx.sh("cat /sys/class/power_supply/*/capacity")
    return out
  end,
}
```

  `ctx.sh(cmd, {root = true})` runs a command (as `beats` unless root),
  `ctx.ask(question)` asks you (0 no, 1 yes). Custom tools run inside Beats as
  root, so a tool file must belong to root and not be writable by others;
  Beats itself can't write there.

## Inside

`beats` is part of the `mainframe` program (it shares its Lua 5.5) and runs
Lua from `/usr/lib/beats` (`beats/` in the repository): `agent.lua` (the loop),
`llm.lua` (the two formats, streamed through `curl`), `tools.lua`, `conf.lua`,
and the front ends `cli.lua` and `serve.lua`. Its C helpers (JSON, processes as
another user with limits, poll, files) are in `desk/beats_sys.c`; the app is
`desk/beats_ui.c`, which runs `beats serve` and talks to it in lines
(`beats/serve.lua` describes them). The key reaches `curl` on a pipe, never on
a command line.
