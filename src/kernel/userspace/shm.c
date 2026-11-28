#include "userspace/proc.h"
#include "mem/vmm.h"
#include "ksys.h"
#include "kabi.h"
#include "mem/shobj.h"

#define NSEG       32
#define SEG_MAX    (64u << 20)
#define IPC_CREAT  01000
#define IPC_EXCL   02000
#define SHM_RDONLY 010000
#define SHM_RND    020000
#define IPC_RMID   0
#define IPC_SET    1
#define IPC_STAT   2

int ok_w(void *p, uint32_t n);
struct vma *vma_find(struct mm *m, uint32_t addr);

struct seg { int used, key, dead; struct shobj *obj; uint32_t size, cpid; };
static struct seg segs[NSEG];

static void seg_reap(void)                                      // a removed segment is freed once nothing is attached
{
    for (int i = 0; i < NSEG; i++)
        if (segs[i].used && segs[i].dead && segs[i].obj->refs == 1) {
            shobj_put(segs[i].obj);
            segs[i].used = 0;
        }
}

static int sys_shmget(int key, uint32_t size, int flg)
{
    seg_reap();
    if (key != 0)                                                   // key 0 = IPC_PRIVATE: always a new segment
        for (int i = 0; i < NSEG; i++)
            if (segs[i].used && segs[i].key == key) {
                if ((flg & IPC_CREAT) && (flg & IPC_EXCL)) return -EEXIST;
                if (size > segs[i].size) return -EINVAL;
                return i;
            }
    if (key != 0 && !(flg & IPC_CREAT)) return -ENOENT;
    if (size == 0 || size > SEG_MAX) return -EINVAL;
    for (int i = 0; i < NSEG; i++) {
        if (segs[i].used) continue;
        struct shobj *o = shobj_new((size + PAGE_SIZE - 1) / PAGE_SIZE);
        if (!o) return -ENOMEM;
        segs[i].used = 1; segs[i].key = key; segs[i].obj = o; segs[i].size = size; segs[i].cpid = (uint32_t)current->tgid;
        return i;
    }
    return -ENOSPC;
}

static int sys_shmat(int id, uint32_t addr, int flg)                // returns the address (never in the -4095..-1 error range)
{
    if (id < 0 || id >= NSEG || !segs[id].used) return -EINVAL;
    struct seg *s = &segs[id];
    struct mm *m = current->mm;
    uint32_t len = (s->size + PAGE_SIZE - 1) & ~(PAGE_SIZE - 1), va;
    if (addr) {
        if (flg & SHM_RND) addr &= ~0xFFFu;
        if ((addr & 0xFFF) || addr < PAGE_SIZE || addr >= USER_TOP || len > USER_TOP - addr) return -EINVAL;
        for (uint32_t a = addr; a < addr + len; a += PAGE_SIZE)
            if (vma_find(m, a) || vmm_virt_to_phys(m->pd, a)) return -EINVAL;
        va = addr;
    } else {
        if (m->mmap_base - MMAP_BOTTOM < len) return -ENOMEM;
        va = m->mmap_base - len;
        m->mmap_base = va;
    }
    uint32_t fl = PG_USER | ((flg & SHM_RDONLY) ? 0 : PG_RW);
    if (vma_add(m, va, va + len, fl, 0, 0, s->obj) < 0) return -ENOMEM;
    return (int)va;
}

static int sys_shmdt(uint32_t addr)
{
    struct mm *m = current->mm;
    struct vma *v = vma_find(m, addr);
    if (!v || !v->shm || v->start != addr) return -EINVAL;
    uint32_t s = v->start, e = v->end;                              // vma_remove_range may free v
    vmm_free_pages(m->pd, s, (e - s) / PAGE_SIZE);                  // PG_DEVICE pages: unmapped, not freed
    if (vma_remove_range(m, s, e) < 0) return -ENOMEM;
    seg_reap();
    return 0;
}

static int sys_shmctl(int id, int cmd, uint32_t buf)
{
    if (id < 0 || id >= NSEG || !segs[id].used) return -EINVAL;
    struct seg *s = &segs[id];
    switch (cmd & 0xFF) {                                           // musl ORs in IPC_64 (0x100)
    case IPC_RMID:
        s->dead = 1;                                            // Linux keeps it attachable until the last detach
        s->key = 0;                                             // and its key becomes private
        seg_reap();
        return 0;
    case IPC_STAT: {                                                // struct shmid64_ds, 84 bytes on i386 (layout from memory: verify)
        if (!ok_w((void *)buf, 84)) return -EFAULT;
        uint32_t *w = (uint32_t *)buf;
        for (int i = 0; i < 21; i++) w[i] = 0;
        w[0] = (uint32_t)s->key;
        w[5] = 0600;                                                // shm_perm.mode (a u16 at offset 20)
        w[9]  = s->size;                                            // shm_segsz  @36
        w[16] = s->cpid;                                            // shm_cpid   @64
        w[18] = (uint32_t)(s->obj->refs - 1);                       // shm_nattch @72: refs minus the segment's own
        return 0;
    }
    case IPC_SET: case 11: case 12: return 0;                       // IPC_SET, SHM_LOCK, SHM_UNLOCK
    }
    return -EINVAL;
}

/* the i386 multiplexer: ipc(call, first, second, third, ptr, fifth) */
int sys_ipc(uint32_t call, uint32_t first, uint32_t second, uint32_t third, uint32_t ptr)
{
    uint32_t ver = call >> 16;
    call &= 0xFFFF;
    switch (call) {
    case 21: {                                                      // SHMAT: first = id, second = flags, third = &result, ptr = address hint
        if (ver != 1 && !ok_w((void *)third, 4)) return -EFAULT;    // check before attaching, so nothing leaks
        int r = sys_shmat((int)first, ptr, (int)second);
        if (r < 0 && r > -4096) return r;
        if (ver == 1) return r;
        *(uint32_t *)third = (uint32_t)r;
        return 0;
    }
    case 22: return sys_shmdt(ptr);
    case 23: return sys_shmget((int)first, second, (int)third);
    case 24: return sys_shmctl((int)first, (int)second, ptr);
    }
    return -ENOSYS;
}

/* direct syscalls (Linux 5.1+ on i386) */
int sys_shmget_d(int key, uint32_t size, int flg) { return sys_shmget(key, size, flg); }
int sys_shmat_d(int id, uint32_t addr, int flg)   { return sys_shmat(id, addr, flg); }
int sys_shmdt_d(uint32_t addr)                    { return sys_shmdt(addr); }
int sys_shmctl_d(int id, int cmd, uint32_t buf)   { return sys_shmctl(id, cmd, buf); }