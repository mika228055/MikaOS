#!/bin/sh
# usage: gen_ksyms.sh kernel.elf > ksyms.c
echo '#include "common.h"'
echo 'struct ksym { uint32_t addr, size; const char *name; };'
echo 'const struct ksym ksyms[] __attribute__((section(".ksyms"), used)) = {'
nm -n -S --defined-only "$1" | awk '
    NF==4 && $3 ~ /^[tTwW]$/ && $4 !~ /^_ktext_/ { printf "{0x%s,0x%s,\"%s\"},\n", $1, $2, $4 }
    NF==3 && $2 ~ /^[tTwW]$/ && $3 !~ /^_ktext_/ { printf "{0x%s,0,\"%s\"},\n", $1, $3 }'
echo '};'
echo 'const uint32_t ksyms_count = sizeof ksyms / sizeof ksyms[0];'