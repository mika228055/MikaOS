#include "fs/vfs.h"
#include "fs/file.h"
#include "userspace/proc.h"
#include "idt/ktime.h"
#include "mem/pmm.h"
#include "mem/vmm.h"
#include "mem/kheap.h"
#include "term/printf.h"
#include "fs/mount.h"
#include "term/term.h"
#include "kabi.h"

struct process *proc_slot(int i);
struct process *proc_find(int pid);
int proc_count(void);
uint32_t pmm_total_frames(void);

/* inode number = pid(19 bits) | kind(5 bits) | arg(8 bits): everything a node needs to know */
#define INO(pid, kind, arg) (((uint32_t)(pid) << 13) | ((uint32_t)(kind) << 8) | (uint32_t)(arg))
#define I_PID(i)  ((i) >> 13)
#define I_KIND(i) (((i) >> 8) & 31)
#define I_ARG(i)  ((i) & 255)
#define MAXPID    0x7FFFF

enum { K_ROOT = 1, K_SELF, K_MEMINFO, K_UPTIME, K_CPUINFO, K_VERSION, K_LOADAVG, K_MOUNTS,
       K_PIDDIR, K_CMDLINE, K_STAT, K_STATUS, K_EXE, K_CWD, K_FDDIR, K_FD, K_IDMAP, K_MOUNTINFO, K_FILESYSTEMS, K_SYS, K_NSDIR, K_NS };

struct ent { const char *name; int kind; };
static const struct ent top_ents[] = { {"self", K_SELF}, {"meminfo", K_MEMINFO}, {"uptime", K_UPTIME}, {"cpuinfo", K_CPUINFO},
                                       {"version", K_VERSION}, {"loadavg", K_LOADAVG}, {"mounts", K_MOUNTS}, {"sys", K_SYS},
                                       {"filesystems", K_FILESYSTEMS} };
static const struct ent pid_ents[] = { {"cmdline", K_CMDLINE}, {"stat", K_STAT}, {"status", K_STATUS},
                                       {"exe", K_EXE}, {"cwd", K_CWD}, {"fd", K_FDDIR}, {"uid_map", K_IDMAP},
                                       {"gid_map", K_IDMAP}, {"setgroups", K_IDMAP}, {"ns", K_NSDIR},
                                       {"mounts", K_MOUNTS}, {"mountinfo", K_MOUNTINFO} };
#define NTOP ((uint32_t)(sizeof top_ents / sizeof top_ents[0]))
#define NPID ((uint32_t)(sizeof pid_ents / sizeof pid_ents[0]))

static struct superblock proc_sb = { "proc", 5, 0 };
static struct inode proc_root;
static const struct inode_ops proc_ops;

struct sysent { const char *name; int parent; int dir; const char *text; };
static const struct sysent systab[] = {
    /*  0 */ { "sys",                  -1, 1, 0 },
    /*  1 */ { "kernel",                0, 1, 0 },
    /*  2 */ { "overflowuid",           1, 0, "65534\n" },
    /*  3 */ { "overflowgid",           1, 0, "65534\n" },
    /*  4 */ { "hostname",              1, 0, "mikaos\n" },
    /*  5 */ { "ostype",                1, 0, "Linux\n" },
    /*  6 */ { "osrelease",             1, 0, "5.10.0-mikaos\n" },
    /*  7 */ { "pid_max",               1, 0, "32768\n" },
    /*  8 */ { "user",                  0, 1, 0 },
    /*  9 */ { "max_user_namespaces",   8, 0, "1024\n" },
    /* 10 */ { "max_mnt_namespaces",    8, 0, "1024\n" },
    /* 11 */ { "max_pid_namespaces",    8, 0, "1024\n" },
    /* 12 */ { "vm",                    0, 1, 0 },
    /* 13 */ { "overcommit_memory",    12, 0, "0\n" },
    /* 14 */ { "max_map_count",        12, 0, "65530\n" },
    /* 15 */ { "fs",                    0, 1, 0 },
    /* 16 */ { "file-max",             15, 0, "100000\n" },
};
#define NSYS ((int)(sizeof systab / sizeof systab[0]))

static int  seq(const char *a, const char *b) { while (*a && *a == *b) { a++; b++; } return *a == *b; }
static void scopy(char *d, const char *s)     { while ((*d++ = *s++)) ; }
static int u2s(uint32_t v, char *o) { char t[11]; int n = 0, i = 0; do { t[n++] = (char)('0' + v % 10); v /= 10; } while (v); while (n) o[i++] = t[--n]; o[i] = 0; return i; }
static int parse_u(const char *s, uint32_t *out, uint32_t max)
{
    if (!*s) return 0;
    uint32_t v = 0;
    for (; *s; s++) { if (*s < '0' || *s > '9') return 0; v = v * 10 + (uint32_t)(*s - '0'); if (v > max) return 0; }
    *out = v;
    return 1;
}
static int put_str(char *out, uint32_t size, const char *s)
{
    uint32_t n = 0;
    while (s[n]) n++;
    if (n > size) n = size;
    for (uint32_t i = 0; i < n; i++) out[i] = s[i];
    return (int)n;
}

struct inode *procfs_root(void)      { return &proc_root; }

static int kind_is_dir(int k)  { return k == K_ROOT || k == K_PIDDIR || k == K_FDDIR || k == K_NSDIR; }
static int kind_is_link(int k) { return k == K_SELF || k == K_EXE || k == K_CWD || k == K_FD || k == K_NS; }

static struct inode *mk(uint32_t pid, int kind, uint32_t arg)
{
    struct inode *n = kzalloc(sizeof *n);
    if (!n) return 0;
    n->sb = &proc_sb;
    n->ino = INO(pid, kind, arg);
    int isdir = kind == K_SYS ? systab[arg].dir : kind_is_dir(kind);
    n->mode = isdir ? (S_IFDIR | 0555) : kind_is_link(kind) ? (S_IFLNK | 0777) : (S_IFREG | 0444);
    n->nlink = isdir ? 2 : 1;
    n->ops = &proc_ops;
    struct process *own = pid ? proc_find((int)pid) : 0;
    if (own) { n->uid = own->euid; n->gid = own->egid; }
    return inode_get(n);                                   // ASSUMPTION: a zeroed inode starts at 0 refs, as for memfd
}

static const char *nsnames[] = { "cgroup", "ipc", "mnt", "net", "pid", "time", "user", "uts" };
#define NNS 8

static uint32_t ns_id(const struct process *p, uint32_t idx)
{
    switch (idx) {
    case 0: return 4026531835u;                                  // cgroup
    case 1: return 4026531839u;                                  // ipc
    case 2: return mount_ns_of(p)->id;                           // mnt: the only namespace that really exists per process
    case 3: return 4026531992u;                                  // net
    case 4: return 4026531836u;                                  // pid
    case 5: return 4026531834u;                                  // time
    case 6: return p->userns ? p->userns : 4026531837u;          // user: fake, but it does change after CLONE_NEWUSER
    default: return 4026531838u;                                 // uts
    }
}

/* ---------- generated contents ---------- */

static char state_char(const struct process *p)
{
    switch (p->state) {
    case P_RUNNING: case P_READY: return 'R';
    case P_ZOMBIE: return 'Z';
    case P_STOPPED: return 'T';
    default: return 'S';
    }
}
static struct superblock nsfs_sb = { "nsfs", 7, 0 };
static void ns_release(struct inode *in) { kfree(in); }
static const struct inode_ops nsfs_ops = { .release = ns_release };

static int p_follow(struct inode *in, struct inode **out)
{
    if (I_KIND(in->ino) != K_NS) return -38;                      // /proc/self, exe, cwd, fd/N: ordinary links
    struct process *p = proc_find((int)I_PID(in->ino));
    if (!p) return -2;
    struct inode *n = kzalloc(sizeof *n);
    if (!n) return -12;
    n->sb = &nsfs_sb; n->ino = ns_id(p, I_ARG(in->ino)); n->mode = S_IFREG | 0444; n->nlink = 1; n->ops = &nsfs_ops;
    *out = inode_get(n);
    return 0;
}


static const char *state_name(const struct process *p)
{
    switch (state_char(p)) { case 'R': return "running"; case 'Z': return "zombie"; case 'T': return "stopped"; default: return "sleeping"; }
}
static int nthreads(int tgid)
{
    int n = 0;
    for (int i = 0; i < MAX_PROCS; i++) {
        struct process *q = proc_slot(i);
        if (q && q->state != P_UNUSED && q->tgid == tgid) n++;
    }
    return n;
}
static uint32_t vsize(const struct process *p)
{
    if (!p->mm || p->mm == &dead_mm) return 0;
    return (p->mm->brk - p->mm->brk_start) + (USER_TOP - p->mm->mmap_base);       // address space in use, approximately
}

int mount_format(const struct mntns *ns, char *b, int cap, int info);
struct mntns *mount_ns_of(const struct process *p);

static int gen(uint32_t ino, char *b, int cap)
{
    uint32_t pid = I_PID(ino);
    int kind = (int)I_KIND(ino);
    switch (kind) {
    case K_MEMINFO: {
        uint32_t t = pmm_total_frames() * 4, f = pmm_free_frames() * 4;
        return snprintf_(b, cap, "MemTotal:       %u kB\nMemFree:        %u kB\nMemAvailable:   %u kB\nBuffers:               0 kB\n"
                                 "Cached:                0 kB\nSwapTotal:             0 kB\nSwapFree:              0 kB\n", t, f, f);
    }
    case K_UPTIME: {
        uint32_t s = ticks / TIMER_HZ, h = (ticks % TIMER_HZ) * 100 / TIMER_HZ;
        return snprintf_(b, cap, "%u.%02u %u.%02u\n", s, h, s, h);
    }
    case K_IDMAP: return snprintf_(b, cap, "         0          0 4294967295\n");
    case K_CPUINFO:
        return snprintf_(b, cap, "processor\t: 0\nvendor_id\t: MikaOS\ncpu family\t: 6\nmodel name\t: i686 (emulated)\n"
                                 "cpu MHz\t\t: 0\nflags\t\t: fpu tsc pse\n\n");
    case K_VERSION: return snprintf_(b, cap, "Linux version 5.10.0-mikaos (mikaos@mikaos) (gcc) #1\n");
    case K_LOADAVG: {
        int run = 0;
        for (int i = 0; i < MAX_PROCS; i++) { struct process *q = proc_slot(i); if (q && (q->state == P_READY || q->state == P_RUNNING)) run++; }
        return snprintf_(b, cap, "0.00 0.00 0.00 %d/%d %d\n", run, proc_count(), current->pid);
    }
    case K_FILESYSTEMS: return snprintf_(b, cap, "nodev\tproc\nnodev\tsysfs\nnodev\tdevfs\nnodev\tdevtmpfs\n\text2\n");
    case K_MOUNTS: case K_MOUNTINFO: {
        struct process *o = pid ? proc_find((int)pid) : current;
        return mount_format(mount_ns_of(o), b, cap, kind == K_MOUNTINFO);
    }
    case K_SYS: return put_str(b, cap, systab[I_ARG(ino)].text ? systab[I_ARG(ino)].text : "");
    case K_CMDLINE: case K_STAT: case K_STATUS: {
        struct process *p = proc_find((int)pid);
        if (!p) return -3;                                        // ESRCH
        if (kind == K_CMDLINE) {
            int n = p->cmdlen;
            if (n > cap) n = cap;
            for (int i = 0; i < n; i++) b[i] = p->cmdline[i];
            return n;
        }
        if (kind == K_STAT) {
            uint32_t vs = vsize(p);
            return snprintf_(b, cap, "%d (%s) %c %d %d %d 0 -1 0 0 0 0 0 0 0 0 0 20 0 %d 0 0 %u %u 4294967295 "
                                     "0 0 0 0 0 0 0 0 0 0 0 0 17 0 0 0 0 0 0\n",
                             p->pid, p->name, state_char(p), p->ppid, p->pgid, p->sid, nthreads(p->tgid), vs, vs >> 12);
        }
            return snprintf_(b, cap, "Name:\t%s\nState:\t%c (%s)\nTgid:\t%d\nPid:\t%d\nPPid:\t%d\n"
                                 "Uid:\t%u\t%u\t%u\t%u\nGid:\t%u\t%u\t%u\t%u\nThreads:\t%d\nVmSize:\t%u kB\n",
                         p->name, state_char(p), state_name(p), p->tgid, p->pid, p->ppid,
                         p->uid, p->euid, p->suid, p->euid, p->gid, p->egid, p->sgid, p->egid,
                         nthreads(p->tgid), vsize(p) >> 10);
        }
    }
    return -2;
}

static char genbuf[16384];                                          // never held across a sleep, so one buffer is enough

static int p_read(struct inode *in, uint32_t pos, void *out, uint32_t n)
{
    int len = gen(in->ino, genbuf, sizeof genbuf);
    if (len < 0) return len;
    if (len > (int)sizeof genbuf - 1) len = (int)sizeof genbuf - 1;
    if (pos >= (uint32_t)len) return 0;
    if (n > (uint32_t)len - pos) n = (uint32_t)len - pos;
    uint8_t *d = out; const uint8_t *s = (const uint8_t *)genbuf + pos;
    for (uint32_t i = 0; i < n; i++) d[i] = s[i];
    return (int)n;
}

/* ---------- symlinks ---------- */

static int p_readlink(struct inode *in, char *out, uint32_t size)
{
    uint32_t pid = I_PID(in->ino);
    int kind = (int)I_KIND(in->ino);
    char t[300];
    if (kind == K_SELF) { u2s((uint32_t)current->tgid, t); return put_str(out, size, t); }

    struct process *p = proc_find((int)pid);
    if (!p) return -2;
    if (kind == K_NS) { snprintf_(t, sizeof t, "%s:[%u]", nsnames[I_ARG(in->ino)], ns_id(p, I_ARG(in->ino))); return put_str(out, size, t); }
    if (kind == K_CWD) { snprintf_(t, sizeof t, "/%s", p->cwd); return put_str(out, size, t); }
    if (kind == K_EXE) {
        if (!p->exe[0]) return -2;
        if (p->exe[0] == '/') return put_str(out, size, p->exe);
        snprintf_(t, sizeof t, "/%s%s%s", p->cwd, p->cwd[0] ? "/" : "", p->exe);
        return put_str(out, size, t);
    }
    /* K_FD: what is this descriptor? */
    struct file *f = p->files ? p->files->fds[I_ARG(in->ino)] : 0;
    if (!f) return -2;
    if (f->path) { snprintf_(t, sizeof t, "/%s", f->path); return put_str(out, size, t); }       // directories
    switch (f->type) {
    case F_CONSOLE: return put_str(out, size, "/dev/console");
    case F_PIPE:    return put_str(out, size, "pipe:[1]");
    case F_SOCKET:  return put_str(out, size, "socket:[1]");
    case F_EPOLL:   return put_str(out, size, "anon_inode:[eventpoll]");
    case F_EVENT:   return put_str(out, size, "anon_inode:[eventfd]");
    case F_DEV:
        if (f->inode) {
            uint32_t r = f->inode->rdev;
            if (r == 0x1D00) return put_str(out, size, "/dev/fb0");
            if (r == 0x0500) return put_str(out, size, "/dev/tty");
            if (r == 0x0501) return put_str(out, size, "/dev/console");
            if (r == 0x0400) return put_str(out, size, "/dev/tty0");
            if (r == 0x0401) return put_str(out, size, "/dev/tty1");
            if ((r >> 8) == 0x0D) { snprintf_(t, sizeof t, "/dev/input/event%u", (r & 0xFF) - 64); return put_str(out, size, t); }
            if ((r >> 8) == 5 || (r >> 8) == 4) return put_str(out, size, "/dev/tty");
        }
        return put_str(out, size, "/dev/null");
    default:        return put_str(out, size, "anon_inode:[file]");     // regular files: the path isn't recorded yet
    }
}

/* ---------- directories ---------- */

static int p_lookup(struct inode *dir, const char *name, struct inode **out)
{
    uint32_t pid = I_PID(dir->ino), v, wpid = 0, warg = 0;
    int kind = (int)I_KIND(dir->ino), want = 0;

    if (kind == K_ROOT) {
        for (uint32_t i = 0; i < NTOP; i++) if (seq(name, top_ents[i].name)) { want = top_ents[i].kind; break; }
        if (!want && parse_u(name, &v, MAXPID) && proc_find((int)v)) { want = K_PIDDIR; wpid = v; }
    } else if (kind == K_PIDDIR) {
        if (!proc_find((int)pid)) return -2;
        for (uint32_t i = 0; i < NPID; i++) if (seq(name, pid_ents[i].name)) { want = pid_ents[i].kind; wpid = pid; break; }
    } else if (kind == K_FDDIR) {
        struct process *p = proc_find((int)pid);
        if (p && p->files && parse_u(name, &v, 255) && p->files->fds[v]) { want = K_FD; wpid = pid; warg = v; }
    } else if (kind == K_SYS) {
        int di = (int)I_ARG(dir->ino);
        if (!systab[di].dir) return -20;                              // ENOTDIR: a file
        for (int i = 0; i < NSYS; i++)
            if (systab[i].parent == di && seq(name, systab[i].name)) { want = K_SYS; wpid = 0; warg = (uint32_t)i; break; }
    } else if (kind == K_NSDIR) {
        if (!proc_find((int)pid)) return -2;
        for (uint32_t i = 0; i < NNS; i++) if (seq(name, nsnames[i])) { want = K_NS; wpid = pid; warg = i; break; }
    } else return -20;

    if (!want) return -2;
    struct inode *n = mk(wpid, want, warg);
    if (!n) return -12;
    *out = n;
    return 0;
}

static int p_readdir(struct inode *dir, uint32_t *pos, struct vfs_dirent *d)
{
    uint32_t pid = I_PID(dir->ino), i = *pos;
    int kind = (int)I_KIND(dir->ino);
    if (i == 0) { scopy(d->name, ".");  d->ino = dir->ino; d->type = 4; (*pos)++; return 1; }
    if (i == 1) { scopy(d->name, ".."); d->ino = INO(0, K_ROOT, 0); d->type = 4; (*pos)++; return 1; }
    i -= 2;

    if (kind == K_ROOT) {
        if (i < NTOP) {
            scopy(d->name, top_ents[i].name); d->ino = INO(0, top_ents[i].kind, 0);
                        d->type = top_ents[i].kind == K_SELF ? 10 : top_ents[i].kind == K_SYS ? 4 : 8;
            (*pos)++;
            return 1;
        }
        for (uint32_t s = i - NTOP; s < MAX_PROCS; s++) {          // one entry per process (threads are hidden, like Linux)
            struct process *p = proc_slot((int)s);
            if (!p || p->state == P_UNUSED || p->pid != p->tgid) continue;
            u2s((uint32_t)p->pid, d->name); d->ino = INO(p->pid, K_PIDDIR, 0); d->type = 4;
            *pos = 2 + NTOP + s + 1;
            return 1;
        }
        return 0;
    }
    if (kind == K_NSDIR) {
        if (i >= NNS) return 0;
        scopy(d->name, nsnames[i]); d->ino = INO(pid, K_NS, i); d->type = 10;
        (*pos)++;
        return 1;
    }
    if (kind == K_PIDDIR) {
        if (i >= NPID) return 0;
        scopy(d->name, pid_ents[i].name);
        d->ino = INO(pid, pid_ents[i].kind, 0);
        d->type = pid_ents[i].kind == K_FDDIR ? 4 : (kind_is_link(pid_ents[i].kind) ? 10 : 8);
        (*pos)++;
        return 1;
    }
    if (kind == K_FDDIR) {
        struct process *p = proc_find((int)pid);
        if (!p || !p->files) return 0;
        for (uint32_t fd = i; fd < MAX_FDS; fd++) {
            if (!p->files->fds[fd]) continue;
            u2s(fd, d->name); d->ino = INO(pid, K_FD, fd); d->type = 10;
            *pos = 2 + fd + 1;
            return 1;
        }
    }
    if (kind == K_SYS) {
        int di = (int)I_ARG(dir->ino);
        uint32_t k = 0;
        for (int j = 0; j < NSYS; j++) {
            if (systab[j].parent != di) continue;
            if (k++ != i) continue;
            scopy(d->name, systab[j].name); d->ino = INO(0, K_SYS, j); d->type = systab[j].dir ? 4 : 8;
            (*pos)++;
            return 1;
        }
        return 0;
    }
    return 0;
}

static int p_write(struct inode *in, uint32_t pos, const void *buf, uint32_t n)
{
    (void)pos; (void)buf;
    return I_KIND(in->ino) == K_IDMAP ? (int)n : -EIO;        // identity maps and "setgroups deny": accepted, ignored
}

static void p_release(struct inode *in) { if (in != &proc_root) kfree(in); }   // ASSUMPTION: iput() calls this and doesn't free

static const struct inode_ops proc_ops = { .lookup = p_lookup, .readdir = p_readdir, .write = p_write, .read = p_read,
                                           .readlink = p_readlink, .release = p_release, .follow = p_follow };
void procfs_init(void)
{
    proc_root.sb = &proc_sb; proc_root.ino = INO(0, K_ROOT, 0); proc_root.mode = S_IFDIR | 0555;
    proc_root.nlink = 2;     proc_root.ops = &proc_ops;
    int r = vfs_mount("/proc", &proc_root);
    if (r < 0) print("procfs: cannot mount on /proc (error %u): create an empty /proc directory in the disk image\n", (uint32_t)-r);
}