CC = gcc
AS = as
LD = ld
QEMU = qemu-system-i386
LDFLAGS = -melf_i386 -T src/linker.ld -nostdlib
ASFLAGS = --32

SRC_C = $(shell find src/kernel -name "*.c")
SRC_ASM = $(wildcard src/boot/*.s)
SRC_KERNELASM = $(shell find src/kernel -name "*.s")
OBJ = $(patsubst src/kernel/%.c, obj/kernel/%.o,$(SRC_C)) \
      $(patsubst src/kernel/%.s, obj/kernel/%.o,$(SRC_KERNELASM)) \
      $(patsubst src/boot/%.s, obj/boot/%.o,$(SRC_ASM))

CFLAGS = -m32 -ffreestanding -Wall -Wextra -nostdlib -fno-pie -I src/kernel/ -std=gnu17 -fno-stack-protector -DPRINTF_DISABLE_SUPPORT_LONG_LONG -DPRINTF_DISABLE_SUPPORT_FLOAT -DPRINTF_DISABLE_SUPPORT_EXPONENTIAL

all: kernel.bin

obj/kernel/%.o: src/kernel/%.c
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) -c $< -o $@

obj/boot/%.o: src/boot/%.s 
	@mkdir -p $(dir $@)
	$(AS) $(ASFLAGS) $< -o $@

obj/kernel/%.o: src/kernel/%.s
	@mkdir -p $(dir $@)
	$(AS) $(ASFLAGS) $< -o $@

kernel.bin: $(OBJ)
	$(LD) $(LDFLAGS) -o $@ $^

clean:
	rm -r kernel.bin
	rm -r obj/*
	rm -r mikaos.iso

run:
	cp -r kernel.bin iso/boot/
	grub-mkrescue iso -o mikaos.iso
	$(QEMU) -drive file=disk.img,format=raw,if=ide,index=0 -m 512 -smp 1 -cdrom mikaos.iso -boot d -vga std -no-reboot -no-shutdown -D qemu.log -netdev user,id=n0 -device rtl8139,netdev=n0 -object filter-dump,id=f0,netdev=n0,file=net.pcap -serial stdio
