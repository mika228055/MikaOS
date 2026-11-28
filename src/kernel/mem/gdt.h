#ifndef GDT_H
#define GDT_H
#include "common.h"

#define GDT_KCODE 0x08
#define GDT_KDATA 0x10
#define GDT_UCODE 0x1B
#define GDT_UDATA 0x23
#define GDT_TSS 0x2B

void gdt_init();
void tss_set_kernel_stack(uint32_t esp0);
void gdt_set_tls(int i, uint32_t base, uint32_t limit, int pages);
void gdt_clear_tls(int i);

#endif