# Beatnux

Linux 7.3.8 on an ESP32-S31 board: a small, fast Linux port written from
scratch for this chip and board.

<p align="center"><img src="docs/fastfetch.svg" alt="fastfetch on Beatnux: Linux 7.3.8+ on the ESP32-S31 board" width="700"></p>

```
$ uname -a
Linux beatnux 7.3.8+ #55 PREEMPT Mon Dec  7 14:34:43 UTC 2026 riscv32 GNU/Linux
```

The ESP32-S31 has two RISC-V cores (harts). Beatnux splits them:

| Hart | Runs | Does |
|---|---|---|
| hart 1 | OpenSBI + Linux 7.3.8 (rv32, no SMP) | everything Linux does: shell, network stack, file systems, your programs |
| hart 0 | `beat-hart0`, an ESP-IDF 6.1 firmware | the hardware Linux has no drivers for: screen, keyboard, SD card, flash, Wi-Fi, Bluetooth, USB |

The two talk through a shared block of PSRAM (`include/beat_link.h`) and
doorbell interrupts. Disks, the network and Bluetooth reach Linux as standard
virtio devices, so Linux uses its own mainline drivers for them.

## What works

| Area | What you get |
|---|---|
| Boot | Power-on to Mainframe in about 2.7 s, logged in as root, with a Linux-style boot log on the screen (the kernel's last lines, then `[  OK  ]` for each service); the serial console's shell is ready in about 2 s (`reboot`: about 1.6 s) |
| Memory | 11.3 MB of the 16 MB PSRAM for Linux, about 6.7 MB free after boot |
| Screen and keys | 320x240 console on the board's LCD (only changed rows are sent), the 39-key keyboard handled in the kernel |
| Desktop | Mainframe (`mainframe`): our own small desktop drawn with LVGL, with a launcher, an app switcher and a status bar over a wallpaper (four built-in ones drawn in the theme's colours, or your own JPEG or PNG pictures in `/data/wallpapers`, picked in Settings → Theme); apps are their own processes: Terminal, Files, and Settings (Wi-Fi and hotspot, Bluetooth, display, dark/light theme, keyboard, date and time, storage, power), plus apps and games written in Lua (Calculator, Monitor, Notes, Worm; yours in `/data/apps`, see [docs/lua-apps.md](docs/lua-apps.md)). The loop key goes home, Ctrl+Alt+Backspace leaves it for a shell on the screen (`exit` comes back) |
| AI agent | Beats, a general-purpose agent with the model you choose (Anthropic Messages or OpenAI Chat Completions: TokenHub, Layerbeat AI, or a server on your own network): an app in Mainframe and `beats` in a shell. It runs commands, edits files, fetches pages and writes Lua apps; its commands run as an unprivileged user kept off the local network, and anything that changes the system waits for a real key press. See [docs/beats.md](docs/beats.md) |
| Storage | Read-only squashfs root in flash with a writable UBIFS overlay; the SD card as a data disk (`/data`), or the whole root on the card (`beat-install sd`) |
| Wi-Fi | a standard card, `wlan0` (cfg80211, our `beat-wlan` driver: hart 0 runs the radio and the WPA2/WPA3 handshake), so scans and joins go through the kernel's nl80211 interface (`beat-wlan`, Settings); DHCP follows the link. `beat-wifi`: saved networks, enterprise ones (PEAP/TTLS, e.g. eduroam), and an access point, `ap0` (WPA2/WPA3 or open), other devices can join |
| Clock | Set from kernel.org when Wi-Fi joins; hart 0 keeps it over a reboot (`rtc0`), so it is right before the network is. A power cut or the reset button clears it |
| Bluetooth | Classic and LE through BlueZ's small tools (`beat-bt`) |
| Network | SSH and SFTP (dropbear), mDNS (`beatnux.local`), nftables firewall/NAT, WireGuard, IPv6 |
| Programs | BusyBox, curl (HTTPS), Lua 5.5 (in `mainframe`), `beats`, iperf3, fastfetch, the GPIO tools; OpenSSL from the SD card (`/data/bin`) |
| Reliability | Watchdog (`/dev/watchdog`), crash logs kept across a reset (`/var/crash`), why the last boot ended (`last_reset`) |
| USB | The USB-C port as a keyboard for a computer (`beat-hid`). USB host (`beat-usb`) is built, but devices are not detected yet: the board's port doesn't supply proper 5 V. |

## Layout

| Path | What |
|---|---|
| `hart0/` | The hart 0 firmware (ESP-IDF project), its board drivers (`components/board`: screen, keyboard, SD card, USB keyboard) and the flash partition table |
| `kernel/` | Our kernel driver (`drivers/beat/beat-link.c`) and the kernel config (`beat.config`) |
| `scripts/patch-linux-m1.py` | Our changes to the Linux tree (the board option, cache and interrupt handling for this hart, the `drivers/soc/beat` hookup) |
| `patches/opensbi/` | Our changes to OpenSBI, as a patch |
| `sbi/` | The OpenSBI platform (hart 1's machine mode) |
| `dts/` | The device tree |
| `include/beat_link.h` | The shared layout between hart 0 and Linux |
| `rootfs/` | `init` and the `beat-*` tools |
| `desk/` | Mainframe, the desktop: the shell, the app library and protocol (`app.c`, `proto.h`), the theme (`ui.c`), the wallpaper (`wallpaper.c`), Beats' app and C helpers (`beats_ui.c`, `beats_sys.c`), the building blocks of the built-in apps (`kit.c`), Terminal, Files, Settings, LVGL's settings (`lv_conf.h`) |
| `beats/` | Beats, the AI agent (Lua): the loop, the model formats, the tools, the front ends, its instructions |
| `tools/` | Build, flash and serial-console scripts |
| `probe/` | Small bare-metal and Linux tests of the chip |

## Building

The repository holds only our own sources. The build needs:

| Need | Where from |
|---|---|
| ESP-IDF v6.1 | Installed at `~/.espressif` (`tools/hart0.sh` sources its `activate_idf_v6.1.sh`) |
| A riscv32 musl toolchain (Buildroot, GCC 15) | The Docker image `esp32s31-buildroot:trixie` with the volume `esp32s31-br` (toolchain in `/br/beatnux/host/bin`). Its recipe is not in this repository yet. |
| Linux 7.3.8 | `linux-7.3.8.tar.xz` from kernel.org (check its signature), unpacked in the volume at `/br/beat-linux/linux`, then `python3 /w/scripts/patch-linux-m1.py` run inside it |
| OpenSBI v1.9 | Cloned into `opensbi/`, with `patches/opensbi/0001-beat-clic-hart.patch` applied |
| Package sources | BusyBox, dropbear, curl, BlueZ, Lua, LVGL v9.6.0 (for the desktop), and the others: tarballs in the volume's `/br/dl`, checked against their hashes by the build steps |

Then:

```sh
zsh tools/hart0.sh                                     # hart 0 firmware -> hart0/build/
zsh tools/tc.sh 'sh tools/build-m1.sh fastfetch iperf3 openssl'   # the optional packages, once
zsh tools/tc.sh 'sh tools/build-m1.sh'                 # OpenSBI, packages, rootfs, dtb, kernel -> build/
zsh tools/tc.sh 'sh tools/build-m1.sh kernel'          # or one step at a time
```

## Flashing

```sh
python tools/flash.py PORT hart0 sbi=build/fw_jump.bin dtb=build/beat.dtb \
       kernel=build/Image rootfs=build/rootfs.squashfs
```

Run it with ESP-IDF's Python (it uses esptool, at 460800 baud). `flash.py`
reads the board's MAC address first and flashes only your test board: put its
MAC address in `.beat-board` at the top of the repository (one line; git ignores
it), or set `BEAT_BOARD=<mac>`. This keeps it from overwriting a board that runs
something else. After flashing a new root, run `beat-install sd` on the board
if the root also lives on the SD card.

Console: the board's USB-C port, slide switch S1 on the serial side, 115200
baud (`tools/con.py PORT boot` prints a boot log).

## Licenses

| License | Covers | Text |
|---|---|---|
| MIT | Everything not listed below: `hart0/`, `rootfs/`, `desk/`, `tools/`, `probe/`, `scripts/certdata2bundle.py` | `LICENSE` |
| GPL-2.0 | The kernel parts: `kernel/`, `dts/`, `scripts/patch-linux-m1.py` | `kernel/LICENSE` |
| BSD-2-Clause | The OpenSBI parts: `sbi/`, `patches/opensbi/` | `sbi/LICENSE` |
| MIT or GPL-2.0 | `include/beat_link.h`, shared by hart 0 and the kernel | either |

Linux, OpenSBI, ESP-IDF, LVGL and the packages in the root keep their own licenses.
