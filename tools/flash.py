#!/usr/bin/env python3
"""Flash Beatnux to the test board, and only to it.

  tools/flash.py PORT [erase:PART] [hart0] [sbi=FILE] [dtb=FILE] [kernel=FILE] [rootfs=FILE]

hart0 writes the bootloader, the partition table and beat-hart0 (hart0/build).
The others write a raw image at the start of their partition (hart0/partitions.csv).
erase:PART erases a whole partition first (erase:data after a layout change: Linux's
init will not erase flash that holds UBI).
The board must be the test board: its MAC address in .beat-board at the top of
the repository (one line, not in git), or BEAT_BOARD=<mac>.  Runs with ESP-IDF's Python (esptool).
"""
import csv
import os
import subprocess
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
B = os.path.dirname(HERE)
TEST_BOARD_FILE = os.path.join(B, ".beat-board")
BAUD = "460800"  # the CH340 fails at 921600


def esptool(port, *args):
    cmd = [sys.executable, "-m", "esptool", "--chip", "esp32s31", "-p", port, "-b", BAUD, *args]
    return subprocess.run(cmd, check=True, capture_output=True, text=True).stdout


def partitions():
    table = {}
    with open(os.path.join(B, "hart0", "partitions.csv")) as f:
        for row in csv.reader(line for line in f if line.strip() and not line.startswith("#")):
            name, _, _, off, size = (c.strip() for c in row[:5])
            table[name] = (int(off, 16), int(size, 16))
    return table


def main():
    if len(sys.argv) < 3:
        sys.exit(__doc__)
    port, items = sys.argv[1], sys.argv[2:]
    want = os.environ.get("BEAT_BOARD", "").strip().lower()
    if not want and os.path.exists(TEST_BOARD_FILE):
        want = open(TEST_BOARD_FILE).read().strip().lower()
    if not want:
        sys.exit(f"no test board: put its MAC address in {TEST_BOARD_FILE} (or set BEAT_BOARD)")
    out = esptool(port, "read-mac")
    mac = next((l.split()[-1].lower() for l in out.splitlines() if l.startswith("MAC:")), "?")
    if mac != want:
        sys.exit(f"board {mac} is not the Beatnux test board {want}: not flashing")

    table, args = partitions(), []
    for item in items:
        if item.startswith("erase:"):
            off, size = table[item[6:]]
            print(f"board {mac}: erasing {item[6:]} ({hex(off)}, {size} bytes)")
            esptool(port, "--after", "no-reset", "erase-region", hex(off), hex(size))
            continue
        if item == "hart0":
            bd = os.path.join(B, "hart0", "build")
            args += ["0x2000", f"{bd}/bootloader/bootloader.bin", "0x8000",
                     f"{bd}/partition_table/partition-table.bin", "0x10000", f"{bd}/beat-hart0.bin"]
            continue
        name, path = item.split("=", 1)
        part = {"sbi": "opensbi"}.get(name, name)
        off, size = table[part]
        n = os.path.getsize(path)
        if n > size:
            sys.exit(f"{path}: {n} bytes do not fit in {part} ({size})")
        args += [hex(off), path]
    if not args:
        return
    print(f"board {mac}: writing {' '.join(args[1::2])}")
    print(esptool(port, "--after", "hard-reset", "write-flash", *args)[-400:])


if __name__ == "__main__":
    main()
