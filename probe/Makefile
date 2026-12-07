CROSS ?= riscv32-buildroot-linux-musl-
CFLAGS = -march=rv32imac_zicsr_zifencei -mabi=ilp32 -Os -ffreestanding -fno-pic -mcmodel=medany \
	-nostdlib -fno-builtin -fno-stack-protector -Wl,--no-warn-rwx-segments -Wl,--no-relax -Wall -Wextra -Wno-unused-parameter
probe.bin: start.S probe.c probe.ld
	$(CROSS)gcc $(CFLAGS) -T probe.ld -o probe.elf start.S probe.c -lgcc
	$(CROSS)objcopy -O binary probe.elf probe.bin
	$(CROSS)size probe.elf
clean:
	rm -f probe.elf probe.bin
amo.bin: start.S amo.c probe.ld
	$(CROSS)gcc $(CFLAGS) -march=rv32imac_zicsr_zifencei -T probe.ld -o amo.elf start.S amo.c -lgcc
	$(CROSS)objcopy -O binary amo.elf amo.bin
probe4.bin: start.S probe4.c probe.ld
	$(CROSS)gcc $(CFLAGS) -T probe.ld -o probe4.elf start.S probe4.c -lgcc
	$(CROSS)objcopy -O binary probe4.elf probe4.bin
