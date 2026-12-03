#pragma once
#include "common.h"
#include "term/term.h"

struct regs;

const char *ksym_lookup(uint32_t pc, uint32_t *off, uint32_t *size);
void ksym_trace(uint32_t eip, uint32_t ebp);               // call trace from a given eip and frame pointer
void ksym_trace_here(void);                                // trace from the caller of this function
void crash_kernel_report(const struct regs *r, const char *why);
void crash_user_report(const struct regs *r, uint32_t cr2);

#define kpanic(...) do { term_set_graphics(0); print("\nKernel panic: "); print(__VA_ARGS__); print("\n"); \
                         ksym_trace_here(); for (;;) asm volatile("cli; hlt"); } while (0)
#define BUG_ON(c)   do { if (c) kpanic("BUG at %s:%d: %s", __FILE__, __LINE__, #c); } while (0)