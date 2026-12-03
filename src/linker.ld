OUTPUT_FORMAT(elf32-i386)
ENTRY(_start)
KERNEL_VMA = 0xC0000000;

SECTIONS {
    . = 1M;
    .boot : { *(.multiboot) *(.boot.text) *(.boot.data) }   /* runs at physical addresses */

    . += KERNEL_VMA;
    .text   ALIGN(4K) : AT(ADDR(.text)   - KERNEL_VMA) { _ktext_start = .; *(.text*) _ktext_end = .; }
    .ksyms  ALIGN(4K) : AT(ADDR(.ksyms)  - KERNEL_VMA) { *(.ksyms) }
    .rodata ALIGN(4K) : AT(ADDR(.rodata) - KERNEL_VMA) { *(.rodata*) }
    .data   ALIGN(4K) : AT(ADDR(.data)   - KERNEL_VMA) { *(.data*) }
    .bss    ALIGN(4K) : AT(ADDR(.bss)    - KERNEL_VMA) { *(COMMON) *(.bss*) }
    . = ALIGN(4K);
    _kernel_end = .;

    _kernel_phys_start = 1M;
    _kernel_phys_end   = _kernel_end - KERNEL_VMA;
}