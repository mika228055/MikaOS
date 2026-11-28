// elf.h
#ifndef ELF_H
#define ELF_H
#include "common.h"

typedef struct {
    uint8_t  e_ident[16];
    uint16_t e_type, e_machine;
    uint32_t e_version, e_entry, e_phoff, e_shoff, e_flags;
    uint16_t e_ehsize, e_phentsize, e_phnum, e_shentsize, e_shnum, e_shstrndx;
} __attribute__((packed)) Elf32_Ehdr;

typedef struct {
    uint32_t p_type, p_offset, p_vaddr, p_paddr, p_filesz, p_memsz, p_flags, p_align;
} __attribute__((packed)) Elf32_Phdr;

struct elf_info {
    uint32_t entry, brk, phdr, phent, phnum, bias;
    int has_interp;
    char interp[128];
};

#define ET_EXEC 2
#define EM_386  3
#define PT_LOAD 1
#define PF_X 1
#define PF_W 2
#define PF_R 4
#define ET_DYN  3
#define PT_LOAD 1
#define PT_INTERP 3


// Maps all PT_LOAD segments into `pd`. Returns 0 on success.
// *brk receives the first page-aligned address after the highest segment.
int elf_span(const uint8_t *file, uint32_t size, uint32_t *lo, uint32_t *hi);       // page-aligned extent of the PT_LOAD segments
int elf_load(uint32_t *pd, const uint8_t *file, uint32_t size, uint32_t load_addr, struct elf_info *info);
#endif