#include "userspace/proc.h"
#include "idt/idt.h"

volatile uint32_t ticks;
struct timespec { uint64_t sec; uint64_t nsec };

static inline void outb(uint16_t p, uint8_t v) { asm volatile("outb %0, %1" :: "a"(v), "Nd"(p)); }

static void timer_handler(struct regs *r)
{
    ticks++;
    sched_tick(r);
}

void timer_init(void)
{
    uint32_t div = 1193182 / TIMER_HZ;
    outb(0x43, 0x36);                       // channel 0, lo/hi byte, square wave
    outb(0x40, div & 0xFF);
    outb(0x40, (div >> 8) & 0xFF);
    isr_register(32, timer_handler);
    pic_unmask(0);
}