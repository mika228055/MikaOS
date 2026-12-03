#include "common.h"
struct ksym { uint32_t addr, size; const char *name; };
const struct ksym ksyms[1] __attribute__((section(".ksyms"), used)) = { { 0, 0, "" } };
const uint32_t ksyms_count = 0;