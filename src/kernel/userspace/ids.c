#include "userspace/proc.h"
#include "kabi.h"

int ok_w(void *p, uint32_t n);
int ok_r(const void *p, uint32_t n);
#define NO_ID 0xFFFFFFFFu

static int root(void) { return current->euid == 0; }
static int among(uint32_t v, uint32_t a, uint32_t b, uint32_t c) { return v == a || v == b || v == c; }

int sys_setuid(uint32_t u)
{
    struct process *p = current;
    if (u == NO_ID) return -EINVAL;
    if (root()) { p->uid = p->euid = p->suid = u; return 0; }
    if (u == p->uid || u == p->suid) { p->euid = u; return 0; }
    return -EPERM;
}

int sys_setgid(uint32_t g)
{
    struct process *p = current;
    if (g == NO_ID) return -EINVAL;
    if (root()) { p->gid = p->egid = p->sgid = g; return 0; }
    if (g == p->gid || g == p->sgid) { p->egid = g; return 0; }
    return -EPERM;
}

int sys_setreuid(uint32_t r, uint32_t e)
{
    struct process *p = current;
    uint32_t ou = p->uid, oe = p->euid, os = p->suid;
    if (r != NO_ID && !(root() || r == ou || r == oe)) return -EPERM;
    if (e != NO_ID && !(root() || e == ou || e == oe || e == os)) return -EPERM;
    if (r != NO_ID) p->uid = r;
    if (e != NO_ID) p->euid = e;
    if (r != NO_ID || (e != NO_ID && e != ou)) p->suid = p->euid;
    return 0;
}

int sys_setregid(uint32_t r, uint32_t e)
{
    struct process *p = current;
    uint32_t og = p->gid, oe = p->egid, os = p->sgid;
    if (r != NO_ID && !(root() || r == og || r == oe)) return -EPERM;
    if (e != NO_ID && !(root() || e == og || e == oe || e == os)) return -EPERM;
    if (r != NO_ID) p->gid = r;
    if (e != NO_ID) p->egid = e;
    if (r != NO_ID || (e != NO_ID && e != og)) p->sgid = p->egid;
    return 0;
}

int sys_setresuid(uint32_t r, uint32_t e, uint32_t s)
{
    struct process *p = current;
    if (!root()) {
        if (r != NO_ID && !among(r, p->uid, p->euid, p->suid)) return -EPERM;
        if (e != NO_ID && !among(e, p->uid, p->euid, p->suid)) return -EPERM;
        if (s != NO_ID && !among(s, p->uid, p->euid, p->suid)) return -EPERM;
    }
    if (r != NO_ID) p->uid = r;
    if (e != NO_ID) p->euid = e;
    if (s != NO_ID) p->suid = s;
    return 0;
}

int sys_setresgid(uint32_t r, uint32_t e, uint32_t s)
{
    struct process *p = current;
    if (!root()) {
        if (r != NO_ID && !among(r, p->gid, p->egid, p->sgid)) return -EPERM;
        if (e != NO_ID && !among(e, p->gid, p->egid, p->sgid)) return -EPERM;
        if (s != NO_ID && !among(s, p->gid, p->egid, p->sgid)) return -EPERM;
    }
    if (r != NO_ID) p->gid = r;
    if (e != NO_ID) p->egid = e;
    if (s != NO_ID) p->sgid = s;
    return 0;
}

static int put3(uint32_t *r, uint32_t *e, uint32_t *s, uint32_t a, uint32_t b, uint32_t c)
{
    if (!ok_w(r, 4) || !ok_w(e, 4) || !ok_w(s, 4)) return -EFAULT;
    *r = a; *e = b; *s = c;
    return 0;
}
int sys_getresuid(uint32_t *r, uint32_t *e, uint32_t *s) { return put3(r, e, s, current->uid, current->euid, current->suid); }
int sys_getresgid(uint32_t *r, uint32_t *e, uint32_t *s) { return put3(r, e, s, current->gid, current->egid, current->sgid); }

int sys_getgroups(int size, uint32_t *list)
{
    int n = current->ngroups;
    if (size == 0) return n;
    if (size < n) return -EINVAL;
    if (n && !ok_w(list, (uint32_t)n * 4)) return -EFAULT;
    for (int i = 0; i < n; i++) list[i] = current->groups[i];
    return n;
}

int sys_setgroups(int size, const uint32_t *list)
{
    if (!root()) return -EPERM;
    if (size < 0 || size > NGROUPS_MAX) return -EINVAL;
    if (size && !ok_r(list, (uint32_t)size * 4)) return -EFAULT;
    for (int i = 0; i < size; i++) current->groups[i] = list[i];
    current->ngroups = size;
    return 0;
}

int sys_setfsuid(uint32_t u) { (void)u; return (int)current->euid; }       // we have no separate fs id: report the effective one
int sys_setfsgid(uint32_t g) { (void)g; return (int)current->egid; }