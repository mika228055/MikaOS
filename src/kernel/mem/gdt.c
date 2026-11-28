#include "mem/gdt.h"
#include "term/term.h"

struct gdt_entry {
    uint16_t limit_low;
    uint16_t base_low;
    uint8_t base_mid;
    uint8_t access;
    uint8_t gran;
    uint8_t base_high;
} __attribute__((packed));

struct gdt_ptr {
    uint16_t limit;
    uint32_t base;
} __attribute__((packed));

struct tss_entry {
    uint32_t prev_tss;
    uint32_t esp0, ss0;
    uint32_t esp1, ss1;
    uint32_t esp2, ss2;
    uint32_t cr3, eip, eflags;
    uint32_t eax, ecx, edx, ebx, esp, ebp, esi, edi;
    uint32_t es, cs, ss, ds, fs, gs;
    uint32_t ldt;
    uint16_t trap;
    uint16_t iomap_base;
} __attribute__((packed));

static struct gdt_entry gdt[9];
static struct gdt_ptr gdtp;
static struct tss_entry tss;

static uint8_t boot_kstack[16384] __attribute__((aligned(16)));

static void gdt_set(int i, uint32_t base, uint32_t limit, uint8_t access, uint8_t flags)
{
    gdt[i].base_low   = base & 0xFFFF;
    gdt[i].base_mid   = (base >> 16) & 0xFF;
    gdt[i].base_high  = (base >> 24) & 0xFF;
    gdt[i].limit_low  = limit & 0xFFFF;
    gdt[i].gran       = ((limit >> 16) & 0x0F) | (flags & 0xF0);
    gdt[i].access     = access;
}

static void gdt_load() {
    asm volatile (
        "lgdt (%0)\n\t"
        "mov $0x10, %%ax\n\t"
        "mov %%ax, %%ds\n\t"
        "mov %%ax, %%es\n\t"
        "mov %%ax, %%fs\n\t"
        "mov %%ax, %%gs\n\t"
        "mov %%ax, %%ss\n\t"
        "ljmp $0x08, $1f\n\t"
        "1:\n\t"
        :: "r"(&gdtp) : "eax", "memory"
    );
}

void gdt_init() {
    gdt_set(0, 0, 0, 0, 0);
    gdt_set(1, 0, 0xFFFFF, 0x9A, 0xC0);
    gdt_set(2, 0, 0xFFFFF, 0x92, 0xC0);
    gdt_set(3, 0, 0xFFFFF, 0xFA, 0xC0);           // user code,   ring 3
    gdt_set(4, 0, 0xFFFFF, 0xF2, 0xC0);           // user data,   ring 3

    for (size_t i = 0; i < sizeof tss; i++) ((uint8_t *)&tss)[i] = 0;
    tss.ss0        = GDT_KDATA;
    tss.esp0       = (uint32_t)&boot_kstack[sizeof boot_kstack];
    tss.iomap_base = sizeof tss;                  // no I/O bitmap
    // Byte granularity (flags 0x00) for the TSS; access 0x89 = present, 32-bit TSS (available)
    gdt_set(5, (uint32_t)&tss, sizeof tss - 1, 0x89, 0x00);

    gdtp.limit = sizeof gdt - 1;
    gdtp.base  = (uint32_t)&gdt;

    gdt_load();
    asm volatile("ltr %%ax" :: "a"(GDT_TSS));
}

void tss_set_kernel_stack(uint32_t esp0)
{
    tss.esp0 = esp0;
}

void gdt_set_tls(int i, uint32_t base, uint32_t limit, int pages)
{
    gdt_set(6 + i, base, limit, 0xF2, pages ? 0xC0 : 0x40);   // ring 3 data, 32-bit
}
void gdt_clear_tls(int i) { gdt_set(6 + i, 0, 0, 0, 0); }
