#include "ksym.h"
#include "idt/idt.h"
#include "mem/vmm.h"
#include "userspace/proc.h"
#include "term/printf.h"

struct ksym { uint32_t addr, size; const char *name; };
extern const struct ksym ksyms[];
extern const uint32_t ksyms_count;
extern char _ktext_start[], _ktext_end[], stack_bottom[], stack_top[];

static int in_text(uint32_t a) { return a >= (uint32_t)_ktext_start && a < (uint32_t)_ktext_end; }

const char *ksym_lookup(uint32_t pc, uint32_t *off, uint32_t *size)
{
    if (!ksyms_count || pc < ksyms[0].addr) return 0;
    uint32_t lo = 0, hi = ksyms_count;                           // last entry with addr <= pc
    while (hi - lo > 1) { uint32_t mid = (lo + hi) / 2; if (ksyms[mid].addr <= pc) lo = mid; else hi = mid; }
    const struct ksym *s = &ksyms[lo];
    if (s->size ? pc >= s->addr + s->size : pc - s->addr > 0x400) return 0;
    *off = pc - s->addr; *size = s->size;
    return s->name;
}

static void sym_text(uint32_t pc, int is_return, char *b, int n)
{
    uint32_t off, size;
    const char *name = ksym_lookup(is_return ? pc - 1 : pc, &off, &size);    // a return address may point past a noreturn call
    if (!name) { snprintf_(b, n, "?"); return; }
    snprintf_(b, n, "%s+0x%X/0x%X", name, is_return ? off + 1 : off, size);
}

static void frame(uint32_t pc, int is_return, int reliable)
{
    char s[96];
    sym_text(pc, is_return, s, sizeof s);
    print(" %s[<%08X>] %s\n", reliable ? "" : "? ", pc, s);
}

static int on_kstack(uint32_t p)
{
    uint32_t lo, hi;
    if (current && current->kstack_top) { hi = current->kstack_top; lo = hi - KSTACK_SIZE; }
    else                                { lo = (uint32_t)stack_bottom; hi = (uint32_t)stack_top; }      // the boot thread
    return p >= lo && p + 8 <= hi;
}

void ksym_trace(uint32_t eip, uint32_t ebp)
{
    print("Call Trace:\n");
    frame(eip, 0, 1);
    for (int i = 0; i < 24 && !(ebp & 3) && on_kstack(ebp); i++) {
        uint32_t *fp = (uint32_t *)ebp, ret = fp[1];
        if (!in_text(ret)) break;
        frame(ret, 1, 1);
        if (fp[0] <= ebp) break;
        ebp = fp[0];
    }
}

void ksym_trace_here(void)
{
    uint32_t *fp = __builtin_frame_address(0);
    ksym_trace((uint32_t)__builtin_return_address(0), fp[0]);
}

static void kstack_dump(uint32_t sp)
{
    print("Stack:");
    for (int i = 0; i < 24; i++) {
        uint32_t a = (sp & ~3u) + 4u * (uint32_t)i;
        if (!on_kstack(a)) break;
        if (i % 6 == 0) print("\n %08X:", a);
        print(" %08X", *(uint32_t *)a);
    }
    print("\n");
}

static void kstack_scan(uint32_t sp)                    // words that look like code addresses: catches frames the chain missed
{
    print("Stack scan (unreliable):\n");
    int shown = 0;
    for (uint32_t a = sp & ~3u; shown < 12 && a < (sp & ~3u) + 1024 && on_kstack(a); a += 4)
        if (in_text(*(uint32_t *)a)) { frame(*(uint32_t *)a, 1, 0); shown++; }
}

static int read_byte(uint32_t va, int user, uint8_t *o)
{
    if (!user) { if (!in_text(va)) return 0; *o = *(const uint8_t *)va; return 1; }
    if (!current || !current->mm) return 0;
    uint32_t ph = vmm_virt_to_phys(current->mm->pd, va);
    if (!ph) return 0;
    *o = *(const uint8_t *)kmap(KM_A, ph);
    return 1;
}

static void code_bytes(uint32_t eip, int user)
{
    print("Code:");
    for (uint32_t a = eip - 16; a < eip + 8; a++) {
        uint8_t b;
        if (!read_byte(a, user, &b)) { print(a == eip ? " <??>" : " ??"); continue; }
        print(a == eip ? " <%02X>" : " %02X", b);
    }
    print("\n");
}

void crash_kernel_report(const struct regs *r, const char *why)
{
    uint32_t cr0, cr2, cr3, cr4, kesp = (uint32_t)&r->useresp;      // ring 0 -> ring 0 pushes no esp: the old esp is right above eflags
    asm volatile("mov %%cr0, %0" : "=r"(cr0));
    asm volatile("mov %%cr2, %0" : "=r"(cr2));
    asm volatile("mov %%cr3, %0" : "=r"(cr3));
    asm volatile("mov %%cr4, %0" : "=r"(cr4));
    char s[96];
    sym_text(r->eip, 0, s, sizeof s);

    print("\n------------[ cut here ]------------\n%s\n", why);
    print("Oops: exception %u, error code %04X [#1]\n", r->int_no, r->err_code);
    print("CPU: 0 PID: %d TGID: %d Comm: %s  last syscall: %u\n",
          current ? current->pid : 0, current ? current->tgid : 0, current ? current->name : "", current ? current->syscall_nr : 0);
    print("EIP: %04X:%08X  %s\n", r->cs, r->eip, s);
    print("EFLAGS: %08X  ESP: %08X\n", r->eflags, kesp);
    print("EAX: %08X EBX: %08X ECX: %08X EDX: %08X\n", r->eax, r->ebx, r->ecx, r->edx);
    print("ESI: %08X EDI: %08X EBP: %08X\n", r->esi, r->edi, r->ebp);
    print("DS: %04X ES: %04X FS: %04X GS: %04X\n", r->ds, r->es, r->fs, r->gs);
    print("CR0: %08X CR2: %08X CR3: %08X CR4: %08X\n", cr0, cr2, cr3, cr4);
    kstack_dump(kesp);
    ksym_trace(r->eip, r->ebp);
    kstack_scan(kesp);
    code_bytes(r->eip, 0);
    print("---[ end trace ]---\n");
}

/* ---------- user-mode crashes ---------- */

static uint32_t lib_base(const struct vma *v)               // the lowest mapping of the same file: its load base for .so files
{
    uint32_t b = v->start;
    for (const struct vma *w = current->mm->vmas; w; w = w->next)
        if (w->file && v->file && w->file->ino == v->file->ino && w->file->sb == v->file->sb && w->start < b) b = w->start;
    return b;
}

static void annotate(uint32_t a, char *b, int n)
{
    b[0] = 0;
    const struct vma *v = (a >= 0x10000 && a < USER_TOP) ? vma_find(current->mm, a) : 0;
    if (v && v->path[0]) snprintf_(b, n, " (%s+0x%X)", v->path, a - lib_base(v));
}

void crash_user_report(const struct regs *r, uint32_t cr2)
{
    char a[96];
    print("\n[user crash] pid %d (%s) tgid %d exception %u err=%04X cr2=%08X\n",
          current->pid, current->name, current->tgid, r->int_no, r->err_code, cr2);
    annotate(r->eip, a, sizeof a);
    print(" EIP=%08X%s  ESP=%08X  EFLAGS=%08X  exe=%s\n", r->eip, a, r->useresp, r->eflags, current->exe);
    const struct vma *v = vma_find(current->mm, r->eip);
    if (v) print(" eip in mapping %08X-%08X  file offset %X  load base %08X  offset in file image %X\n",
                 v->start, v->end, v->off + (r->eip - v->start), lib_base(v), r->eip - lib_base(v));
    else   print(" eip is not in a lazy mapping: the program itself, ld.so, or unmapped memory\n");
    print(" EAX=%08X EBX=%08X ECX=%08X EDX=%08X ESI=%08X EDI=%08X EBP=%08X\n", r->eax, r->ebx, r->ecx, r->edx, r->esi, r->edi, r->ebp);
    code_bytes(r->eip, 1);
    print(" user stack:\n");
    for (int i = 0; i < 24; i++) {
        uint32_t va = (r->useresp & ~3u) + 4u * (uint32_t)i, w;
        uint32_t ph = vmm_virt_to_phys(current->mm->pd, va);
        if (!ph) break;
        w = *(const uint32_t *)kmap(KM_A, ph);
        annotate(w, a, sizeof a);
        print("  %08X: %08X%s\n", va, w, a);
    }
}