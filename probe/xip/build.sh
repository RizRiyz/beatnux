#!/bin/sh
# run in the toolchain container: tools/tc.sh 'sh probe/xip/build.sh'
set -e
cd /w/probe/xip
X=riscv32-buildroot-linux-musl-
python3 gen.py 1800
${X}gcc -Os -fPIC -ffreestanding -nostdlib -fno-jump-tables -fno-ipa-icf -fno-inline -fno-asynchronous-unwind-tables -fno-unwind-tables -ffunction-sections -c chain.c -o chain.o
${X}ld -T chain.ld -o chain.elf chain.o
${X}objcopy -O binary -j .text chain.elf chain.bin
${X}readelf -S chain.elf | grep -E "\.(data|rodata|bss|got)" && { echo "chain has data: not a pure code blob"; exit 1; } || true
${X}readelf -r chain.o | grep -v -E "R_RISCV_(CALL|CALL_PLT|RELAX|BRANCH|JAL|RVC_|ALIGN)|^$|Relocation|Offset" | head -3
ls -l chain.bin
${X}gcc -Os -static -Wall -o xipbench xipbench.c
${X}strip xipbench
ls -l xipbench
