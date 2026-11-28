#include "mem/utils.h"
#include "term/term.h"

void *memcpy(void *dest, const void *src, uint32_t n) {
    uint8_t *d = (uint8_t *)dest;
    const uint8_t *s = (uint8_t *)src;

    while (n--) {
        *d++ = *s++;
    }

    return dest;
}

int memcmp(const void *s1, const void *s2, uint32_t n) {
    const unsigned char *p1 = s1;
    const unsigned char *p2 = s2;

    for (uint32_t i = 0; i < n; i++) {
        if (p1[i] != p2[i]) {
            return (int)p1[i] - (int)p2[i];
        }
    }
    return 0;
}

void *memset(void *dest, int value, uint32_t count) {
    unsigned char *ptr = (unsigned char *)dest;
    while (count--) {
        *ptr++ = (unsigned char)value;
    }
    return dest;
}