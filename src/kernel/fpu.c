// fpu.c
#include "common.h"

uint8_t fpu_init_state[512] __attribute__((aligned(16)));

int fpu_init(void)
{
    uint32_t eax, ebx, ecx, edx;
    asm volatile("cpuid" : "=a"(eax), "=b"(ebx), "=c"(ecx), "=d"(edx) : "a"(1));
    if (!(edx & (1u << 24))) return -1;                            // no FXSR: can't save SSE state

    uint32_t cr0, cr4;
    asm volatile("mov %%cr0, %0" : "=r"(cr0));
    cr0 &= ~(1u << 2);                                             // EM = 0: real FPU, no emulation
    cr0 |=  (1u << 1);                                             // MP = 1
    cr0 &= ~(1u << 3);                                             // TS = 0
    asm volatile("mov %0, %%cr0" :: "r"(cr0));
    asm volatile("mov %%cr4, %0" : "=r"(cr4));
    cr4 |= (1u << 9) | (1u << 10);                                 // OSFXSR | OSXMMEXCPT
    asm volatile("mov %0, %%cr4" :: "r"(cr4));
    asm volatile("fninit");
    asm volatile("fxsave %0" : "=m"(*(uint8_t (*)[512])fpu_init_state));
    return 0;
}

static inline void fpu_save(void *area)    { asm volatile("fxsave %0"  : "=m"(*(uint8_t (*)[512])area) :: "memory"); }
static inline void fpu_restore(void *area) { asm volatile("fxrstor %0" :: "m"(*(uint8_t (*)[512])area) : "memory"); }