// syscall.c
#include "idt/idt.h"
#include "userspace/proc.h"
#include "mem/vmm.h"
#include "fs/file.h"
#include "kabi.h"
#include "mem/kheap.h"
#include "net/net.h"
#include "term/term.h"
#include "ksys.h"
#include "tty/tty.h"
#include "fs/vfs.h"
#include "fs/file.h"
#include "fs/devfs.h"
#include "mem/shobj.h"
#include "mem/pmm.h"
#include "idt/ktime.h"
#define EPERM 1
#define ESRCH 3
#define EBADF 9
#define ENOMEM 12
#define EFAULT 14
#define ENODEV 19
#define EINVAL 22
#define MAP_SHARED  0x01
#define MAP_PRIVATE 0x02
#define PROT_WRITE  0x2
#define ENOTTY 25
#define ENOSYS 38

#define LOG_UNIMPLEMENTED 1          // prints unknown syscall numbers: invaluable while porting
#define ENOENT 2
#define EMFILE 24
#define EISDIR 21
#define ENOTDIR 20
#define ESPIPE 29
#define E2BIG 7
#define ENOEXEC 8
#define EACCES 13
#define EXEC_ARG_MAX 16384
#define O_CLOEXEC 02000000
#define EROFS 30
#define ERANGE 34
#define ENAMETOOLONG 36
#define PATH_MAX 256
#define AT_FDCWD (-100)
#define O_CREAT 0100
#define O_TRUNC 01000
#define O_DIRECTORY 0200000
#define O_NONBLOCK 04000
#define O_APPEND   02000
#define O_CREAT      0000100
#define O_EXCL       0000200
#define O_TRUNC      0001000
#define O_APPEND     0002000
#define ENXIO        6
#define O_NONBLOCK   0004000
#define O_DIRECTORY  0200000
#define O_NOFOLLOW   0400000
#define ELOOP       40
#define O_CLOEXEC    02000000
#define EPIPE 32
#define CLK_REALTIME 0
#define EINTR        4
#define EIO          5          // (already there)
#define ERESTARTSYS  512 
#define TRACE_DEV_OPENS 0
struct statfs64 {                                                   // Linux i386 layout, 84 bytes
    uint32_t f_type, f_bsize, blocks_lo, blocks_hi, bfree_lo, bfree_hi, bavail_lo, bavail_hi;
    uint32_t files_lo, files_hi, ffree_lo, ffree_hi, fsid0, fsid1, f_namelen, f_frsize, f_flags, spare[4];
};

extern int sys_futex(uint32_t uaddr, uint32_t cmd, uint32_t val, int has_to, uint32_t to_ms,
              uint32_t val2, uint32_t uaddr2, uint32_t val3);

_Static_assert(sizeof(struct statfs64) == 84, "statfs64 layout");

static int clk_valid(uint32_t c)   { return c <= 7; }                 // REALTIME .. BOOTTIME
static int clk_is_wall(uint32_t c) { return c == 0 || c == 5; }       // REALTIME and REALTIME_COARSE

/* Process/thread CPU-time clocks (2, 3) are approximated by the monotonic clock: we don't account CPU time. */
static void now_ts(struct timespec *t, uint32_t clk)
{
    t->sec  = (int32_t)(ticks / TIMER_HZ + (clk_is_wall(clk) ? wall_epoch : 0));
    t->nsec = (int32_t)((ticks % TIMER_HZ) * (1000000000u / TIMER_HZ));
}

int pipe_create(struct file **rf, struct file **wf); 
int ok_r(const void *p, uint32_t n) { return vmm_user_range_ok(current->mm->pd, (uint32_t)p, n, 0); }
int ok_w(void *p, uint32_t n)       { return vmm_user_range_ok(current->mm->pd, (uint32_t)p, n, 1); }
uint32_t slen(const char *s) { uint32_t n = 0; while (s[n]) n++; return n; }
void copy(void *d, const void *s, uint32_t n) { uint8_t *a = d; const uint8_t *b = s; while (n--) *a++ = *b++; }
void zero(void *d, uint32_t n)                { uint8_t *a = d; while (n--) *a++ = 0; }

static void set_wall(uint32_t sec) { wall_epoch = sec - ticks / TIMER_HZ; }

static uint32_t ts_to_ms(uint32_t sec, uint32_t nsec)               // saturates at about 46 days
{
    if (sec > 4000000) return 4000000000u;
    return sec * 1000 + (nsec + 999999) / 1000000;
}

#define PR_SET_PDEATHSIG   1
#define PR_GET_PDEATHSIG   2
#define PR_GET_DUMPABLE    3
#define PR_SET_DUMPABLE    4
#define PR_SET_NAME        15
#define PR_GET_NAME        16
#define PR_SET_NO_NEW_PRIVS 38
#define PR_GET_NO_NEW_PRIVS 39


static int sticky_ok(struct inode *dir, const char *name)       // /tmp (mode 1777): only the file's or the directory's owner may remove
{
    if (!(dir->mode & 01000) || current->euid == 0 || current->euid == dir->uid) return 0;
    struct inode *n;
    if (!dir->ops || !dir->ops->lookup || dir->ops->lookup(dir, name, &n) < 0) return 0;     // nothing there: the operation reports that
    int ok = n->uid == current->euid;
    iput(n);
    return ok ? 0 : -EPERM;
}

static int may_own(const struct inode *in) { return current->euid == 0 || current->euid == in->uid; }



static int in_group(uint32_t g, int real)
{
    if ((real ? current->gid : current->egid) == g) return 1;
    for (int i = 0; i < current->ngroups; i++) if (current->groups[i] == g) return 1;
    return 0;
}

static int do_setattr(struct inode *in, uint32_t valid, uint32_t mode, uint32_t uid, uint32_t gid, uint32_t at, uint32_t mt)
{
    return (in->ops && in->ops->setattr) ? in->ops->setattr(in, valid, mode, uid, gid, at, mt) : -EROFS;
}
static void own_inode(struct inode *in)                         // a new file belongs to whoever created it
{
    if (current->euid || current->egid) do_setattr(in, ATTR_UID | ATTR_GID, 0, current->euid, current->egid, 0, 0);
}

static void own_named(struct inode *dir, const char *name)      // same, for mkdir/symlink, which don't hand back the inode
{
    struct inode *n;
    if ((current->euid || current->egid) && dir->ops && dir->ops->lookup && dir->ops->lookup(dir, name, &n) == 0) {
        own_inode(n);
        iput(n);
    }
}

int fs_perm(const struct inode *in, uint32_t mask, int real)
{
    uint32_t uid = real ? current->uid : current->euid, m = in->mode;
    if (uid == 0) return ((mask & 1) && !S_ISDIR(m) && !(m & 0111)) ? -EACCES : 0;     // root: anything, but exec needs some x bit
    uint32_t bits = in->uid == uid ? (m >> 6) : in_group(in->gid, real) ? (m >> 3) : m;
    return ((bits & mask) == mask) ? 0 : -EACCES;
}

static int fs_readonly(const struct inode *in)
{
    if (S_ISDIR(in->mode)) return !(in->ops && in->ops->create);
    if (S_ISREG(in->mode)) return !(in->ops && in->ops->write);
    return 0;
}


static uint32_t id_bit(uint32_t id, uint32_t bit) { return (id == 0xFFFFFFFFu || id == 0xFFFFu) ? 0 : bit; }   // -1 = leave unchanged


static int sys_prctl(uint32_t op, uint32_t arg2)
{
    switch (op) {
    case PR_SET_NAME: {
        char tmp[16];
        int i = 0;
        for (; i < 15; i++) {                                   // the kernel truncates to 15 chars
            if (!ok_r((const void *)(arg2 + i), 1)) return -EFAULT;
            tmp[i] = ((const char *)arg2)[i];
            if (!tmp[i]) break;
        }
        tmp[i] = 0;
        copy(current->name, tmp, i + 1);
        return 0;
    }
    case PR_GET_NAME:
        if (!ok_w((void *)arg2, 16)) return -EFAULT;
        copy((void *)arg2, current->name, 16);                  // name[] is 16 bytes and NUL-terminated
        return 0;
    case PR_SET_DUMPABLE:
    case PR_SET_PDEATHSIG:
    case PR_SET_NO_NEW_PRIVS:
        return 0;                                               // accepted and ignored
    case PR_GET_DUMPABLE:
        return 1;
    case PR_GET_NO_NEW_PRIVS:
        return 0;
    case PR_GET_PDEATHSIG:
        if (!ok_w((void *)arg2, 4)) return -EFAULT;
        *(uint32_t *)arg2 = 0;
        return 0;
    case 8: case 22: case 24: case 36: return 0;
    }
    return -EINVAL;                                             // callers treat prctl failures as non-fatal
}

static uint32_t abs_to_rel_ms(uint32_t sec, uint32_t nsec, uint32_t clk)   // 0 if the deadline has passed
{
    struct timespec now;
    now_ts(&now, clk);
    uint32_t ns = (uint32_t)now.nsec, s = (uint32_t)now.sec;
    if (sec < s || (sec == s && nsec <= ns)) return 0;
    uint32_t dsec = sec - s;
    int32_t dn = (int32_t)nsec - (int32_t)ns;
    if (dn < 0) { dsec--; dn += 1000000000; }
    return ts_to_ms(dsec, (uint32_t)dn);
}

static int sleep_ms(uint32_t ms)
{
    if (ms == 0) { schedule(); return 0; }
    const uint32_t per = 1000 / TIMER_HZ;
    proc_sleep_ticks((ms + per - 1) / per + 1);       
    if (signal_pending(current) && (int32_t)(current->wake_tick - ticks) > 0) {      // woken early by a signal
        current->sleep_left_ms = (uint32_t)(current->wake_tick - ticks) * per;
        return -EINTR;
    }
    current->sleep_left_ms = 0;
    return 0;               // +1: we may start mid-tick, and POSIX says "at least"
}

struct file *get_file(uint32_t fd) { return fd < MAX_FDS ? current->files->fds[fd] : 0; }

int fd_alloc(struct file *f, uint32_t minfd, int cloexec)
{
    for (uint32_t i = minfd; i < MAX_FDS; i++)
        if (!current->files->fds[i]) {
            current->files->fds[i] = f;
            if (cloexec) CLOEXEC_SET(current, i); else CLOEXEC_CLR(current, i);
            return (int)i;
        }
    return -EMFILE;
}

// Copy a NUL-terminated string from user space, validating page by page
static int strncpy_from_user(char *dst, const char *src, int max)
{
    for (int i = 0; i < max; i++) {
        uint32_t a = (uint32_t)src + i;
        if ((i == 0 || (a & 0xFFF) == 0) && !ok_r((const void *)a, 1)) return -EFAULT;
        dst[i] = src[i];
        if (!dst[i]) return i;
    }
    return -ENAMETOOLONG;
}

int resolve_k_m(int dirfd, const char *raw, int follow, struct inode **out, char *phys, int *mnt)
{
    struct inode *root = vfs_root(), *start;
    const char *spath = "";
    int r;
    if (raw[0] == '/') {
        start = inode_get(root);
    } else if (dirfd == AT_FDCWD) {
        r = vfs_walk(root, "", current->cwd, 1, &start, 0, 0);
        if (r < 0) { iput(root); return r; }
        spath = current->cwd;
    } else {
        struct file *f = get_file((uint32_t)dirfd);
        if (!f) { iput(root); return -EBADF; }
        if (!f->inode || !S_ISDIR(f->inode->mode)) { iput(root); return -ENOTDIR; }
        start = inode_get(f->inode);
        spath = f->path ? f->path : "";                           // (was: spath stayed "")
    }
    r = vfs_walk_ex(start, spath, raw, follow, out, phys, phys ? PATH_MAX : 0, mnt); 
    iput(start);
    iput(root);
    return r;
}

int resolve_k(int dirfd, const char *raw, int follow, struct inode **out, char *phys)
{ return resolve_k_m(dirfd, raw, follow, out, phys, 0); }

static int resolve_m(int dirfd, const char *upath, int follow, struct inode **out, char *phys, int *mnt)
{
    char raw[PATH_MAX];
    int r = strncpy_from_user(raw, upath, PATH_MAX);
    if (r < 0)  return r;
    if (r == 0) return -ENOENT;
    return resolve_k_m(dirfd, raw, follow, out, phys, mnt);
}

#define TRACE_PROG 0                                       // trace every syscall of programs whose name starts with 'X' (Xorg, xinit's "X")

static const char *sys_name(uint32_t n)
{
    switch (n) {
    case 2: return "fork";       case 3: return "read";       case 4: return "write";     case 5: return "open";
    case 6: return "close";      case 11: return "execve";    case 33: return "access";   case 54: return "ioctl";
    case 85: return "readlink";  case 91: return "munmap";    case 102: return "socketcall";
    case 125: return "mprotect"; case 168: return "poll";     case 192: return "mmap2";   case 195: return "stat64";
    case 196: return "lstat64";  case 197: return "fstat64";  case 220: return "getdents64";
    case 221: return "fcntl64";  case 295: return "openat";   case 300: return "fstatat64";
    case 305: return "readlinkat"; case 383: return "statx";  case 133: return "fchdir";
    case 240: return "futex";   case 422: return "futex64";
    case 256: return "epoll_wait"; case 319: return "epoll_pwait";
    case 255: return "epoll_ctl";  case 142: return "select";
    case 309: return "ppoll";    
    }
    return 0;
}

static void trace_call(const struct regs *r, uint32_t nr, int ret)
{
    if (current->name[0] != 'n') return;
    char path[80];
    path[0] = 0;
    uint32_t p = 0;
    if (nr == 5 || nr == 11 || nr == 33 || nr == 85 || nr == 195 || nr == 196) p = r->ebx;
    else if (nr == 295 || nr == 300 || nr == 305 || nr == 383) p = r->ecx;
    if (p && strncpy_from_user(path, (const char *)p, sizeof path) < 0) path[0] = 0;

    const char *name = sys_name(nr);
    if (name) print("[%s %u: %s(%X, %X, %X)%s%s%s = %d]\n", current->name, current->pid, name, r->ebx, r->ecx, r->edx,
                    path[0] ? " path=\"" : "", path, path[0] ? "\"" : "", ret);
    else      print("[%s %u: syscall %u(%X, %X, %X) = %d]\n", current->name, current->pid, nr, r->ebx, r->ecx, r->edx, ret);
}


static int resolve(int dirfd, const char *upath, int follow, struct inode **out, char *phys)
{
    char raw[PATH_MAX];
    int r = strncpy_from_user(raw, upath, PATH_MAX);
    if (r < 0)  return r;
    if (r == 0) return -ENOENT;
    return resolve_k(dirfd, raw, follow, out, phys);
}

// the directory that holds the last component of `raw`, plus that component's name
int resolve_parent_k(int dirfd, const char *raw, struct inode **dir, char *name)
{
    char path[PATH_MAX], parent[PATH_MAX];
    uint32_t len = slen(raw);
    if (len == 0) return -ENOENT;
    if (len >= sizeof path) return -ENAMETOOLONG;
    copy(path, raw, len + 1);
    while (len > 1 && path[len - 1] == '/') path[--len] = 0;       // trailing slashes

    int slash = (int)len - 1;
    while (slash >= 0 && path[slash] != '/') slash--;
    const char *base;
    if (slash < 0)       { parent[0] = '.'; parent[1] = 0; base = path; }
    else if (slash == 0) { parent[0] = '/'; parent[1] = 0; base = path + 1; }
    else                 { copy(parent, path, slash); parent[slash] = 0; base = path + slash + 1; }

    uint32_t bl = slen(base);
    if (bl == 0 || (base[0] == '.' && (bl == 1 || (bl == 2 && base[1] == '.')))) return -EINVAL;
    if (bl > 255) return -ENAMETOOLONG;
    copy(name, base, bl + 1);

    struct inode *d;
    int r = resolve_k(dirfd, parent, 1, &d, 0);
    if (r < 0) return r;
    if (!S_ISDIR(d->mode)) { iput(d); return -ENOTDIR; }
    *dir = d;
    return 0;
}

static int resolve_parent(int dirfd, const char *upath, struct inode **dir, char *name)
{
    char raw[PATH_MAX];
    int r = strncpy_from_user(raw, upath, PATH_MAX);
    if (r < 0)  return r;
    if (r == 0) return -ENOENT;
    return resolve_parent_k(dirfd, raw, dir, name);
}

static void console_write(const char *s, uint32_t n)
{
    for (uint32_t i = 0; i < n; i++) printc(s[i]);     // <- your terminal's char output
}

/* ---------- I/O ---------- */

struct iovec { uint32_t base, len; };

static int sys_read(uint32_t fd, void *buf, uint32_t n)
{
    struct file *f = get_file(fd);
    if (!f) return -EBADF;
    if (!ok_w(buf, n)) return -EFAULT;
    if ((f->flags & 3) == 1) return -EBADF;                      // opened write-only
    if (f->type == F_CONSOLE) return tty_read(buf, n);
    if (f->ops) return f->ops->read ? f->ops->read(f, buf, n) : -EBADF;

    struct inode *in = f->inode;
    if (S_ISDIR(in->mode)) return -EISDIR;
    if (!in->ops || !in->ops->read) return -EINVAL;
    if (n > 0x7FFFF000u) n = 0x7FFFF000u;
    int rr = in->ops->read(in, f->pos, buf, n);
    if (rr > 0) f->pos += rr;
    return rr;
}

static int sys_write(uint32_t fd, const char *buf, uint32_t n)
{
    struct file *f = get_file(fd);
    if (!f) return -EBADF;
    if (!ok_r(buf, n)) return -EFAULT;
    if (f->type == F_CONSOLE) { tty_write(buf, n); return (int)n; }
    if ((f->flags & 3) == 0) return -EBADF;
    if (f->ops && f->ops->write) return f->ops->write(f, buf, n);   // pipes and devices
    if (f->type != F_INODE) return -EBADF;

    struct inode *in = f->inode;
    if (S_ISDIR(in->mode)) return -EISDIR;
    if (!in->ops || !in->ops->write) return -EBADF;
    if (n > 0x7FFFF000u) n = 0x7FFFF000u;
    if (f->flags & O_APPEND) { if (in->ops->refresh) in->ops->refresh(in); f->pos = in->size; }
    int r = in->ops->write(in, f->pos, buf, n);
    if (r > 0) f->pos += r;
    return r;
}

static int sys_pwrite64(uint32_t fd, const void *buf, uint32_t n, uint32_t lo, uint32_t hi)
{
    struct file *f = get_file(fd);
    if (!f) return -EBADF;
    if (f->type != F_INODE) return -ESPIPE;
    if ((f->flags & 3) == 0) return -EBADF;
    if (hi || (int32_t)lo < 0) return -EINVAL;
    if (!ok_r(buf, n)) return -EFAULT;
    if (!f->inode->ops || !f->inode->ops->write) return -EBADF;
    if (n > 0x7FFFF000u) n = 0x7FFFF000u;
    return f->inode->ops->write(f->inode, lo, buf, n);
}

static int do_truncate(struct inode *in, uint32_t len)
{
    if (!S_ISREG(in->mode)) return S_ISDIR(in->mode) ? -EISDIR : -EINVAL;
    if (!in->ops || !in->ops->truncate) return -EROFS;
    if ((int32_t)len < 0) return -EFBIG;
    return in->ops->truncate(in, len);
}

static int sys_ftruncate(uint32_t fd, uint32_t len)
{
    struct file *f = get_file(fd);
    if (!f) return -EBADF;
    if (f->type != F_INODE || (f->flags & 3) == 0) return -EINVAL;
    return do_truncate(f->inode, len);
}

static int sys_truncate(const char *path, uint32_t len)
{
    struct inode *in;
    int r = resolve(AT_FDCWD, path, 1, &in, 0);
    if (r < 0) return r;
    r = fs_perm(in, 2, 0);
    if (r == 0) r = do_truncate(in, len);
    iput(in);
    return r;
}

static int sys_readv(uint32_t fd, const struct iovec *iov, uint32_t cnt)
{
    if (cnt > 1024) return -EINVAL;
    if (!ok_r(iov, cnt * sizeof *iov)) return -EFAULT;
    int total = 0;
    for (uint32_t i = 0; i < cnt; i++) {
        int r = sys_read(fd, (void *)iov[i].base, iov[i].len);
        if (r < 0) return total ? total : r;
        total += r;
        if ((uint32_t)r < iov[i].len) break;                  // short read: stop
    }
    return total;
}

static int sys_writev(uint32_t fd, const struct iovec *iov, uint32_t cnt)
{
    if (cnt > 1024) return -EINVAL;
    if (!ok_r(iov, cnt * sizeof *iov)) return -EFAULT;
    int total = 0;
    for (uint32_t i = 0; i < cnt; i++) {
        int r = sys_write(fd, (const char *)iov[i].base, iov[i].len);
        if (r < 0) return total ? total : r;
        total += r;
    }
    return total;
}

static int do_sleep(uint32_t clk, uint32_t flags, uint32_t sec, uint32_t nsec)
{
    if ((flags & ~1u) || !clk_valid(clk) || clk == 3) return -EINVAL;        // 3 = per-thread CPU clock: can't sleep on it
    return sleep_ms((flags & 1) ? abs_to_rel_ms(sec, nsec, clk) : ts_to_ms(sec, nsec));   // flag 1 = TIMER_ABSTIME
}

#define TRACE_ENOTTY 1

static int sys_ioctl(uint32_t fd, uint32_t cmd, uint32_t arg)
{
    struct file *f = get_file(fd);
    if (!f) return -EBADF;
    switch (cmd) {                                              // file-type independent, as in Linux's vfs_ioctl
    case 0x5451: CLOEXEC_SET(current, fd); return 0;            // FIOCLEX
    case 0x5450: CLOEXEC_CLR(current, fd); return 0;            // FIONCLEX
    case 0x5421:                                                // FIONBIO
        if (!ok_r((void *)arg, 4)) return -EFAULT;
        if (*(int *)arg) f->flags |= O_NONBLOCK; else f->flags &= ~(uint32_t)O_NONBLOCK;
        return 0;
    case 0x5452: return 0;                                      // FIOASYNC: accepted, nothing to signal
    }
    if (f->type == F_CONSOLE) return tty_ioctl(cmd, arg);
    int r = (f->ops && f->ops->ioctl) ? f->ops->ioctl(f, cmd, arg) : -ENOTTY;
#if TRACE_ENOTTY
    if (r == -ENOTTY && cmd != 0x5401 && cmd != 0x5413)
        print("[%s: ioctl %X on fd %u (file type %d) -> ENOTTY]\n", current->name, cmd, fd, f->type);
#endif
    return r;
}

static int sys_getdents64(uint32_t fd, uint8_t *buf, uint32_t count)
{
    struct file *f = get_file(fd);
    if (!f) return -EBADF;
    if (f->type != F_INODE || !S_ISDIR(f->inode->mode) || !f->inode->ops->readdir) return -ENOTDIR;
    if (!ok_w(buf, count)) return -EFAULT;

    uint32_t off = 0;
    struct vfs_dirent d;
    for (;;) {
        uint32_t pos = f->pos;
        int r = f->inode->ops->readdir(f->inode, &pos, &d);
        if (r < 0) return off ? (int)off : r;
        if (r == 0) break;
        uint32_t nl = slen(d.name);
        uint32_t reclen = (19 + nl + 1 + 7) & ~7u;
        if (off + reclen > count) { if (off == 0) return -EINVAL; break; }

        uint32_t *w = (uint32_t *)(buf + off);
        w[0] = d.ino; w[1] = 0;                                      // d_ino
        w[2] = pos;   w[3] = 0;                                      // d_off: the cookie of the next entry
        *(uint16_t *)(buf + off + 16) = (uint16_t)reclen;
        buf[off + 18] = d.type;
        copy(buf + off + 19, d.name, nl + 1);
        off += reclen;
        f->pos = pos;
    }
    return (int)off;
}


/* ---------- memory ---------- */

#define MAP_FIXED 0x10
#define MAP_ANON  0x20

static uint32_t prot_flags(uint32_t prot)
{
    return ((prot & 7) ? PG_USER : 0) | ((prot & 2) ? PG_RW : 0);   // PROT_NONE = kernel-only page
}

static uint32_t sys_brk(uint32_t addr)
{
    struct process *p = current;
    if (addr < p->mm->brk_start || addr >= MMAP_BOTTOM) return p->mm->brk;
    uint32_t old_top = (p->mm->brk + 0xFFF) & ~0xFFFu;
    uint32_t new_top = (addr   + 0xFFF) & ~0xFFFu;
    if (new_top > old_top) {
        if (vmm_alloc_pages(p->mm->pd, old_top, (new_top - old_top) / PAGE_SIZE, PG_RW | PG_USER) < 0) return p->mm->brk;
    } else if (new_top < old_top) {
        vmm_free_pages(p->mm->pd, new_top, (old_top - new_top) / PAGE_SIZE);
    }
    p->mm->brk = addr;
    return addr;
}

static int copy_user_strv(struct exec_args *ea, uint32_t uv, int *count)
{
    *count = 0;
    if (uv == 0) return 0;                                         // NULL argv/envp is allowed
    if (uv >= USER_TOP) return -EFAULT;
    for (;;) {
        if (ea->argc + ea->envc >= 256) return -E2BIG;
        uint32_t *slot = (uint32_t *)(uv + 4 * (uint32_t)*count);
        if (!ok_r(slot, 4)) return -EFAULT;
        uint32_t p = *slot;
        if (!p) return 0;
        int len = strncpy_from_user(ea->buf + ea->total, (const char *)p, EXEC_ARG_MAX - ea->total);
        if (len < 0) return len == -ENAMETOOLONG ? -E2BIG : len;
        ea->total += len + 1;
        (*count)++;
    }
}

static int shebang(struct exec_args *ea, char *path, const uint8_t *image, uint32_t size)
{
    if (size < 3 || image[0] != '#' || image[1] != '!') return 0;

    char line[128];
    uint32_t n = 0;
    while (n < sizeof line - 1 && 2 + n < size && image[2 + n] != '\n' && image[2 + n] != 0) { line[n] = (char)image[2 + n]; n++; }
    line[n] = 0;

    char *interp = line;
    while (*interp == ' ' || *interp == '\t') interp++;
    if (!*interp) return -ENOEXEC;
    char *arg = interp;
    while (*arg && *arg != ' ' && *arg != '\t') arg++;
    if (*arg) { *arg++ = 0; while (*arg == ' ' || *arg == '\t') arg++; }     // at most one argument: the rest of the line
    uint32_t al = slen(arg);
    while (al && (arg[al - 1] == ' ' || arg[al - 1] == '\t' || arg[al - 1] == '\r')) arg[--al] = 0;

    uint32_t il = slen(interp), pl = slen(path);
    uint32_t skip = slen(ea->buf) + 1;                       // the old argv[0] goes away...
    uint32_t rest = ea->total - skip;                        // ...everything after it is kept
    uint32_t add = il + 1 + (al ? al + 1 : 0) + pl + 1;
    if (add + rest > EXEC_ARG_MAX) return -E2BIG;

    char *nb = kmalloc(EXEC_ARG_MAX);
    if (!nb) return -ENOMEM;
    uint32_t o = 0;
    copy(nb + o, interp, il + 1); o += il + 1;                                // new argv: interpreter,
    if (al) { copy(nb + o, arg, al + 1); o += al + 1; }                       //   its optional argument,
    copy(nb + o, path, pl + 1); o += pl + 1;                                  //   the script's own path,
    copy(nb + o, ea->buf + skip, rest);                                       //   then the original argv[1..] and the environment
    kfree(ea->buf);
    ea->buf = nb;
    ea->total = o + rest;
    ea->argc += al ? 2 : 1;                                  // argv[0] became 2 or 3 strings
    copy(path, interp, il + 1);                              // what gets executed is now the interpreter
    return 1;
}

static int sys_execve(struct regs *r, const char *upath, uint32_t uargv, uint32_t uenvp)
{
    char path[PATH_MAX];
    int rc = strncpy_from_user(path, upath, PATH_MAX);               // raw path, used for AT_EXECFN
    if (rc < 0) return rc;

    struct inode *in;
    rc = resolve(AT_FDCWD, upath, 1, &in, 0);
    if (rc < 0) return rc;
    if (!S_ISREG(in->mode)) { iput(in); return -EACCES; }
    if ((rc = fs_perm(in, 1, 0)) < 0) { iput(in); return rc; }
    uint32_t xmode = in->mode, xuid = in->uid, xgid = in->gid;

    uint8_t *image;
    int size = vfs_load(in, &image);
    iput(in);
    if (size < 0) return size == -ENOEXEC ? -ENOEXEC : size;

    struct exec_args ea;
    ea.argc = ea.envc = 0;
    ea.total = 0;
    ea.buf = kmalloc(EXEC_ARG_MAX);
    if (!ea.buf) { kfree(image); return -ENOMEM; }

    rc = copy_user_strv(&ea, uargv, &ea.argc);
    if (rc == 0) rc = copy_user_strv(&ea, uenvp, &ea.envc);      // add this line
    for (int depth = 0; rc == 0 && depth < 4; depth++) {     // a script may name another script as its interpreter
        int sb = shebang(&ea, path, image, (uint32_t)size);
        if (sb <= 0) { rc = sb; break; }
        struct inode *in2;
        kfree(image);
        image = 0;
        if ((rc = resolve_k(AT_FDCWD, path, 1, &in2, 0)) < 0) break;
        if (!S_ISREG(in2->mode)) { iput(in2); rc = -EACCES; break; }
        if ((rc = fs_perm(in2, 1, 0)) < 0) { iput(in2); break; }
        xmode = in2->mode; xuid = in2->uid; xgid = in2->gid;
        size = vfs_load(in2, &image);
        iput(in2);
        if (size < 0) { image = 0; rc = size; break; }
    }
    if (rc == 0) {
        ea.ruid = current->uid; ea.rgid = current->gid;
        ea.euid = (xmode & 04000) ? xuid : current->euid;                          // setuid bit
        ea.egid = ((xmode & 02000) && (xmode & 010)) ? xgid : current->egid;       // setgid bit (with group exec)
        ea.secure = ea.euid != ea.ruid || ea.egid != ea.rgid;
        rc = proc_exec(r, image, (uint32_t)size, path, &ea);
    }
    kfree(ea.buf);
    if (image) kfree(image);
    return rc;
}

struct ksysinfo {                                                // i386 struct sysinfo, 64 bytes
    int32_t uptime; uint32_t loads[3];
    uint32_t totalram, freeram, sharedram, bufferram, totalswap, freeswap;
    uint16_t procs, pad;
    uint32_t totalhigh, freehigh, mem_unit;
    uint8_t  _f[8];
};
_Static_assert(sizeof(struct ksysinfo) == 64, "sysinfo layout");

static int sys_sysinfo(struct ksysinfo *u)
{
    if (!ok_w(u, sizeof *u)) return -EFAULT;
    zero(u, sizeof *u);
    u->uptime   = (int32_t)(ticks / TIMER_HZ);
    u->totalram = pmm_free_frames();
    u->freeram  = pmm_free_frames();
    u->procs    = (uint16_t)50;
    u->mem_unit = PAGE_SIZE;                                     // counts are in pages
    return 0;
}

#include "fs/mount.h"
#define TRACE_MOUNT 1

static uint32_t parse_mode(const char *d, uint32_t def)
{
    for (const char *p = d; *p; p++)
        if ((p == d || p[-1] == ',') && p[0] == 'm' && p[1] == 'o' && p[2] == 'd' && p[3] == 'e' && p[4] == '=') {
            uint32_t v = 0;
            for (const char *q = p + 5; *q >= '0' && *q <= '7'; q++) v = v * 8 + (uint32_t)(*q - '0');
            return v;
        }
    return def;
}
static int streq_(const char *a, const char *b) { while (*a && *a == *b) { a++; b++; } return *a == *b; }

static int may_mount(void)
{
    if (current->euid == 0) return 0;
    if (current->ns_admin && current->ns) return 0;      // "root" of its own user namespace, inside its own mount namespace
    return -EPERM;
}

static void abs_path(char *out, uint32_t n, const char *phys)
{
    uint32_t l = slen(phys);
    if (l + 2 > n) l = n - 2;
    out[0] = '/'; copy(out + 1, phys, l); out[1 + l] = 0;
}

int sys_mount(const char *usrc, const char *utgt, const char *utype, uint32_t flags, const void *udata)
{
    int r;
    if ((r = may_mount()) < 0) return r;
    if ((flags & 0xFFFF0000u) == 0xC0ED0000u) flags &= 0xFFFFu;
    char src[64], type[16], data[96], tphys[PATH_MAX];
    src[0] = type[0] = data[0] = 0;
    if (usrc)  { strncpy_from_user(src,  usrc,  sizeof src);  src[sizeof src - 1] = 0; }
    if (utype) { strncpy_from_user(type, utype, sizeof type); type[sizeof type - 1] = 0; }
    if (udata && !(flags & (MS_BIND | MS_REMOUNT))) { strncpy_from_user(data, (const char *)udata, sizeof data); data[sizeof data - 1] = 0; }

    uint32_t prop = flags & ((1u << 17) | (1u << 18) | (1u << 19) | (1u << 20));      // shared/private/slave/unbindable
    if (prop && !(flags & ~(prop | MS_REC | MS_SILENT))) return 0;                    // no propagation between namespaces here

    struct mntns *ns = cur_ns();
    struct inode *ti;
    int tm;
    if ((r = resolve_m(AT_FDCWD, utgt, 1, &ti, tphys, &tm)) < 0) return r;
#if TRACE_MOUNT
    print("[%s: mount(\"%s\" -> \"/%s\", type \"%s\", flags %X, data \"%s\")]\n", current->name, src, tphys, type, flags, data);
#endif
    if (flags & MS_REMOUNT) {
        r = inode_same(ti, ns->m[tm].root) ? mount_remount(ns, tm, flags & MS_MASK) : -EINVAL;
        iput(ti);
        return r;
    }
    if (flags & MS_MOVE) { iput(ti); return -EOPNOTSUPP; }

    if (flags & MS_BIND) {
        struct inode *si;
        char sphys[PATH_MAX];
        int sm;
        if (!usrc) { iput(ti); return -EINVAL; }
        if ((r = resolve_m(AT_FDCWD, usrc, 1, &si, sphys, &sm)) < 0) { iput(ti); return r; }
        r = (S_ISDIR(si->mode) != S_ISDIR(ti->mode)) ? -ENOTDIR : mount_bind(ns, tm, ti, tphys, sm, si, sphys, flags);
        iput(si); iput(ti);
        return r;
    }

    struct inode *root = 0;
    int fresh = 0;
    if      (streq_(type, "tmpfs"))   { root = tmpfs_new_root(parse_mode(data, 01777)); fresh = 1; }
    else if (streq_(type, "proc"))    root = procfs_root();
    else if (streq_(type, "sysfs"))   root = sysfs_root();
   // else if (streq_(type, "devpts"))  root = devpts_root();
    else if (streq_(type, "devfs") || streq_(type, "devtmpfs")) root = devfs_root_inode();
    if (!root) { iput(ti); return type[0] ? -ENODEV : -EINVAL; }
    if (!S_ISDIR(ti->mode)) { iput(ti); return -ENOTDIR; }

    char rel[96];
    if ((r = mount_rel(ns, tm, tphys, rel, sizeof rel)) == 0)
        r = mount_attach(ns, tm, ti, rel, root, src[0] ? src : type, type, flags, 0, "/");
    iput(ti);
    if (r < 0 && fresh) { inode_get(root); iput(root); }                // free a tmpfs that never got mounted
    return r < 0 ? r : 0;
}

int sys_umount2(const char *utgt, uint32_t flags)
{
    int r;
    if ((r = may_mount()) < 0) return r;
    struct mntns *ns = cur_ns();
    struct inode *ti;
    int tm;
    if ((r = resolve_m(AT_FDCWD, utgt, !(flags & 8), &ti, 0, &tm)) < 0) return r;
    int top;
    while ((top = mount_over(ns, tm, ti)) >= 0) { iput(ti); ti = inode_get(ns->m[top].root); tm = top; }   // "." with an old root stacked on it
#if TRACE_MOUNT
    print("[%s: umount2(flags %X) mount slot %d]\n", current->name, flags, tm);
#endif
    r = (tm != ns->root && inode_same(ti, ns->m[tm].root)) ? mount_unmount(ns, tm, (flags & 2) != 0) : -EINVAL;
    iput(ti);
    return r;
}

static int dir_prefix_(const char *p, const char *s)
{
    uint32_t l = slen(p);
    for (uint32_t i = 0; i < l; i++) if (s[i] != p[i]) return 0;
    return l == 0 || s[l] == 0 || s[l] == '/';
}

int sys_pivot_root(const char *unew, const char *uold)
{
    int r;
    if ((r = may_mount()) < 0) return r;
    struct mntns *ns = cur_ns();
    struct inode *ni, *pi;
    char nph[PATH_MAX], pph[PATH_MAX];
    int nm, pm;
    if ((r = resolve_m(AT_FDCWD, unew, 1, &ni, nph, &nm)) < 0) return r;
    if ((r = resolve_m(AT_FDCWD, uold, 1, &pi, pph, &pm)) < 0) { iput(ni); return r; }
#if TRACE_MOUNT
    print("[%s: pivot_root(new \"/%s\", old \"/%s\")]\n", current->name, nph, pph);
#endif
    if (!S_ISDIR(ni->mode) || !S_ISDIR(pi->mode))                    r = -ENOTDIR;
    else if (nm == ns->root || !inode_same(ni, ns->m[nm].root))      r = -EINVAL;      // new_root must be a mount point, not the current root
    else if (!dir_prefix_(nph, pph))                                 r = -EINVAL;      // put_old must be at or below new_root
    else if ((r = mount_pivot(ns, nm, pm, pi, pph)) == 0) {
        char out[128];                                               // rewrite the caller's cwd (bwrap pivots before forking anything)
        const char *c = current->cwd;
        uint32_t nl = slen(nph), o = 0;
        const char *s;
        if (dir_prefix_(nph, c)) { s = c + nl; while (*s == '/') s++; }                          // inside the new root: strip its path
        else {                                                                                   // outside: it now lives under put_old
            const char *pn = pph + nl; while (*pn == '/') pn++;
            while (*pn && o < sizeof out - 1) out[o++] = *pn++;
            if (o && *c && o < sizeof out - 1) out[o++] = '/';
            s = c;
        }
        while (*s && o < sizeof out - 1) out[o++] = *s++;
        out[o] = 0;
        copy(current->cwd, out, o + 1);
    }
    iput(ni); iput(pi);
    return r;
}

int sys_unshare(uint32_t flags)
{
    if (flags & ~(uint32_t)(NS_FLAGS | 0x200 | 0x400 | 0x20000 | 0x40000)) return -EINVAL;       // FS, FILES: accepted
    if ((flags & NS_FLAGS) && !(current->euid == 0 || (flags & CLONE_NEWUSER) || current->ns_admin)) return -EPERM;
    return proc_ns_setup(current, flags);
}

static struct shobj *inode_shobj(struct inode *in) { struct shobj *o = memfd_shobj(in); return o ? o : tmpfs_shobj(in); }


static int sys_sched_getaffinity(int pid, uint32_t len, uint32_t *mask)
{
    (void)pid;
    if (len < 4) return -EINVAL;
    if (!ok_w(mask, 4)) return -EFAULT;
    mask[0] = 1;                                                 // one CPU
    return 4;                                                    // bytes written; musl zero-fills the rest
}

static int sys_mmap2(uint32_t addr, uint32_t len, uint32_t prot, uint32_t flags, int fd, uint32_t pgoff)
{
    struct file *f = 0;
    struct shobj *obj = 0;
    int dev_map = 0, own = 0;
    if (!(flags & MAP_ANON)) {
        f = get_file((uint32_t)fd);
        if (!f) return -EBADF;
        if (f->type == F_DEV && f->ops && f->ops->mmap) dev_map = 1;
        else if (f->type != F_INODE || !S_ISREG(f->inode->mode)) return -ENODEV;
        if ((f->flags & 3) == 1) return -EACCES;
        if (pgoff >= 0x80000) return -EINVAL;
        if (!dev_map && (flags & MAP_SHARED)) {
            obj = inode_shobj(f->inode);                                       // only memfds can be shared
            if (!obj && (prot & PROT_WRITE)) return -ENODEV;                   // writable shared mapping of a disk file: not supported
            if (obj && (prot & PROT_WRITE) && (f->flags & 3) != 2) return -EACCES;
        }
    }
    if (len == 0) return -EINVAL;
    if (len > MMAP_TOP - MMAP_BOTTOM) return -ENOMEM;
    len = (len + 0xFFF) & ~0xFFFu;
    uint32_t npages = len / PAGE_SIZE;

    uint32_t va;
    if (flags & MAP_FIXED) {
        if ((addr & 0xFFF) || addr < PAGE_SIZE || addr >= USER_TOP || len > USER_TOP - addr) return -EINVAL;
        va = addr;
        if (vma_remove_range(current->mm, va, va + len) < 0) return -ENOMEM;
        vmm_free_pages(current->mm->pd, va, npages);
    } else {
        if (current->mm->mmap_base - MMAP_BOTTOM < len) return -ENOMEM;
        va = current->mm->mmap_base - len;
        current->mm->mmap_base = va;
    }

    if (dev_map) {
        int mr = f->ops->mmap(f, va, len, pgoff * PAGE_SIZE, prot);
        if (mr >= 0 && f->inode && f->inode->rdev == 0x1D00) tty_set_gfx_owner(current->tgid);
        return mr < 0 ? mr : (int)va;
    }

    if ((flags & MAP_SHARED) && (flags & MAP_ANON)) {                          // anonymous shared memory: a fresh object
        obj = shobj_new(npages);
        if (!obj) return -ENOMEM;
        own = 1;
    } else if (obj && shobj_grow(obj, pgoff + npages) < 0) {                   // a memfd mapped past its end: just widen the table
        return -ENOMEM;
    }

    int r = vma_add(current->mm, va, va + len, prot_flags(prot), obj ? 0 : (f ? f->inode : 0), pgoff * PAGE_SIZE, obj);
    if (r >= 0 && f && f->path && !obj) vma_set_path(current->mm->vmas, f->path);
    if (own) shobj_put(obj);                                                   // the vma holds its own reference now
    return r < 0 ? -ENOMEM : (int)va;
}

static int sys_munmap(uint32_t addr, uint32_t len)
{
    if ((addr & 0xFFF) || len == 0 || addr < PAGE_SIZE || addr >= USER_TOP || len > USER_TOP - addr) return -EINVAL;
    len = (len + 0xFFF) & ~0xFFFu;
    if (vma_remove_range(current->mm, addr, addr + len) < 0) return -ENOMEM;
    vmm_free_pages(current->mm->pd, addr, len / PAGE_SIZE);
    if (addr == current->mm->mmap_base) current->mm->mmap_base = addr + len;
    return 0;
}

static int check_access(const struct inode *in, uint32_t mode, int real)
{
    if ((mode & 2) && fs_readonly(in)) return -EROFS;
    return mode ? fs_perm(in, mode, real) : 0;
}

static int sys_faccessat(int dirfd, const char *path, uint32_t mode, uint32_t flags)
{
    if ((mode & ~7u) || (flags & ~0x300u)) return -EINVAL;
    struct inode *in;
    int r = resolve(dirfd, path, !(flags & 0x100), &in, 0);
    if (r < 0) return r;
    r = check_access(in, mode, !(flags & 0x200));
    iput(in);
    return r;
}

static int sys_mremap(uint32_t old, uint32_t osz, uint32_t nsz, uint32_t flags)
{
    if ((old & 0xFFF) || osz == 0 || nsz == 0 || (flags & ~1u)) return -EINVAL;
    if (old < PAGE_SIZE || old >= USER_TOP || osz > USER_TOP - old || nsz > MMAP_TOP - MMAP_BOTTOM) return -EINVAL;

    struct mm *m = current->mm;
    uint32_t op = (osz + 0xFFF) >> 12, np = (nsz + 0xFFF) >> 12;
    if (np == op) return (int)old;
    if (np < op) {
        uint32_t cut = old + np * PAGE_SIZE;
        if (vma_remove_range(m, cut, old + op * PAGE_SIZE) < 0) return -ENOMEM;
        vmm_free_pages(m->pd, cut, op - np);
        return (int)old;
    }

    struct vma *v = vma_find(m, old);
    if (!v || v->file) return -EINVAL;                                           // only anonymous regions grow
    uint32_t fl = v->flags, end = old + op * PAGE_SIZE, extra = np - op;
    int room = end + extra * PAGE_SIZE <= MMAP_TOP;
    for (uint32_t a = end; room && a < end + extra * PAGE_SIZE; a += PAGE_SIZE)
        if (vma_find(m, a) || vmm_virt_to_phys(m->pd, a)) room = 0;
    if (room) return vma_add(m, end, end + extra * PAGE_SIZE, fl, 0, 0, 0) < 0 ? -ENOMEM : (int)old;
    if (!(flags & 1)) return -ENOMEM;                                            // no MREMAP_MAYMOVE

    int na = sys_mmap2(0, np * PAGE_SIZE, 3, 0x22, -1, 0);                       // move: copy only the pages that exist
    if (na < 0 && na > -4096) return na;
    for (uint32_t i = 0; i < op; i++)
        if (vmm_virt_to_phys(m->pd, old + i * PAGE_SIZE)) {
            if (!ok_w((void *)((uint32_t)na + i * PAGE_SIZE), 1)) { sys_munmap((uint32_t)na, np * PAGE_SIZE); return -ENOMEM; }
            copy((void *)((uint32_t)na + i * PAGE_SIZE), (void *)(old + i * PAGE_SIZE), PAGE_SIZE);
        }
    sys_munmap(old, op * PAGE_SIZE);
    return na;
}

static int sys_mprotect(uint32_t addr, uint32_t len, uint32_t prot)
{
    if ((addr & 0xFFF) || addr >= USER_TOP || len > USER_TOP - addr) return -EINVAL;
    len = (len + 0xFFF) & ~0xFFFu;
    uint32_t fl = prot_flags(prot);
    struct mm *m = current->mm;
    for (uint32_t a = addr; a < addr + len; a += PAGE_SIZE)                         // check first, change nothing on failure
        if (!vmm_virt_to_phys(m->pd, a) && !vma_find(m, a)) return -ENOMEM;
    if (vma_protect(m, addr, addr + len, fl) < 0) return -ENOMEM;                  // pages not yet touched pick this up at fault time
    for (uint32_t a = addr; a < addr + len; a += PAGE_SIZE)
        if (vmm_virt_to_phys(m->pd, a)) vmm_protect(m->pd, a, fl);                  // pages already present
    return 0;
}

struct itimerval { int32_t int_sec, int_usec, val_sec, val_usec; };

static uint32_t tv_to_ticks(int32_t sec, int32_t usec)
{
    if (sec <= 0 && usec <= 0) return 0;
    uint32_t t = (uint32_t)sec * TIMER_HZ + ((uint32_t)usec * TIMER_HZ + 999999) / 1000000;
    return t ? t : 1;
}

static void itimer_get(struct itimerval *o)
{
    uint32_t left = (current->alarm_tick && (int32_t)(current->alarm_tick - ticks) > 0) ? current->alarm_tick - ticks : 0;
    o->val_sec = left / TIMER_HZ;                    o->val_usec = (left % TIMER_HZ) * (1000000 / TIMER_HZ);
    o->int_sec = current->itimer_interval / TIMER_HZ; o->int_usec = (current->itimer_interval % TIMER_HZ) * (1000000 / TIMER_HZ);
}

static int sys_getitimer(int which, struct itimerval *o)
{
    if (which != 0) return -EINVAL;                  // ITIMER_REAL only
    if (!ok_w(o, sizeof *o)) return -EFAULT;
    itimer_get(o);
    return 0;
}

static int sys_setitimer(int which, const struct itimerval *nv, struct itimerval *ov)
{
    if (which != 0) return -EINVAL;
    if (ov) { if (!ok_w(ov, sizeof *ov)) return -EFAULT; itimer_get(ov); }
    if (nv) {
        if (!ok_r(nv, sizeof *nv)) return -EFAULT;
        uint32_t val = tv_to_ticks(nv->val_sec, nv->val_usec);
        current->itimer_interval = tv_to_ticks(nv->int_sec, nv->int_usec);
        current->alarm_tick = val ? ticks + val : 0;
    }
    return 0;
}

static int sys_alarm(uint32_t sec)
{
    uint32_t left = 0;
    if (current->alarm_tick && (int32_t)(current->alarm_tick - ticks) > 0)
        left = (current->alarm_tick - ticks + TIMER_HZ - 1) / TIMER_HZ;
    current->itimer_interval = 0;
    current->alarm_tick = sec ? ticks + sec * TIMER_HZ : 0;
    return (int)left;
}

static int do_open_k(int dirfd, const char *raw, uint32_t flags, uint32_t mode)
{
    struct inode *in = 0;
    int r;

    char phys[PATH_MAX];
    int have_phys = 1;
    phys[0] = 0;

    int created = 0;
    r = resolve_k_m(dirfd, raw, !(flags & O_NOFOLLOW), &in, phys, 0);
    if (r == 0) {
        if ((flags & O_CREAT) && (flags & O_EXCL)) { iput(in); return -EEXIST; }
    } else if (r == -ENOENT && (flags & O_CREAT)) {
        struct inode *dir;
        char name[256];
        if ((r = resolve_parent_k(dirfd, raw, &dir, name)) < 0) return r;
        if (!dir->ops || !dir->ops->create) { iput(dir); return -EROFS; }
        if ((r = fs_perm(dir, 3, 0)) < 0) { iput(dir); return r; }                       // write + search on the parent
        r = dir->ops->create(dir, name, S_IFREG | (mode & ~current->umask & 0777), &in);
        iput(dir);
        if (r < 0) return r;
        own_inode(in);
        created = 1;
        { struct inode *again; phys[0] = 0; if (resolve_k_m(dirfd, raw, 1, &again, phys, 0) == 0) iput(again); else have_phys = 0; }
        flags &= ~(uint32_t)O_TRUNC;
    } else {
        return r;
    }

    uint32_t type = in->mode & S_IFMT;
    int writing = (flags & 3) != 0;
    if (type == S_IFLNK)                          { iput(in); return -ELOOP; }
    if (type == S_IFDIR && writing)               { iput(in); return -EISDIR; }
    if ((flags & O_DIRECTORY) && type != S_IFDIR) { iput(in); return -ENOTDIR; }
    if (type == S_IFCHR && !in->fops)             { iput(in); return -ENXIO; }
    if (type == S_IFREG && (writing || (flags & O_TRUNC)) && !(in->ops && in->ops->write)) { iput(in); return -EROFS; }
    if ((flags & O_TRUNC) && writing && type == S_IFREG) {
        int tr = in->ops->truncate ? in->ops->truncate(in, 0) : -EROFS;
        if (tr < 0) { iput(in); return tr; }
    }

    if (!created) {
        uint32_t acc = (flags & 3) == 0 ? 4 : (flags & 3) == 1 ? 2 : 6;
        if (flags & O_TRUNC) acc |= 2;
        int pr = fs_perm(in, acc, 0);
        if (pr < 0) { iput(in); return pr; }
    }

    struct file *f = file_alloc(type == S_IFCHR ? F_DEV : F_INODE);
    if (!f) { iput(in); return -ENOMEM; }
    f->inode = in;
    f->path = 0;
    if (have_phys) {
        uint32_t pl = slen(phys);
        f->path = kmalloc(pl + 1);
        if (f->path) copy(f->path, phys, pl + 1);
    }
    f->ops   = in->fops;
    f->flags = flags & (3 | O_NONBLOCK | O_APPEND);
    if (f->ops && f->ops->open) {
        int orr = f->ops->open(f, in);
        if (orr < 0) { file_put(f); return orr; }
    }
    int fd = fd_alloc(f, 0, flags & O_CLOEXEC);
    if (fd < 0) file_put(f);
    return fd;
}

static int do_open(int dirfd, const char *upath, uint32_t flags, uint32_t mode)
{
    char raw[PATH_MAX];
    int r = strncpy_from_user(raw, upath, PATH_MAX);
    if (r < 0)  return r;
    if (r == 0) return -ENOENT;
    return do_open_k(dirfd, raw, flags, mode);
}

static int sys_openat2(int dirfd, const char *path, const uint32_t *how, uint32_t size)
{
    if (size < 24) return -EINVAL;                                // struct open_how { u64 flags, mode, resolve }
    if (!ok_r(how, 24)) return -EFAULT;
    if (how[1] || how[3] || how[5]) return -EINVAL;               // high words must be zero
    if (how[4] & ~0x3Fu) return -EINVAL;                          // unknown RESOLVE_* bits

    char raw[PATH_MAX];
    int r = strncpy_from_user(raw, path, PATH_MAX);
    if (r < 0)  return r;
    if (r == 0) return -ENOENT;

    const char *p = raw;
    if (how[4] & 0x10) {                                          // RESOLVE_IN_ROOT: dirfd is the root of this lookup
        while (*p == '/') p++;                                    // "/usr" means "usr, under dirfd"
        if (!*p) p = ".";
    }
    return do_open_k(dirfd, p, how[0], how[2]);                   // NO_SYMLINKS, BENEATH, NO_XDEV and the rest: accepted, not enforced
}
static int traced_open(int dirfd, const char *upath, uint32_t flags, uint32_t mode)
{
    int r = do_open(dirfd, upath, flags, mode);
#if TRACE_DEV_OPENS
    char p[64];
    if (strncpy_from_user(p, upath, sizeof p) > 5 && p[0] == '/' && p[1] == 'd' && p[2] == 'e' && p[3] == 'v' && p[4] == '/')
        print("[pid %u open(%s, flags %X) = %d]\n", current->pid, p, flags, r);
#endif
    return r;
}


static int sys_fchdir(uint32_t fd)
{
    struct file *f = get_file(fd);
    if (!f) return -EBADF;
    if (f->type != F_INODE || !f->inode || !S_ISDIR(f->inode->mode)) return -ENOTDIR;
    if (!f->path) return -ENOENT;                                 // the path was too long to record
    uint32_t l = slen(f->path);
    if (l >= sizeof current->cwd) return -ENAMETOOLONG;
    copy(current->cwd, f->path, l + 1);
    return 0;
}


static int sys_getcwd(char *buf, uint32_t size)
{
    uint32_t l = slen(current->cwd);
    if (size < l + 2) return -ERANGE;
    if (!ok_w(buf, l + 2)) return -EFAULT;
    buf[0] = '/';
    copy(buf + 1, current->cwd, l + 1);
    return (int)(l + 2);
}

static int sys_times(int32_t *t)
{
    if (t) { if (!ok_w(t, 16)) return -EFAULT; t[0] = t[1] = t[2] = t[3] = 0; }
    return (int)ticks;
}
static int sys_ugetrlimit(uint32_t res, uint32_t *rl)
{
    if (!ok_w(rl, 8)) return -EFAULT;
    rl[0] = res == 3 ? 0x800000u : 0xFFFFFFFFu;               // RLIMIT_STACK soft limit: 8 MiB
    rl[1] = 0xFFFFFFFFu;
    return 0;
}

static int sys_chdir(const char *upath)
{
    struct inode *in;
    char phys[PATH_MAX];
    int r = resolve(AT_FDCWD, upath, 1, &in, phys);                  // phys = the physical path (links resolved)
    if (r < 0) return r;
    int isdir = S_ISDIR(in->mode);
    int pr = isdir ? fs_perm(in, 1, 0) : 0;
    iput(in);
    if (!isdir) return -ENOTDIR;
    if (pr < 0) return pr;
    uint32_t l = slen(phys);
    if (l >= sizeof current->cwd) return -ENAMETOOLONG;
    copy(current->cwd, phys, l + 1);
    return 0;
}

static int sys_close(uint32_t fd)
{
    struct file *f = get_file(fd);
    if (!f) return -EBADF;
    current->files->fds[fd] = 0;
    CLOEXEC_CLR(current, fd);
    file_put(f);
    return 0;
}

static int do_lseek(struct file *f, int32_t off, uint32_t whence)
{
    if (f->type != F_INODE) return -ESPIPE;
    int64_t base = whence == 0 ? 0 : whence == 1 ? (int64_t)f->pos : whence == 2 ? (int64_t)f->inode->size : -1;
    if (base < 0) return -EINVAL;
    int64_t np = base + off;
    if (np < 0 || np > 0x7FFFFFFF) return -EINVAL;
    f->pos = (uint32_t)np;
    return (int)np;
}

static int sys_lseek(uint32_t fd, int32_t off, uint32_t whence)
{
    struct file *f = get_file(fd);
    return f ? do_lseek(f, off, whence) : -EBADF;
}

static int sys_llseek(uint32_t fd, uint32_t hi, uint32_t lo, uint32_t *res, uint32_t whence)
{
    struct file *f = get_file(fd);
    if (!f) return -EBADF;
    int32_t off = (int32_t)lo;
    if (!((hi == 0 && off >= 0) || (hi == 0xFFFFFFFFu && off < 0))) return -EINVAL;   // files are < 2 GiB
    if (!ok_w(res, 8)) return -EFAULT;
    int r = do_lseek(f, off, whence);
    if (r < 0) return r;
    res[0] = (uint32_t)r; res[1] = 0;
    return 0;
}

/* Linux i386 struct stat64 (96 bytes) */
struct stat64 {
    uint32_t st_dev_lo, st_dev_hi;          // 0
    uint32_t pad0;                          // 8
    uint32_t st_ino32;                      // 12
    uint32_t st_mode, st_nlink;             // 16, 20
    uint32_t st_uid, st_gid;                // 24, 28
    uint32_t st_rdev_lo, st_rdev_hi;        // 32
    uint32_t pad3;                          // 40
    uint32_t st_size_lo, st_size_hi;        // 44
    uint32_t st_blksize;                    // 52
    uint32_t st_blocks_lo, st_blocks_hi;    // 56
    uint32_t atime, atime_ns, mtime, mtime_ns, ctime, ctime_ns;   // 64..84
    uint32_t st_ino_lo, st_ino_hi;          // 88
};
_Static_assert(sizeof(struct stat64) == 96, "stat64 layout");

static int sys_gettimeofday(struct timeval *tv, uint32_t *tz)
{
    if (tv) {
        if (!ok_w(tv, sizeof *tv)) return -EFAULT;
        struct timespec t;
        now_ts(&t, CLK_REALTIME);
        tv->sec = t.sec;
        tv->usec = t.nsec / 1000;
    }
    if (tz) {                                                        // struct timezone: always UTC
        if (!ok_w(tz, 8)) return -EFAULT;
        tz[0] = tz[1] = 0;
    }
    return 0;
}

static void fill_statfs(struct statfs64 *u, const struct superblock *sb)
{
    struct statfs_info si;
    zero(&si, sizeof si);
    si.bsize = 4096; si.namelen = 255;
    if (sb && sb->statfs) sb->statfs(&si);
    zero(u, sizeof *u);
    u->f_type = si.type;  u->f_bsize = si.bsize;  u->f_frsize = si.bsize;  u->f_namelen = si.namelen;
    u->blocks_lo = si.blocks; u->bfree_lo = si.bfree; u->bavail_lo = si.bavail;
    u->files_lo = si.files;   u->ffree_lo = si.ffree;
    u->fsid0 = sb ? sb->dev : 0;
}

static int sys_statfs64(const char *path, uint32_t sz, struct statfs64 *u)
{
    if (sz < sizeof *u) return -EINVAL;
    if (!ok_w(u, sizeof *u)) return -EFAULT;
    struct inode *in;
    int r = resolve(AT_FDCWD, path, 1, &in, 0);
    if (r < 0) return r;
    fill_statfs(u, in->sb);
    iput(in);
    return 0;
}

static int sys_fstatfs64(uint32_t fd, uint32_t sz, struct statfs64 *u)
{
    struct file *f = get_file(fd);
    if (!f) return -EBADF;
    if (sz < sizeof *u) return -EINVAL;
    if (!ok_w(u, sizeof *u)) return -EFAULT;
    fill_statfs(u, f->inode ? f->inode->sb : 0);
    return 0;
}

static int sys_settimeofday(const struct timeval *tv)
{
    if (!tv) return 0;
    if (!ok_r(tv, sizeof *tv)) return -EFAULT;
    if (tv->sec < 0 || tv->usec < 0 || tv->usec >= 1000000) return -EINVAL;
    set_wall((uint32_t)tv->sec);
    return 0;
}

static int sys_time(int32_t *t)
{
    int32_t s = (int32_t)(wall_epoch + ticks / TIMER_HZ);
    if (t) {
        if (!ok_w(t, 4)) return -EFAULT;
        *t = s;
    }
    return s;
}

/* ---- time64 versions (what current musl tries first) ---- */

static int sys_clock_gettime64(uint32_t clk, struct ts64 *u)
{
    if (!clk_valid(clk)) return -EINVAL;
    if (!ok_w(u, sizeof *u)) return -EFAULT;
    struct timespec t;
    now_ts(&t, clk);
    u->sec_lo = (uint32_t)t.sec;  u->sec_hi = 0;
    u->nsec   = (uint32_t)t.nsec; u->nsec_hi = 0;
    return 0;
}

static int sys_clock_getres64(uint32_t clk, struct ts64 *u)
{
    if (!clk_valid(clk)) return -EINVAL;
    if (u) {
        if (!ok_w(u, sizeof *u)) return -EFAULT;
        u->sec_lo = u->sec_hi = u->nsec_hi = 0;
        u->nsec = 1000000000u / TIMER_HZ;
    }
    return 0;
}

static int sys_clock_settime64(uint32_t clk, const struct ts64 *u)
{
    if (clk != CLK_REALTIME) return -EINVAL;
    if (!ok_r(u, sizeof *u)) return -EFAULT;
    if (u->sec_hi || u->nsec_hi || u->nsec >= 1000000000u) return -EINVAL;   // beyond 2106 isn't supported
    set_wall(u->sec_lo);
    return 0;
}

static int sys_clock_nanosleep64(uint32_t clk, uint32_t flags, const struct ts64 *req, struct ts64 *rem)
{
    if (!ok_r(req, sizeof *req)) return -EFAULT;
    if (req->nsec_hi || req->nsec >= 1000000000u || (req->sec_hi & 0x80000000u)) return -EINVAL;
    if (rem && !ok_w(rem, sizeof *rem)) return -EFAULT;
    uint32_t sec = req->sec_hi ? 0xFFFFFFFFu : req->sec_lo;          // absurdly large: sleep "forever" (saturated)
    int r = do_sleep(clk, flags, sec, req->nsec);
    if (rem && !(flags & 1)) { rem->sec_lo = rem->sec_hi = rem->nsec = rem->nsec_hi = 0; }
    return r;
}

static int sys_pread64(uint32_t fd, void *buf, uint32_t n, uint32_t lo, uint32_t hi)
{
    struct file *f = get_file(fd);
    if (!f) return -EBADF;
    if (f->type != F_INODE) return -ESPIPE;
    if (S_ISDIR(f->inode->mode)) return -EISDIR;
    if (hi || (int32_t)lo < 0) return -EINVAL;
    if (!ok_w(buf, n)) return -EFAULT;
    if (n > 0x7FFFF000u) n = 0x7FFFF000u;
    return f->inode->ops->read(f->inode, lo, buf, n);
}

static int sys_pipe2(int *ufds, uint32_t flags)
{
    if (flags & ~(uint32_t)(O_CLOEXEC | O_NONBLOCK)) return -EINVAL;
    if (!ok_w(ufds, 8)) return -EFAULT;

    struct file *r, *w;
    int rc = pipe_create(&r, &w);
    if (rc < 0) return rc;
    r->flags |= flags & O_NONBLOCK;
    w->flags |= flags & O_NONBLOCK;

    int cl = (flags & O_CLOEXEC) != 0;
    int fr = fd_alloc(r, 0, cl);
    if (fr < 0) { file_put(r); file_put(w); return fr; }
    int fw = fd_alloc(w, 0, cl);
     if (fw < 0) {
        current->files->fds[fr] = 0; CLOEXEC_CLR(current, fr);
        file_put(r); file_put(w);
        return fw;
    }
    ufds[0] = fr;
    ufds[1] = fw;
    return 0;
}

static int sys_mkdirat(int dirfd, const char *path, uint32_t mode)
{
    struct inode *dir; char name[256];
    int r = resolve_parent(dirfd, path, &dir, name);
    if (r < 0) return r;
    if ((r = fs_perm(dir, 3, 0)) < 0) { iput(dir); return r; }
    r = (dir->ops && dir->ops->mkdir) ? dir->ops->mkdir(dir, name, mode & ~current->umask & 0777) : -EROFS;
    if (r == 0) own_named(dir, name);
    iput(dir);
    return r;
}

static int sys_unlinkat(int dirfd, const char *path, uint32_t flags)
{
    struct inode *dir; char name[256];
    int r = resolve_parent(dirfd, path, &dir, name);
    if (r < 0) return r;
        r = fs_perm(dir, 3, 0);
    if (r == 0) r = sticky_ok(dir, name);
    if (r == 0) r = (flags & AT_REMOVEDIR) ? ((dir->ops && dir->ops->rmdir)  ? dir->ops->rmdir(dir, name)  : -EROFS)
                                           : ((dir->ops && dir->ops->unlink) ? dir->ops->unlink(dir, name) : -EROFS);
    iput(dir);
    return r;
}

static int sys_symlinkat(const char *utarget, int dirfd, const char *upath)
{
    char target[PATH_MAX];
    int r = strncpy_from_user(target, utarget, PATH_MAX);
    if (r < 0)  return r;
    if (r == 0) return -ENOENT;
    struct inode *dir; char name[256];
    if ((r = resolve_parent(dirfd, upath, &dir, name)) < 0) return r;
    if ((r = fs_perm(dir, 3, 0)) < 0) { iput(dir); return r; }
    r = (dir->ops && dir->ops->symlink) ? dir->ops->symlink(dir, name, target) : -EROFS;
    if (r == 0) own_named(dir, name);
    return r;
}

static int sys_linkat(int odirfd, const char *oldp, int ndirfd, const char *newp, uint32_t flags)
{
    struct inode *src, *dir; char name[256];
    int r = resolve(odirfd, oldp, (flags & AT_SYMLINK_FOLLOW) != 0, &src, 0);
    if (r < 0) return r;
    if ((r = resolve_parent(ndirfd, newp, &dir, name)) < 0) { iput(src); return r; }
    if (src->sb != dir->sb)  r = -EXDEV;
    if ((r = fs_perm(dir, 3, 0)) < 0) { iput(dir); iput(src); return r; }
    else r = (dir->ops && dir->ops->link) ? dir->ops->link(dir, name, src) : -EROFS;
    iput(dir); iput(src);
    return r;
}

static int sys_renameat2(int odirfd, const char *oldp, int ndirfd, const char *newp, uint32_t flags)
{
    if (flags) return -EINVAL;                                      // RENAME_NOREPLACE / EXCHANGE: not needed so far
    struct inode *od, *nd; char on[256], nn[256];
    int r = resolve_parent(odirfd, oldp, &od, on);
    if (r < 0) return r;
    if ((r = resolve_parent(ndirfd, newp, &nd, nn)) < 0) { iput(od); return r; }
    if ((r = fs_perm(od, 3, 0)) < 0 || (r = fs_perm(nd, 3, 0)) < 0 ||
        (r = sticky_ok(od, on)) < 0 || (r = sticky_ok(nd, nn)) < 0) { iput(od); iput(nd); return r; }
    if (od->sb != nd->sb)  r = -EXDEV;
    else r = (od->ops && od->ops->rename) ? od->ops->rename(od, on, nd, nn) : -EROFS;
    iput(od); iput(nd);
    return r;
}

static int sys_chmodat(int dirfd, const char *path, uint32_t mode, int follow)
{
    struct inode *in;
    int r = resolve(dirfd, path, follow, &in, 0);
    if (r < 0) return r;
    r = do_setattr(in, ATTR_MODE, mode, 0, 0, 0, 0);
    iput(in);
    return r;
}

static int sys_fchmod(uint32_t fd, uint32_t mode)
{
    struct file *f = get_file(fd);
    if (!f) return -EBADF;
    if (!f->inode) return -EPERM; return may_own(f->inode) ? do_setattr(f->inode, ATTR_MODE, mode, 0, 0, 0, 0) : -EPERM;
}
static int chown_ok(const struct inode *in, uint32_t uid, uint32_t gid)
{
    if (current->euid == 0) return 0;
    if (in->uid != current->euid) return -EPERM;
    if (id_bit(uid, 1) && uid != in->uid) return -EPERM;               // only root gives files away
    if (id_bit(gid, 1) && !in_group(gid, 0)) return -EPERM;            // a group you belong to
    return 0;
}

static int sys_chownat(int dirfd, const char *path, uint32_t uid, uint32_t gid, int follow)
{
    uint32_t valid = id_bit(uid, ATTR_UID) | id_bit(gid, ATTR_GID);
    struct inode *in;
    int r = resolve(dirfd, path, follow, &in, 0);
    if (r < 0) return r;
    if ((r = chown_ok(in, uid, gid)) < 0) { iput(in); return r; }
    r = may_own(in) ? do_setattr(in, ATTR_MODE, 0, 0, 0, 0, 0) : -EPERM;
    iput(in);
    return r;
}

static int sys_fchown(uint32_t fd, uint32_t uid, uint32_t gid)
{
    struct file *f = get_file(fd);
    if (!f) return -EBADF;
    uint32_t valid = id_bit(uid, ATTR_UID) | id_bit(gid, ATTR_GID);
    if (!f->inode) return -EPERM;
    if ((valid = chown_ok(f->inode, uid, gid)) < 0) { iput(f->inode); return valid; }
    return valid ? do_setattr(f->inode, valid, 0, uid, gid, 0, 0) : 0;
}

#define UTIME_NOW  0x3FFFFFFFu
#define UTIME_OMIT 0x3FFFFFFEu
static uint32_t now_sec(void) { return wall_epoch + ticks / TIMER_HZ; }

static int utimens_apply(int dirfd, const char *path, uint32_t flags, uint32_t valid, uint32_t at, uint32_t mt)
{
    if (!path) {                                                    // futimens(fd, times)
        struct file *f = get_file((uint32_t)dirfd);
        if (!f) return -EBADF;
        return f->inode ? do_setattr(f->inode, valid, 0, 0, 0, at, mt) : -EPERM;
    }
    struct inode *in;
    int r = resolve(dirfd, path, !(flags & AT_SYMLINK_NOFOLLOW), &in, 0);
    if (r < 0) return r;
    r = do_setattr(in, valid, 0, 0, 0, at, mt);
    iput(in);
    return r;
}

static int sys_utimensat(int dirfd, const char *path, const struct timespec *ts, uint32_t flags)
{
    uint32_t valid = ATTR_ATIME | ATTR_MTIME, at = now_sec(), mt = at;
    if (ts) {
        if (!ok_r(ts, 2 * sizeof *ts)) return -EFAULT;
        if ((uint32_t)ts[0].nsec == UTIME_OMIT) valid &= ~(uint32_t)ATTR_ATIME;
        else if ((uint32_t)ts[0].nsec != UTIME_NOW) at = (uint32_t)ts[0].sec;
        if ((uint32_t)ts[1].nsec == UTIME_OMIT) valid &= ~(uint32_t)ATTR_MTIME;
        else if ((uint32_t)ts[1].nsec != UTIME_NOW) mt = (uint32_t)ts[1].sec;
    }
    return utimens_apply(dirfd, path, flags, valid, at, mt);
}

static int sys_utimensat64(int dirfd, const char *path, const struct ts64 *ts, uint32_t flags)
{
    uint32_t valid = ATTR_ATIME | ATTR_MTIME, at = now_sec(), mt = at;
    if (ts) {
        if (!ok_r(ts, 2 * sizeof *ts)) return -EFAULT;
        if (ts[0].nsec == UTIME_OMIT) valid &= ~(uint32_t)ATTR_ATIME;
        else if (ts[0].nsec != UTIME_NOW) at = ts[0].sec_lo;
        if (ts[1].nsec == UTIME_OMIT) valid &= ~(uint32_t)ATTR_MTIME;
        else if (ts[1].nsec != UTIME_NOW) mt = ts[1].sec_lo;
    }
    return utimens_apply(dirfd, path, flags, valid, at, mt);
}

static void fill_stat(struct stat64 *st, const struct inode *in)    // in == NULL: the console
{
    zero(st, sizeof *st);
    st->st_blksize = 4096;
    if (!in) {
        st->st_dev_lo = 1; st->st_ino32 = st->st_ino_lo = 1;
        st->st_mode = 020620; st->st_nlink = 1; st->st_rdev_lo = 0x0500;
        return;
    }
    st->st_dev_lo  = in->sb->dev;
    st->st_ino32   = st->st_ino_lo = in->ino;
    st->st_mode    = in->mode;
    st->st_nlink   = in->nlink;
    st->st_uid     = in->uid;
    st->st_gid     = in->gid;
    st->st_rdev_lo = in->rdev;
    st->st_size_lo = in->size;
    st->st_blocks_lo = in->blocks ? in->blocks : (in->size + 511) / 512;
    st->atime = in->atime; st->mtime = in->mtime; st->ctime = in->ctime;
}

static void fill_stat_file(struct stat64 *st, const struct file *f)
{
    fill_stat(st, f->inode);                                         // NULL for the console and pipes
    if (f->type == F_PIPE) { st->st_mode = 010600; st->st_rdev_lo = 0; }
}

static int sys_fstat64(uint32_t fd, struct stat64 *st)
{
    struct file *f = get_file(fd);
    if (!f) return -EBADF;
    if (f->inode && f->inode->ops && f->inode->ops->refresh) f->inode->ops->refresh(f->inode);
    if (!ok_w(st, sizeof *st)) return -EFAULT;
    fill_stat_file(st, f);
    return 0;
}

static int sys_stat64(const char *path, struct stat64 *st, int follow)   // 195 = follow, 196 (lstat) = don't
{
    if (!ok_w(st, sizeof *st)) return -EFAULT;
    struct inode *in;
    int r = resolve(AT_FDCWD, path, follow, &in, 0);
    if (r < 0) return r;
    fill_stat(st, in);
    iput(in);
    return 0;
}

static int sys_fstatat64(int dirfd, const char *path, struct stat64 *st, uint32_t flags)
{
    if (!ok_w(st, sizeof *st)) return -EFAULT;
    if (flags & 0x1000) {                                            // AT_EMPTY_PATH
        if (!ok_r(path, 1)) return -EFAULT;
        if (*path == 0) return sys_fstat64((uint32_t)dirfd, st);
    }
    struct inode *in;
    int r = resolve(dirfd, path, !(flags & 0x100), &in, 0);          // AT_SYMLINK_NOFOLLOW = 0x100
    if (r < 0) return r;
    fill_stat(st, in);
    iput(in);
    return 0;
}

static int sys_access(const char *path, uint32_t mode)
{
    if (mode & ~7u) return -EINVAL;
    struct inode *in;
    int r = resolve(AT_FDCWD, path, 1, &in, 0);     // 1 = follow a final symlink; phys not needed
    if (r < 0) return r;
    r = check_access(in, mode, 1);                     // W_OK -> EROFS (except devices), X_OK needs an exec bit
    iput(in);                                       // drop the reference that resolve() gave us
    return r;
}

static int sys_statx(int dirfd, const char *path, uint32_t flags, uint32_t mask, uint8_t *buf)
{
    (void)mask;
    if (!ok_w(buf, 256)) return -EFAULT;
    if (!ok_r(path, 1)) return -EFAULT;

    struct stat64 st;
    if ((flags & 0x1000) && *path == 0) {
        struct file *f = get_file((uint32_t)dirfd);
        if (!f) return -EBADF;
        fill_stat_file(&st, f);
    } else {
        struct inode *in;
        int r = resolve(dirfd, path, !(flags & 0x100), &in, 0);
        if (r < 0) return r;
        fill_stat(&st, in);
        iput(in);
    }

    zero(buf, 256);
    uint32_t *w = (uint32_t *)buf;
    w[0]  = 0x7FF;                                           // STATX_BASIC_STATS
    w[1]  = st.st_blksize;
    w[4]  = st.st_nlink;  w[5] = st.st_uid;  w[6] = st.st_gid;
    *(uint16_t *)(buf + 28) = (uint16_t)st.st_mode;
    w[8]  = st.st_ino_lo;    w[9]  = st.st_ino_hi;
    w[10] = st.st_size_lo;   w[11] = st.st_size_hi;
    w[12] = st.st_blocks_lo; w[13] = st.st_blocks_hi;
    w[16] = st.atime;  w[18] = st.atime_ns;                  // atime: seconds (low word), nanoseconds
    w[24] = st.ctime;  w[26] = st.ctime_ns;                  // ctime
    w[28] = st.mtime;  w[30] = st.mtime_ns;                  // mtime
    w[32] = (st.st_rdev_lo >> 8) & 0xFFF;                    // stx_rdev_major
    w[33] = st.st_rdev_lo & 0xFF;                            // stx_rdev_minor
    w[34] = 0;                                               // stx_dev_major
    w[35] = st.st_dev_lo;                                    // stx_dev_minor
    return 0;
}

static int sys_dup(uint32_t fd)
{
    struct file *f = get_file(fd);
    if (!f) return -EBADF;
    int r = fd_alloc(file_get(f), 0, 0);
    if (r < 0) file_put(f);
    return r;
}

static int sys_dup2(uint32_t old, uint32_t nw, uint32_t flags, int strict)    // strict = dup3 semantics
{
    struct file *f = get_file(old);
    if (!f || nw >= MAX_FDS) return -EBADF;
    if (old == nw) return strict ? -EINVAL : (int)nw;
    struct file *old_f = current->files->fds[nw];
    current->files->fds[nw] = file_get(f);
    if (old_f) file_put(old_f);                      // slot is already updated: the file being closed is no longer visible in the table
    if (flags & O_CLOEXEC) CLOEXEC_SET(current, nw); else CLOEXEC_CLR(current, nw);
    return (int)nw;
}

static int sys_fcntl(uint32_t fd, uint32_t cmd, uint32_t arg)
{
    struct file *f = get_file(fd);
    if (!f) return -EBADF;
    switch (cmd) {
    case 0: case 1030: {                                           // F_DUPFD, F_DUPFD_CLOEXEC
        if (arg >= MAX_FDS) return -EINVAL;
        int r = fd_alloc(file_get(f), arg, cmd == 1030);
        if (r < 0) file_put(f);
        return r;
    }
// after
    case 1: return (int)CLOEXEC_GET(current, fd);                       // F_GETFD (FD_CLOEXEC = 1)
    case 2:                                                             // F_SETFD
        if (arg & 1) CLOEXEC_SET(current, fd); else CLOEXEC_CLR(current, fd);
        return 0;                           // F_GETFD / F_SETFD
    case 3: return (int)f->flags;                                  // F_GETFL
    case 4: f->flags = (f->flags & ~(uint32_t)(O_NONBLOCK | O_APPEND)) | (arg & (O_NONBLOCK | O_APPEND)); return 0;                                    // F_SETFL
    case 5: case 12:                                                // F_GETLK / F_GETLK64: report "unlocked"
        if (!ok_w((void *)arg, 2)) return -EFAULT;
        *(uint16_t *)arg = 2;                                       // F_UNLCK
        return 0;
    case 6: case 7: case 13: case 14: return 0;  
    case 1033: return 0;                               // F_ADD_SEALS: accepted, not enforced
    case 1034: return 0;
    default: return -EINVAL;
    }
}

static int sys_clock_gettime(uint32_t clk, struct timespec *u)
{
    if (!clk_valid(clk)) return -EINVAL;
    if (!ok_w(u, sizeof *u)) return -EFAULT;
    now_ts(u, clk);
    return 0;
}
static int sys_clock_settime(uint32_t clk, const struct timespec *u)
{
    if (clk != CLK_REALTIME) return -EINVAL;
    if (!ok_r(u, sizeof *u)) return -EFAULT;
    if (u->sec < 0 || u->nsec < 0 || u->nsec >= 1000000000) return -EINVAL;
    set_wall((uint32_t)u->sec);
    return 0;
}

static int sys_clock_getres(uint32_t clk, struct timespec *u)
{
    if (!clk_valid(clk)) return -EINVAL;
    if (u) {
        if (!ok_w(u, sizeof *u)) return -EFAULT;
        u->sec = 0;
        u->nsec = 1000000000 / TIMER_HZ;                             // timer resolution
    }
    return 0;
}

static int sys_nanosleep(const struct timespec *req, struct timespec *rem)
{
    if (!ok_r(req, sizeof *req)) return -EFAULT;
    if (req->sec < 0 || req->nsec < 0 || req->nsec >= 1000000000) return -EINVAL;
    if (rem && !ok_w(rem, sizeof *rem)) return -EFAULT;
    int r = do_sleep(1, 0, (uint32_t)req->sec, (uint32_t)req->nsec);
    if (rem) {
        uint32_t ms = (r == -EINTR) ? current->sleep_left_ms : 0;
        rem->sec = ms / 1000;
        rem->nsec = (ms % 1000) * 1000000;
    }
    return r;
}

static int sys_clock_nanosleep(uint32_t clk, uint32_t flags, const struct timespec *req, struct timespec *rem)
{
    if (!ok_r(req, sizeof *req)) return -EFAULT;
    if (req->sec < 0 || req->nsec < 0 || req->nsec >= 1000000000) return -EINVAL;
    if (rem && !ok_w(rem, sizeof *rem)) return -EFAULT;
    int r = do_sleep(clk, flags, (uint32_t)req->sec, (uint32_t)req->nsec);
    if (rem && !(flags & 1)) { rem->sec = 0; rem->nsec = 0; }        // rem is ignored for absolute sleeps
    return r;
}


/* ---------- misc ---------- */

struct user_desc { uint32_t entry_number, base_addr, limit, flags; };

static int sys_set_thread_area(struct user_desc *u)
{
    if (!ok_w(u, sizeof *u)) return -EFAULT;
    int idx = (int)u->entry_number;
    if (idx >= 6 && idx <= 8) {
        idx -= 6;
    } else {                                              // -1 (or anything else): pick a free slot
        for (idx = 0; idx < 3 && current->tls[idx].present; idx++);
        if (idx == 3) return -ESRCH;
    }
    current->tls[idx].base    = u->base_addr;
    current->tls[idx].limit   = u->limit;
    current->tls[idx].pages   = (u->flags >> 4) & 1;      // limit_in_pages
    current->tls[idx].present = !((u->flags >> 5) & 1);   // seg_not_present
    u->entry_number = 6 + idx;                            // user loads gs = (entry << 3) | 3
    apply_tls(current);
    return 0;
}

static void fill(char *dst, const char *s)
{
    int i = 0;
    while (s[i] && i < 64) { dst[i] = s[i]; i++; }
    while (i < 65) dst[i++] = 0;
}

static int sys_readlinkat(int dirfd, const char *path, char *ubuf, uint32_t size)
{
    if (size == 0) return -EINVAL;
    if (!ok_w(ubuf, size)) return -EFAULT;
    struct inode *in;
    int r = resolve(dirfd, path, 0, &in, 0);                         // don't follow the final link
    if (r < 0) return r;
    if (!S_ISLNK(in->mode)) { iput(in); return -EINVAL; }
    char tmp[256];
    int n = (in->ops && in->ops->readlink) ? in->ops->readlink(in, tmp, sizeof tmp) : -EINVAL;
    iput(in);
    if (n < 0) return n;
    if ((uint32_t)n > size) n = (int)size;
    copy(ubuf, tmp, n);                                              // no NUL terminator, like Linux
    return n;
}

static int sys_uname(char *u)
{
    if (!ok_w(u, 65 * 6)) return -EFAULT;
    fill(u + 65 * 0, "GNU/MikaOS");
    fill(u + 65 * 1, "mikaos");
    fill(u + 65 * 2, "5.10.0-mikaos");
    fill(u + 65 * 3, "#1");
    fill(u + 65 * 4, "i686");
    fill(u + 65 * 5, "(none)");
    return 0;
}

static uint32_t rng = 0x9E3779B9u;
static int sys_getrandom(uint8_t *buf, uint32_t len)     // NOT cryptographically secure
{
    if (len > 256) len = 256;
    if (!ok_w(buf, len)) return -EFAULT;
    random_fill(buf, len);
    return (int)len;
}

static int sys_netdbg(uint32_t cmd, uint32_t a1, uint32_t a2)
{
    switch (cmd) {
    case 1: {                                            // ping: a1 = IPv4 in host byte order, a2 -> uint32_t out[2] = { rtt_us, ttl }
        uint32_t *out = (uint32_t *)a2, ttl = 0;
        if (!ok_w(out, 8)) return -EFAULT;
        int us = net_ping(a1, 100, &ttl);                // up to one second
        if (us < 0) return us;
        out[0] = (uint32_t)us;
        out[1] = ttl;
        return 0;
    }
    case 2: arp_dump();        return 0;                 // these two print on the kernel console
    case 3: net_stats_dump();  return 0;
    case 4: net_verbose = a1 != 0; return 0;
    }
    return -EINVAL;
}

static int sys_futex_call(int t64, uint32_t uaddr, uint32_t op, uint32_t val,
                          uint32_t utime, uint32_t uaddr2, uint32_t val3)
{
    uint32_t cmd = op & 127;                                     // strip PRIVATE (128) and CLOCK_REALTIME (256)
    int has_to = 0; uint32_t ms = 0;
    if ((cmd == 0 || cmd == 9) && utime) {
        uint32_t sec, nsec;
        if (t64) {
            const struct ts64 *t = (const struct ts64 *)utime;
            if (!ok_r(t, sizeof *t)) return -EFAULT;
            sec = t->sec_lo; nsec = t->nsec;
        } else {
            const struct timespec *t = (const struct timespec *)utime;
            if (!ok_r(t, sizeof *t)) return -EFAULT;
            sec = (uint32_t)t->sec; nsec = (uint32_t)t->nsec;
        }
        has_to = 1;
        ms = (cmd == 9) ? abs_to_rel_ms(sec, nsec, (op & 256) ? 0 : 1)   // WAIT_BITSET timeouts are absolute
                        : ts_to_ms(sec, nsec);
    }
    return sys_futex(uaddr, cmd, val, has_to, ms, utime /* val2 for REQUEUE */, uaddr2, val3);
}

static int sys_capget(uint32_t uhdr, uint32_t udata)
{
    if (!ok_w((void *)uhdr, 8)) return -EFAULT;
    uint32_t *h = (uint32_t *)uhdr;
    uint32_t ver = h[0];
    int n = ver == 0x19980330u ? 1 : 2;                               // v1: one 32-bit set, v2/v3: two
    if (ver != 0x19980330u && ver != 0x20071026u && ver != 0x20080522u) {
        h[0] = 0x20080522u;                                           // report the version we speak, like Linux
        return udata ? -EINVAL : 0;
    }
    if (!udata) return 0;
    if (!ok_w((void *)udata, n * 12)) return -EFAULT;
    uint32_t *d = (uint32_t *)udata;
    for (int i = 0; i < n; i++) { d[i * 3] = 0xFFFFFFFFu; d[i * 3 + 1] = 0xFFFFFFFFu; d[i * 3 + 2] = 0; }
    return 0;
}

int sys_signalfd4(int fd, const struct ksigset *umask, uint32_t size, uint32_t flags);

static int sys_close_range(uint32_t first, uint32_t last, uint32_t flags)
{
    if (flags & ~6u) return -EINVAL;                               // CLOSE_RANGE_UNSHARE (2) | CLOSE_RANGE_CLOEXEC (4)
    if (first > last) return -EINVAL;
    if ((flags & 2) && current->files->refs > 1) {                 // UNSHARE: give this task a private copy of the table first
        struct files *n = files_fork(current->files);
        if (!n) return -ENOMEM;
        files_put(current->files);
        current->files = n;
    }
    for (uint32_t fd = first; fd < MAX_FDS && fd <= last; fd++) {
        if (!current->files->fds[fd]) continue;
        if (flags & 4) CLOEXEC_SET(current, fd);
        else sys_close(fd);
    }
    return 0;
}

static int sys_preadv(uint32_t fd, const struct iovec *iov, uint32_t cnt, uint32_t lo, uint32_t hi, int write)
{
    if (cnt > 1024) return -EINVAL;
    if (!ok_r(iov, cnt * sizeof *iov)) return -EFAULT;
    if (hi || (int32_t)lo < 0) return -EINVAL;                     // files are < 2 GiB here
    int total = 0;
    uint32_t pos = lo;
    for (uint32_t i = 0; i < cnt; i++) {
        int r = write ? sys_pwrite64(fd, (const void *)iov[i].base, iov[i].len, pos, 0)
                      : sys_pread64(fd, (void *)iov[i].base, iov[i].len, pos, 0);
        if (r < 0) return total ? total : r;
        total += r; pos += (uint32_t)r;
        if ((uint32_t)r < iov[i].len) break;                       // short transfer: stop
    }
    return total;
}

/* ---------- dispatcher (Linux i386 numbers) ---------- */

void syscall_handler(struct regs *r)
{
    current->syscall_nr = r->eax; 
        if (r->useresp < current->mm->stack_low) stack_grow(r, r->useresp); 
    uint32_t a = r->ebx, b = r->ecx, c = r->edx, d = r->esi, e = r->edi, f = r->ebp;
    int ret;

    switch (r->eax) {
    /* processes */
    case 1:   proc_exit((int)a);                                       // this thread (the group, if it's the leader)
    case 252: proc_exit_group((int)a);                       // exit, exit_group
    case 2:   ret = proc_fork(r); break;
    case 7:   ret = proc_wait4((int)a, (int *)b, (int)c); break;   // waitpid
    case 114: ret = proc_wait4((int)a, (int *)b, (int)c); break;   // wait4 (rusage ignored)
    case 20:  ret = current->tgid; break;                           // getpid
    case 64:  ret = proc_getppid(); break;                          // getppid
    case 224: ret = current->pid; break;                         // gettid
    case 158: schedule(); ret = 0; break;                          // sched_yield        // tgkill
    case 258: current->clear_child_tid = a; ret = current->pid; break;   // set_tid_address
    case 243: ret = sys_set_thread_area((struct user_desc *)a); break;               // open                 // openat
    case 6:   ret = sys_close(a); break;
    case 184: ret = sys_capget(a, b); break;   case 185: ret = 0; break;  // capset
    case 19:  ret = sys_lseek(a, (int32_t)b, c); break;
    case 140: ret = sys_llseek(a, b, c, (uint32_t *)d, e); break;                 // _llseek
    case 145: ret = sys_readv(a, (const struct iovec *)b, c); break;
    case 197: ret = sys_fstat64(a, (struct stat64 *)b); break;
    case 195: ret = sys_stat64((const char *)a, (struct stat64 *)b, 1); break;      // stat64
    case 196: ret = sys_stat64((const char *)a, (struct stat64 *)b, 0); break;      // lstat64 (links are real now)
    case 300: ret = sys_fstatat64((int)a, (const char *)b, (struct stat64 *)c, d); break;
    case 183: ret = sys_getcwd((char *)a, b); break;
    case 41:  ret = sys_dup(a); break;
    case 63:  ret = sys_dup2(a, b, 0, 0); break;  
    case 330: ret = sys_dup2(a, b, c, 1); break;                                     // dup3
    case 221: ret = sys_fcntl(a, b, c); break;  
    case 383: ret = sys_statx((int)a, (const char *)b, c, d, (uint8_t *)e); break;    
    case 42:  ret = sys_pipe2((int *)a, 0); break;            // pipe
    case 331: ret = sys_pipe2((int *)a, b); break;     
    case 768: ret = sys_netdbg(a, b, c); break;
    case 34: ret = 0; break;               // nice
    case 96: ret = 20; break;              // getpriority: a normal priority
    case 97: ret = 0; break;               // setpriority: Xorg raises its own priority at startup

    case 168: ret = sys_poll(a, b, (int32_t)c); break;
    case 309: ret = sys_ppoll(a, b, c, 0); break;
    case 414: ret = sys_ppoll(a, b, c, 1); break;                          // ppoll_time64
    case 142: ret = sys_newselect((int)a, b, c, d, e); break;
    case 308: ret = sys_pselect6((int)a, b, c, d, e, 0); break;
    case 413: ret = sys_pselect6((int)a, b, c, d, e, 1); break;
    case 102: ret = sys_socketcall(a, (const uint32_t *)b); break;
    case 359: case 360: case 361: case 362: case 363: case 364: case 365:
    case 366: case 367: case 368: case 369: case 371: case 373:
              ret = sock_direct(r->eax, a, b, c, d, e, f); break;                          // sendmsg / recvmsg: later
    case 370: case 372:
    ret = sock_direct(r->eax, a, b, c, d, e, f);
    break;
    case 254: ret = sys_epoll_create1(0); break;                                              // epoll_create(size)
    case 329: ret = sys_epoll_create1(a); break;                                              // epoll_create1
    case 255: ret = sys_epoll_ctl((int)a, (int)b, (int)c, (const void *)d); break;
    case 256: ret = sys_epoll_wait((int)a, b, (int)c, (int)d); break;
    case 319: ret = sys_epoll_wait((int)a, b, (int)c, (int)d); break;     
    case 437: ret = sys_openat2((int)a, (const char *)b, (const uint32_t *)c, d); break;
    case 120:
        if (a & 0x10000) ret = proc_clone(r, a, b, c, d, e);         // CLONE_THREAD: a real thread
        else             ret = proc_fork_ns(r, a, b);                // fork-style: b is the child's stack (0 for a plain fork)
        break;

    case 5:   ret = traced_open(AT_FDCWD, (const char *)a, b, c); break;
    case 8:   ret = do_open(AT_FDCWD, (const char *)a, O_CREAT | 1 | O_TRUNC, b); break;      // creat (1 = O_WRONLY)
    case 295: ret = traced_open((int)a, (const char *)b, c, d); break;
    case 181: ret = sys_pwrite64(a, (const void *)b, c, d, e); break;
    case 92:  ret = sys_truncate((const char *)a, b); break;
    case 93:  ret = sys_ftruncate(a, b); break;
    case 193: ret = c ? -EFBIG : sys_truncate((const char *)a, b); break;                     // truncate64(path, lo, hi)
    case 194: ret = c ? -EFBIG : sys_ftruncate(a, b); break;                                  // ftruncate64
    case 10:  ret = sys_unlinkat(AT_FDCWD, (const char *)a, 0); break;
    case 40:  ret = sys_unlinkat(AT_FDCWD, (const char *)a, AT_REMOVEDIR); break;
    case 301: ret = sys_unlinkat((int)a, (const char *)b, c); break;
    case 39:  ret = sys_mkdirat(AT_FDCWD, (const char *)a, b); break;
    case 296: ret = sys_mkdirat((int)a, (const char *)b, c); break;
    case 38:  ret = sys_renameat2(AT_FDCWD, (const char *)a, AT_FDCWD, (const char *)b, 0); break;
    case 302: ret = sys_renameat2((int)a, (const char *)b, (int)c, (const char *)d, 0); break;
    case 353: ret = sys_renameat2((int)a, (const char *)b, (int)c, (const char *)d, e); break;
    case 9:   ret = sys_linkat(AT_FDCWD, (const char *)a, AT_FDCWD, (const char *)b, 0); break;
    case 303: ret = sys_linkat((int)a, (const char *)b, (int)c, (const char *)d, e); break;
    case 83:  ret = sys_symlinkat((const char *)a, AT_FDCWD, (const char *)b); break;
    case 304: ret = sys_symlinkat((const char *)a, (int)b, (const char *)c); break;
    case 15:  ret = sys_chmodat(AT_FDCWD, (const char *)a, b, 1); break;
    case 94:  ret = sys_fchmod(a, b); break;
    case 306: ret = sys_chmodat((int)a, (const char *)b, c, 1); break;
        case 116: ret = sys_sysinfo((struct ksysinfo *)a); break;                         // ipc: SysV shm/sem/msg; callers fall back
    case 241: ret = 0; break;                                    // sched_setaffinity
    case 242: ret = sys_sched_getaffinity((int)a, b, (uint32_t *)c); break;
    case 323: ret = sys_eventfd2(a, 0); break;                   // eventfd
    case 328: ret = sys_eventfd2(a, b); break;                   // eventfd2
    case 356: ret = sys_memfd_create((const char *)a, b); break;                              // memfd_create
    case 182: case 212: ret = sys_chownat(AT_FDCWD, (const char *)a, b, c, 1); break;         // chown, chown32
    case 16:  case 198: ret = sys_chownat(AT_FDCWD, (const char *)a, b, c, 0); break;         // lchown, lchown32
    case 95:  case 207: ret = sys_fchown(a, b, c); break;
    case 298: ret = sys_chownat((int)a, (const char *)b, c, d, !(e & AT_SYMLINK_NOFOLLOW)); break;
    case 320: ret = sys_utimensat((int)a, (const char *)b, (const struct timespec *)c, d); break;
    case 412: ret = sys_utimensat64((int)a, (const char *)b, (const struct ts64 *)c, d); break;
    case 36: case 118: case 148: case 344: ret = vfs_sync_all(); break;                       // sync, fsync, fdatasync, syncfs
    case 268: ret = sys_statfs64((const char *)a, b, (struct statfs64 *)c); break;
    case 269: ret = sys_fstatfs64(a, b, (struct statfs64 *)c); break;
    case 60:  { uint32_t old = current->umask; current->umask = a & 0777; ret = (int)old; break; }
    case 143: ret = 0; break;                                                                 // flock: advisory, nothing contends yet
    case 272: ret = 0; break;                                                                 // fadvise64_64
    case 324: ret = -EOPNOTSUPP; break;                                                       // fallocate
    case 14: case 297: ret = -EPERM; break;                                                   // mknod
    case 226: case 227: case 228: case 229: case 230: case 231:
    case 232: case 233: case 234: case 235: case 236: case 237: ret = -ENOTSUP; break;        // extended attributes

    case 239: case 322: case 325: case 326: case 354: ret = -ENOSYS; break;

    case 21:  ret = sys_mount((const char *)a, (const char *)b, (const char *)c, d, (const void *)e); break;
    case 22:  ret = sys_umount2((const char *)a, 0); break;
    case 52:  ret = sys_umount2((const char *)a, b); break;
    case 217: ret = sys_pivot_root((const char *)a, (const char *)b); break;
    case 310: ret = sys_unshare(a); break;
    case 74: case 121: ret = 0; break;                          // sethostname, setdomainname: no UTS namespace, accept                                // capset

    case 24:  ret = (int)current->uid;  break;                  // getuid
    case 47:  ret = (int)current->gid;  break;                  // getgid
    case 49:  ret = (int)current->euid; break;                  // geteuid
    case 50:  ret = (int)current->egid; break;                  // getegid
    case 199: ret = (int)current->uid;  break;                  // the 32-bit versions musl uses
    case 200: ret = (int)current->gid;  break;
    case 201: ret = (int)current->euid; break;
    case 202: ret = (int)current->egid; break;
    case 203: ret = sys_setreuid(a, b); break;
    case 204: ret = sys_setregid(a, b); break;
    case 205: ret = sys_getgroups((int)a, (uint32_t *)b); break;
    case 206: ret = sys_setgroups((int)a, (const uint32_t *)b); break;
    case 208: ret = sys_setresuid(a, b, c); break;
    case 209: ret = sys_getresuid((uint32_t *)a, (uint32_t *)b, (uint32_t *)c); break;
    case 210: ret = sys_setresgid(a, b, c); break;
    case 211: ret = sys_getresgid((uint32_t *)a, (uint32_t *)b, (uint32_t *)c); break;
    case 213: ret = sys_setuid(a); break;
    case 214: ret = sys_setgid(a); break;
    case 215: ret = sys_setfsuid(a); break;
    case 216: ret = sys_setfsgid(a); break;
    case 111: ret = 0; break;                                   // vhangup: login programs call it on their tty
    case 321: ret = sys_signalfd4((int)a, (const struct ksigset *)b, c, 0); break;     // signalfd
    case 327: ret = sys_signalfd4((int)a, (const struct ksigset *)b, c, d); break;     // signalfd4

    case 37:  ret = proc_kill_pid((int)a, (int)b); break;
    case 238: ret = proc_kill_pid((int)a, (int)b); break;                        // tkill
    case 270: ret = proc_kill_pid((int)b, (int)c); break;                        // tgkill
    case 174: ret = sys_rt_sigaction((int)a, (const struct ksigaction *)b, (struct ksigaction *)c, d); break;
    case 175: ret = sys_rt_sigprocmask((int)a, (const struct ksigset *)b, (struct ksigset *)c, d); break;
    case 176: ret = sys_rt_sigpending((struct ksigset *)a, b); break;
    case 179: ret = sys_rt_sigsuspend((const struct ksigset *)a, b); break;
    case 29:  ret = sys_pause(); break;
    case 119: ret = sys_rt_sigreturn(r, 1); break;                               // sigreturn
    case 173: ret = sys_rt_sigreturn(r, 0); break;                               // rt_sigreturn
    case 186: ret = 0; break;                                                    // sigaltstack: still a stub
    case 27:  ret = sys_alarm(a); break;
    case 104: ret = sys_setitimer((int)a, (const struct itimerval *)b, (struct itimerval *)c); break;
    case 105: ret = sys_getitimer((int)a, (struct itimerval *)b); break;
    case 133: ret = sys_fchdir(a); break;     // uids/gids: everyone is root

    /* new: the setters succeed silently (we are always root, uid/gid stay 0) */

    /* process groups and sessions */
    case 57:  ret = proc_setpgid((int)a, (int)b); break;
    case 65:  ret = current->pgid; break;
    case 132: ret = proc_getpgid((int)a); break;
    case 66:  ret = proc_setsid(); break;
    case 147: ret = proc_getsid((int)a); break;

    /* memory */
    case 45:  ret = (int)sys_brk(a); break;
    case 192: ret = sys_mmap2(a, b, c, d, (int)e, r->ebp); break;
    case 91:  ret = sys_munmap(a, b); break;
    case 125: ret = sys_mprotect(a, b, c); break;
    case 219: ret = 0; break;                                      // madvise: advice only
    case 190: ret = proc_fork(r); break; 

    /* I/O */
    case 3:   ret = sys_read(a, (void *)b, c); break;
    case 4:   ret = sys_write(a, (const char *)b, c); break;
    case 146: ret = sys_writev(a, (const struct iovec *)b, c); break;
    case 54:  ret = sys_ioctl(a, b, c); break;
    case 11:  ret = sys_execve(r, (const char *)a, b, c); break;
    case 220: ret = sys_getdents64(a, (uint8_t *)b, c); break;
    case 12:  ret = sys_chdir((const char *)a); break;                      // umask (returns the old mask)
    case 85:  ret = sys_readlinkat(AT_FDCWD, (const char *)a, (char *)b, c); break;                           // readlink: nothing here is a symlink
    case 43:  ret = sys_times((int32_t *)a); break;
    case 76: case 191: ret = sys_ugetrlimit(a, (uint32_t *)b); break;
    case 163: ret = sys_mremap(a, b, c, d); break;                 
    case 172: ret = sys_prctl(a, b); break;     // prctl                  // getgroups32: no supplementary groups
    case 33:  ret = sys_faccessat(AT_FDCWD, (const char *)a, b, 0); break;     // access
    case 307: ret = sys_faccessat((int)a, (const char *)b, c, 0); break;       // faccessat
    case 439: ret = sys_faccessat((int)a, (const char *)b, c, d); break;       // faccessat2
    case 305: ret = sys_readlinkat((int)a, (const char *)b, (char *)c, d); break;
    case 13:  ret = sys_time((int32_t *)a); break;
    case 78:  ret = sys_gettimeofday((struct timeval *)a, (uint32_t *)b); break;
    case 79:  ret = sys_settimeofday((const struct timeval *)a); break;
    case 162: ret = sys_nanosleep((const struct timespec *)a, (struct timespec *)b); break;
    case 264: ret = sys_clock_settime(a, (const struct timespec *)b); break;
    case 265: ret = sys_clock_gettime(a, (struct timespec *)b); break;
    case 266: ret = sys_clock_getres(a, (struct timespec *)b); break;
    case 267: ret = sys_clock_nanosleep(a, b, (const struct timespec *)c, (struct timespec *)d); break;
    case 403: ret = sys_clock_gettime64(a, (struct ts64 *)b); break;
    case 404: ret = sys_clock_settime64(a, (const struct ts64 *)b); break;
    case 406: ret = sys_clock_getres64(a, (struct ts64 *)b); break;
    case 407: ret = sys_clock_nanosleep64(a, b, (const struct ts64 *)c, (struct ts64 *)d); break;
    case 340: {                                                    // prlimit64(pid, resource, new, old)
        uint32_t *old = (uint32_t *)d;
        if (old) {
            if (!ok_w(old, 16)) { ret = -EFAULT; break; }
            uint32_t cur = b == 3 ? 0x800000u : b == 7 ? MAX_FDS : 0xFFFFFFFFu;
            uint32_t max = b == 7 ? MAX_FDS : 0xFFFFFFFFu;
            old[0] = cur; old[1] = cur == 0xFFFFFFFFu ? 0xFFFFFFFFu : 0;
            old[2] = max; old[3] = max == 0xFFFFFFFFu ? 0xFFFFFFFFu : 0;
        }
        ret = 0;
        break;
    }

    /* identity, signals, misc */     // uids/gids: everyone is root                                   // sigaltstack
    case 122: ret = sys_uname((char *)a); break;
    case 355: ret = sys_getrandom((uint8_t *)a, b); break;        
    
    case 240: ret = sys_futex_call(0, a, b, c, d, e, f); break;   // futex
    case 422: ret = sys_futex_call(1, a, b, c, d, e, f); break;   // futex_time64 (musl tries this first)
    case 375: ret = -ENOSYS; break;                     
    case 117: ret = sys_ipc(a, b, c, d, e); break;
    case 395: ret = sys_shmget_d((int)a, b, (int)c); break;
    case 396: ret = sys_shmctl_d((int)a, (int)b, c); break;
    case 397: ret = sys_shmat_d((int)a, b, (int)c); break;
    case 398: ret = sys_shmdt_d(a); break;          // membarrier// futex: no threads yet

    case 436: ret = sys_close_range(a, b, c); break;
    case 180: ret = sys_pread64(a, (void *)b, c, d, e); break;                           // pread64
    case 333: ret = sys_preadv(a, (const struct iovec *)b, c, d, e, 0); break;           // preadv
    case 334: ret = sys_preadv(a, (const struct iovec *)b, c, d, e, 1); break;           // pwritev
    case 378: ret = (d == 0xFFFFFFFFu && e == 0xFFFFFFFFu)                               // preadv2: offset -1 means "current position"
                  ? sys_readv(a, (const struct iovec *)b, c)
                  : sys_preadv(a, (const struct iovec *)b, c, d, e, 0); break;
    case 379: ret = (d == 0xFFFFFFFFu && e == 0xFFFFFFFFu)                               // pwritev2 (the RWF_* flags in ebp are ignored)
                  ? sys_writev(a, (const struct iovec *)b, c)
                  : sys_preadv(a, (const struct iovec *)b, c, d, e, 1); break;

    default:
#if LOG_UNIMPLEMENTED
        print("[pid %u: unimplemented syscall %u (%X, %X, %X, %X, %X)]\n",
              current->pid, r->eax, a, b, c, d, e);
#endif
        ret = -ENOSYS;
    }

    #if TRACE_PROG
    trace_call(r, current->syscall_nr, ret);
    #endif
    r->eax = (uint32_t)ret;
}
