#!/bin/sh
# Run a command with Beatnux's cross toolchain (riscv32 musl, in the Docker
# volume esp32s31-br), in /w = esp-linux/beat-linux.
#   tools/tc.sh 'make -C probe'
B=$(cd "$(dirname "$0")/.." && pwd)
exec docker run --rm --user "$(id -u):$(id -g)" -e HOME=/br/home \
	-e PATH=/br/beatnux/host/bin:/usr/local/sbin:/usr/local/bin:/usr/sbin:/usr/bin:/sbin:/bin \
	-v esp32s31-br:/br -v "$B":/w -w /w esp32s31-buildroot:trixie sh -c "$1"
