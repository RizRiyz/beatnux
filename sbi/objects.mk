# SPDX-License-Identifier: BSD-2-Clause
# Beatnux: hart 1 of the ESP32-S31 (rv32imac, CLIC, PSRAM at 0x50000000).
# Addresses match hart0/main/beat_layout.h.

PLATFORM_RISCV_XLEN = 32
PLATFORM_RISCV_ABI = ilp32
PLATFORM_RISCV_ISA = rv32imac_zicsr_zifencei
PLATFORM_RISCV_CODE_MODEL = medany

platform-genflags-y += -I$(PLATFORM_DIR)/../include
platform-objs-y += platform.o

FW_TEXT_START = 0x50f00000
FW_JUMP = y
# no boot banner: ~1.5 KB at 115200 baud is ~130 ms of boot
FW_OPTIONS = 0x1
FW_JUMP_ADDR = 0x50000000
FW_JUMP_FDT_ADDR = 0x50f40000

ifeq ($(BEAT_SBI_DEBUG),1)
platform-genflags-y += -DBEAT_SBI_DEBUG
endif
