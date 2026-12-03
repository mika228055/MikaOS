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

CFLAGS = -m32 -g -fno-omit-frame-pointer -ffreestanding -Wall -Wextra -nostdlib -fno-pie -I src/kernel/ -std=gnu17 -fno-stack-protector -DPRINTF_DISABLE_SUPPORT_LONG_LONG -DPRINTF_DISABLE_SUPPORT_FLOAT -DPRINTF_DISABLE_SUPPORT_EXPONENTIAL

.DELETE_ON_ERROR:
.PHONY: all clean run check-ksyms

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

# pass 1: link with an empty symbol table, only to learn where every function ended up
obj/ksyms_stub.o: tools/ksyms_stub.c
	@mkdir -p obj
	$(CC) $(CFLAGS) -c $< -o $@

kernel.pass1.elf: $(OBJ) obj/ksyms_stub.o
	$(LD) $(LDFLAGS) -o $@ $^

# turn pass 1's symbols into a C file, then compile it
obj/ksyms.c: kernel.pass1.elf tools/gen_ksyms.sh
	sh tools/gen_ksyms.sh $< > $@

obj/ksyms.o: obj/ksyms.c
	$(CC) $(CFLAGS) -c $< -o $@

# pass 2: the real kernel, with the real table
kernel.bin: $(OBJ) obj/ksyms.o
	$(LD) $(LDFLAGS) -o $@ $^

# optional sanity check: the table must describe the final image exactly (prints nothing if it does)
check-ksyms: kernel.bin
	sh tools/gen_ksyms.sh kernel.bin | diff -q - obj/ksyms.c

clean:
	rm -rf kernel.bin kernel.pass1.elf obj mikaos.iso

run:
	cp -r kernel.bin iso/boot/
	grub-mkrescue iso -o mikaos.iso
	$(QEMU) -drive file=disk.img,format=raw,if=ide,index=0 -m 512 -smp 1 -cdrom mikaos.iso -boot d -vga std -no-reboot -no-shutdown -D qemu.log -netdev user,id=n0 -device rtl8139,netdev=n0 -object filter-dump,id=f0,netdev=n0,file=net.pcap -serial stdio