#pragma once
#include "common.h"

void  kheap_init(void);
void *kmalloc(size_t size);
void *kzalloc(size_t size);
void *krealloc(void *p, size_t size);
void  kfree(void *p);
void  kheap_selftest(void);
void  kheap_stats(uint32_t *used, uint32_t *free_bytes, uint32_t *blocks);