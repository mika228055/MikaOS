#ifndef IDT_H
#define IDT_H
#include "common.h"

// Stack layout built by isr_common (lowest address first)
struct regs {
    uint32_t gs, fs, es, ds;
    uint32_t edi, esi, ebp, esp_dummy, ebx, edx, ecx, eax;   // pushal order
    uint32_t int_no, err_code;
    uint32_t eip, cs, eflags;
    uint32_t useresp, ss;        // only valid if the interrupt came from ring 3
};

typedef void (*isr_t)(struct regs *);

void idt_init(void);
void isr_register(uint8_t vector, isr_t handler);
void page_fault_handler(struct regs *r);
void pic_unmask(uint8_t irq);

#endif