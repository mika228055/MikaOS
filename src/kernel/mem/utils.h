#ifndef UTILS_H
#define UTILS_H

#include "common.h"

void *memcpy(void *dest, const void *src, uint32_t n);
int memcmp(const void *s1, const void *s2, uint32_t n);
void *memset(void *dest, int value, uint32_t count);

#endif