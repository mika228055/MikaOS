.set KERNEL_VMA, 0xC0000000

.set MAGIC,    0x1BADB002
.set ALIGN,    (1 << 0)
.set MEMINFO,  (1 << 1)
.set VIDEO,    (1 << 2)
.set FLAGS,    ALIGN | MEMINFO | VIDEO
.set CHECKSUM, -(MAGIC + FLAGS)

.section .multiboot
.align 4
.long MAGIC
.long FLAGS
.long CHECKSUM
.long 0
.long 0
.long 0
.long 0
.long 0
# Video mode request
.long 0      # 0 = linear graphics framebuffer
.long 1024    # width
.long 768     # height
.long 32     # bits per pixel

# ---- runs at PHYSICAL addresses (linked into .boot) ----
.section .boot.data, "aw"
.align 4096
boot_pd:
    .fill 1024, 4, 0

.section .boot.text, "ax"
.global _start
_start:
    cli
    movl %eax, %esi               # save multiboot magic (eax is used as scratch below)
    movl $boot_pd, %edi
    xorl %ecx, %ecx
1:
    movl %ecx, %eax
    shll $22, %eax
    orl  $0x83, %eax              # present | writable | 4 MiB page
    movl %eax, (%edi,%ecx,4)      # identity map:  virt 0x00000000 -> phys 0
    movl %eax, 3072(%edi,%ecx,4)  # higher half:   virt 0xC0000000 -> phys 0
    incl %ecx
    cmpl $64, %ecx                # 64 * 4 MiB = 256 MiB
    jb   1b

    movl %cr4, %eax
    orl  $0x10, %eax              # CR4.PSE (4 MiB pages)
    movl %eax, %cr4
    movl %edi, %cr3
    movl %cr0, %eax
    orl  $0x80010000, %eax        # PG | WP
    movl %eax, %cr0

    movl $higher_half, %eax       # absolute virtual address (0xC01xxxxx)
    jmp  *%eax

# ---- runs at VIRTUAL addresses from here on ----
.section .text
.extern kernel_main
.global stack_bottom
.global stack_top

higher_half:
    movl $stack_top, %esp
    xorl %ebp, %ebp

    addl $KERNEL_VMA, %ebx        # multiboot info pointer: physical -> virtual
    pushl %ebx                    # arg 2: mbi (virtual)
    pushl %esi                    # arg 1: magic
    call kernel_main

halt:
    cli
    hlt
    jmp halt

.section .bss
.align 16
stack_bottom:
    .skip 16 * 1024
stack_top:
