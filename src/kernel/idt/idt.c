#include "idt/idt.h"
#include "mem/vmm.h"
#include "mem/pmm.h"
#include "userspace/ksignal.h"
#include "term/term.h"
#include "term/printf.h"
#include "ksym.h"
#include "userspace/proc.h"      // print(); adjust the path to your tree

struct idt_entry {
    uint16_t base_lo;
    uint16_t sel;
    uint8_t  zero;
    uint8_t  flags;
    uint16_t base_hi;
} __attribute__((packed));

struct idt_ptr { uint16_t limit; uint32_t base; } __attribute__((packed));

static struct idt_entry idt[256];
static isr_t handlers[256];
 
extern uint32_t isr_stub_table[48];
extern void isr128(void);

static inline void port_out(uint16_t p, uint8_t v) { asm volatile("outb %0, %1" :: "a"(v), "Nd"(p)); }

static inline uint8_t port_in(uint16_t p) { uint8_t v; asm volatile("inb %1, %0" : "=a"(v) : "Nd"(p)); return v; }

void pic_unmask(uint8_t irq)
{
    uint16_t port = irq < 8 ? 0x21 : 0xA1;
    port_out(port, port_in(port) & ~(1 << (irq & 7)));
    if (irq >= 8) port_out(0x21, port_in(0x21) & ~(1 << 2));   // cascade line
}

static int exc_signal(uint32_t n)       // map CPU exceptions to Linux signal numbers
{
    switch (n) {
    case 0: case 16: case 19: return 8;   // SIGFPE
    case 6:                   return 4;   // SIGILL
    case 1: case 3:           return 5;   // SIGTRAP
    default:                  return 11;  // SIGSEGV
    }
}

static void idt_set(int n, uint32_t base, uint8_t flags)
{
    idt[n].base_lo = base & 0xFFFF;
    idt[n].base_hi = (base >> 16) & 0xFFFF;
    idt[n].sel     = 0x08;          // kernel code segment
    idt[n].zero    = 0;
    idt[n].flags   = flags;         // 0x8E = present, ring 0, 32-bit interrupt gate
}

static void bp_handler(struct regs *r) {
    print("bp: eip=%X cs=%X eflags=%X int=%u err=%X\n",
          r->eip, r->cs, r->eflags, r->int_no, r->err_code);
}

static void pic_remap(void)
{
    port_out(0x20, 0x11); port_out(0xA0, 0x11);   // start init
    port_out(0x21, 0x20); port_out(0xA1, 0x28);   // vector offsets: 32..39, 40..47
    port_out(0x21, 0x04); port_out(0xA1, 0x02);   // cascade wiring
    port_out(0x21, 0x01); port_out(0xA1, 0x01);   // 8086 mode
    port_out(0x21, 0xFF); port_out(0xA1, 0xFF);   // mask every IRQ for now
}

void idt_init(void)
{
    for (int i = 0; i < 48; i++) idt_set(i, isr_stub_table[i], 0x8E);
    idt_set(128, (uint32_t)isr128, 0xEE);          // DPL 3: user code may execute int 0x80

    pic_remap();

    static struct idt_ptr p;
    p.limit = sizeof idt - 1;
    p.base  = (uint32_t)&idt;
    asm volatile("lidt (%0)" :: "r"(&p));

    isr_register(14, page_fault_handler);
    isr_register(3, bp_handler);
    // don't `sti` yet: no IRQ handlers exist, and all IRQs are masked anyway
}

void isr_register(uint8_t v, isr_t h) { handlers[v] = h; }

static const char *exc_names[32] = {
    "divide error", "debug", "NMI", "breakpoint", "overflow", "bound range",
    "invalid opcode", "device not available", "DOUBLE FAULT", "coprocessor overrun",
    "invalid TSS", "segment not present", "stack fault", "general protection",
    "page fault", "reserved", "x87 FPU error", "alignment check", "machine check",
    "SIMD FP exception", "virtualization", "control protection", "reserved", "reserved",
    "reserved", "reserved", "reserved", "reserved", "reserved", "reserved", "reserved", "reserved"
};

static void panic_dump(struct regs *r)
{
    term_set_graphics(0);                                    // X may own the screen: the report must be visible
    char why[200];
    if (r->int_no == 14) {
        uint32_t cr2, e = r->err_code;
        asm volatile("mov %%cr2, %0" : "=r"(cr2));
        snprintf_(why, sizeof why, "BUG: unable to handle %s at %08X\n#PF: %s access (%s), %s",
                  cr2 < 4096 ? "kernel NULL pointer dereference" : cr2 < USER_TOP ? "page fault on a user address" : "kernel paging request",
                  cr2, (e & 16) ? "instruction fetch" : (e & 2) ? "write" : "read",
                  (e & 1) ? "protection violation" : "page not present", (e & 4) ? "user mode" : "supervisor mode");
    } else {
        snprintf_(why, sizeof why, "kernel exception: %s", r->int_no < 32 ? exc_names[r->int_no] : "?");
    }
    crash_kernel_report(r, why);
    for (;;) asm volatile("cli; hlt");
}

void page_fault_handler(struct regs *r)
{
    uint32_t cr2;
    asm volatile("mov %%cr2, %0" : "=r"(cr2));
    uint32_t e = r->err_code;

    // untouched kernel heap page -> map a fresh one
    if (!(e & 1) && cr2 >= KHEAP_START && cr2 < KHEAP_END && !(e & 4)) {
        if (vmm_alloc_pages(vmm_kernel_pd(), cr2 & ~0xFFFu, 1, PG_RW) == 0)
            return;
    }

    // the kernel itself touched an unmapped user page (a syscall writing into a lazy buffer)
    if (!(e & 4) && !(e & 1) && cr2 < USER_TOP) {
        if (vma_fault(cr2, (e & 2) != 0)) return;
        if (stack_grow_to(cr2)) return;
    }

    if (e & 4) {                                                   // fault from user mode
        if (!(e & 1) && stack_grow(r, cr2)) return;                // just below the stack: grow it
        if (!(e & 1) && cr2 < USER_TOP && vma_fault(cr2, (e & 2) != 0))
            return;                                                // lazily mapped page: retry the instruction

        print("\n*** PAGE FAULT ***\n");
        print("address=%X eip=%X err=%X\n", cr2, r->eip, e);
        print("%s, %s, from %s%s%s\n",
          (e & 1) ? "protection violation" : "page not present",
          (e & 2) ? "write" : "read",
          (e & 4) ? "user mode" : "kernel mode",
          (e & 8) ? ", reserved bit set" : "",
          (e & 16) ? ", instruction fetch" : "");
        
        crash_user_report(r, cr2);
        sig_force(SIGSEGV, (e & 1) ? 2 : 1, cr2);
        sig_force(SIGSEGV, (e & 1) ? 2 : 1, cr2);
        return;
    } else if (r->int_no < 32) {
        if (r->cs & 3) {
            print("\n[process killed: exception %u at eip=%X]\n", r->int_no, r->eip);
            proc_exit(-(int)r->int_no);
        }
        panic_dump(r);
    }
    for (;;) asm volatile("cli; hlt");
}
void isr_handler(struct regs *r)
{
    if (r->int_no >= 32 && r->int_no < 48) {          // acknowledge first
        if (r->int_no >= 40) port_out(0xA0, 0x20);
        port_out(0x20, 0x20);
    }
    if (handlers[r->int_no]) {
        handlers[r->int_no](r);
    } else if (r->int_no < 32) {
        if (r->cs & 3) { crash_user_report(r, 0); sig_force(exc_signal(r->int_no), 1, r->eip); }
        else panic_dump(r);
    }

    if (r->cs & 3) signal_deliver(r);
}