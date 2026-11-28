// elf.c
#include "userspace/elf.h"
#include "mem/vmm.h"

static void copy(void *d, const void *s, uint32_t n) { uint8_t *a = d; const uint8_t *b = s; while (n--) *a++ = *b++; }

static const Elf32_Phdr *check(const uint8_t *file, uint32_t size, const Elf32_Ehdr **ehp)
{
    if (size < sizeof(Elf32_Ehdr)) return 0;
    const Elf32_Ehdr *eh = (const Elf32_Ehdr *)file;
    if (eh->e_ident[0] != 0x7F || eh->e_ident[1] != 'E' || eh->e_ident[2] != 'L' || eh->e_ident[3] != 'F') return 0;
    if (eh->e_ident[4] != 1 || eh->e_ident[5] != 1) return 0;                          // 32-bit, little endian
    if ((eh->e_type != ET_EXEC && eh->e_type != ET_DYN) || eh->e_machine != EM_386) return 0;
    if (eh->e_phentsize != sizeof(Elf32_Phdr) || eh->e_phnum == 0 || eh->e_phnum > 64) return 0;
    if (eh->e_phoff > size || (uint32_t)eh->e_phnum * sizeof(Elf32_Phdr) > size - eh->e_phoff) return 0;
    *ehp = eh;
    return (const Elf32_Phdr *)(file + eh->e_phoff);
}

int elf_span(const uint8_t *file, uint32_t size, uint32_t *lo, uint32_t *hi)
{
    const Elf32_Ehdr *eh;
    const Elf32_Phdr *ph = check(file, size, &eh);
    if (!ph) return -1;
    uint32_t l = 0xFFFFFFFFu, h = 0;
    for (int i = 0; i < eh->e_phnum; i++) {
        if (ph[i].p_type != PT_LOAD || !ph[i].p_memsz) continue;
        if (ph[i].p_vaddr > 0xFFFFF000u || ph[i].p_memsz > 0xFFFFF000u - ph[i].p_vaddr) return -1;
        uint32_t s = ph[i].p_vaddr & ~0xFFFu, e = (ph[i].p_vaddr + ph[i].p_memsz + 0xFFF) & ~0xFFFu;
        if (s < l) l = s;
        if (e > h) h = e;
    }
    if (l >= h) return -1;
    *lo = l; *hi = h;
    return 0;
}

int elf_load(uint32_t *pd, const uint8_t *file, uint32_t size, uint32_t load_addr, struct elf_info *info)
{
    const Elf32_Ehdr *eh;
    const Elf32_Phdr *ph = check(file, size, &eh);
    uint32_t lo, hi, bias = 0, phdr_va = 0;
    if (!ph || elf_span(file, size, &lo, &hi) < 0) return -1;

    uint8_t *z = (uint8_t *)info;
    for (uint32_t i = 0; i < sizeof *info; i++) z[i] = 0;

    if (eh->e_type == ET_DYN) {
        if ((load_addr & 0xFFF) || load_addr < PAGE_SIZE || hi - lo > USER_TOP - load_addr) return -1;
        bias = load_addr - lo;                                                         // modular arithmetic: va = vaddr + bias
    } else if (lo < PAGE_SIZE || hi > USER_TOP) {
        return -1;
    }
    uint32_t entry = eh->e_entry + bias;
    if (entry < lo + bias || entry >= hi + bias) return -1;

    for (int i = 0; i < eh->e_phnum; i++) {
        uint32_t off = ph[i].p_offset, fsz = ph[i].p_filesz, msz = ph[i].p_memsz;

        if (ph[i].p_type == PT_INTERP) {
            if (fsz == 0 || fsz >= sizeof info->interp || off > size || fsz > size - off) return -1;
            copy(info->interp, file + off, fsz);
            info->interp[fsz] = 0;
            info->has_interp = 1;
            continue;
        }
        if (ph[i].p_type != PT_LOAD || msz == 0) continue;
        if (fsz > msz || off > size || fsz > size - off) return -1;

        uint32_t va = ph[i].p_vaddr + bias;
        uint32_t start = va & ~0xFFFu, end = (va + msz + 0xFFF) & ~0xFFFu;
        uint32_t flags = PG_USER | ((ph[i].p_flags & PF_W) ? PG_RW : 0);

        for (uint32_t a = start; a < end; a += PAGE_SIZE) {
            uint32_t phys = vmm_virt_to_phys(pd, a);
            if (!phys) { if (vmm_alloc_pages(pd, a, 1, flags) < 0) return -1; }
            else if (flags & PG_RW) vmm_map(pd, a, phys, flags);                       // page shared with the previous segment
        }
        for (uint32_t n = 0; n < fsz; ) {
            uint32_t dst = va + n, phys = vmm_virt_to_phys(pd, dst);
            uint32_t chunk = PAGE_SIZE - (dst & 0xFFF);
            if (chunk > fsz - n) chunk = fsz - n;
            copy(kmap(KM_A, phys), file + off + n, chunk);      // was: copy(P2V(phys), ...)
            n += chunk;
        }
        if (eh->e_phoff >= off && eh->e_phoff - off < fsz) phdr_va = va + (eh->e_phoff - off);
    }

    info->entry = entry;
    info->brk   = hi + bias;
    info->phdr  = phdr_va;
    info->phent = eh->e_phentsize;
    info->phnum = eh->e_phnum;
    info->bias  = bias;
    return 0;
}