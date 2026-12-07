#!/usr/bin/env python3
"""Beatnux serial console from a script (115200 8N1, UART0).

  tools/con.py PORT boot [SECONDS=40]           reset the board, print the boot log
  tools/con.py PORT run SECONDS "CMD" ["CMD"..]  type each command, print what comes back

Opening the port does not reset the board (RTS released before DTR).
Run with ESP-IDF's Python (pyserial).
"""
import sys
import time

import serial


def read_for(s, seconds):
    end, buf = time.time() + seconds, b""
    while time.time() < end:
        data = s.read(4096)
        if data:
            buf += data
            sys.stdout.write(data.decode("utf-8", "replace"))
            sys.stdout.flush()
    return buf


def main():
    if len(sys.argv) < 3 or sys.argv[2] not in ("boot", "run"):
        sys.exit(__doc__)
    s = serial.Serial()
    s.port, s.baudrate, s.timeout = sys.argv[1], 115200, 0.1
    s.open()
    s.rts = False
    s.dtr = False
    if sys.argv[2] == "boot":
        s.rts = True   # EN low: reset
        time.sleep(0.1)
        s.rts = False
        read_for(s, float(sys.argv[3]) if len(sys.argv) > 3 else 40)
    else:
        wait = float(sys.argv[3])
        s.write(b"\n")
        read_for(s, 0.5)
        for cmd in sys.argv[4:]:
            for ch in cmd.encode() + b"\n":   # the SBI console reads one byte per poll
                s.write(bytes([ch]))
                time.sleep(0.002)
            read_for(s, wait)
    s.close()


if __name__ == "__main__":
    main()
