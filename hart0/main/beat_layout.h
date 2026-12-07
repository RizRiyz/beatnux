/* Beatnux: where things live in the 16 MB of PSRAM (0x50000000).  Shared by
 * hart 0 (this app), OpenSBI's beat platform (sbi/objects.mk) and the device
 * tree (dts/beat-esp32s31.dts).  Linux must start at the bottom: on rv32 it
 * ignores memory below its own load address. */
#pragma once

#define BEAT_PSRAM_BASE   0x50000000u
#define BEAT_PSRAM_SIZE   0x01000000u
#define BEAT_KERNEL_ADDR  0x50000000u /* Linux: start of RAM, 4 MiB aligned */
#define BEAT_SHARED_ADDR  0x50e00000u /* hart 0 <-> hart 1: the link, the frame buffer */
#define BEAT_SHARED_SIZE  0x00040000u /* 256 KiB: ~214 KiB used (was 1 MiB, ~810 KiB unused) */
#define BEAT_SBI_ADDR     0x50f00000u /* OpenSBI (fw_jump), PMP-protected */
#define BEAT_SBI_SIZE     0x00030000u /* 192 KiB: OpenSBI uses ~180 (build-m1.sh sbi checks) */
#define BEAT_DTB_ADDR     0x50f40000u /* the device tree, 64 KiB */
/* Linux's RAM: all of the PSRAM but the pool and OpenSBI (the device tree is
 * Linux's once it has read it): 0x50e40000-0x50efffff and 0x50f30000-0x50f3ffff too.
 * 0x50e40000-0x50e47fff is the crash log (ramoops, the dts): hart 0 never touches it. */
