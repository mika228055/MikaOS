#pragma once
#include "userspace/proc.h"
#include "mem/vmm.h"
static inline int uok_r(const void *p, uint32_t n) { return vmm_user_range_ok(current->mm->pd, (uint32_t)p, n, 0); }
static inline int uok_w(void *p, uint32_t n)       { return vmm_user_range_ok(current->mm->pd, (uint32_t)p, n, 1); }