#pragma once
#include "common.h"
struct file;
struct file *get_file(uint32_t fd);
int fd_alloc(struct file *f, uint32_t minfd, int cloexec);
int sys_poll(uint32_t ufds, uint32_t n, int32_t timeout_ms);
int sys_ppoll(uint32_t ufds, uint32_t n, uint32_t uts, int is64);
int sys_newselect(int n, uint32_t r, uint32_t w, uint32_t e, uint32_t utv);
int sys_pselect6(int n, uint32_t r, uint32_t w, uint32_t e, uint32_t uts, int is64);
int sys_socketcall(uint32_t call, const uint32_t *uargs);
int sys_socket(int domain, int type, int proto);
int sock_direct(uint32_t nr, uint32_t a, uint32_t b, uint32_t c, uint32_t d, uint32_t e, uint32_t f);
// ksys.h: new exports (remove `static` from these two functions in syscall.c)
struct inode;
int resolve_k(int dirfd, const char *raw, int follow, struct inode **out, char *phys);
int resolve_parent_k(int dirfd, const char *raw, struct inode **dir, char *name);
int sys_epoll_create1(uint32_t flags);
int sys_epoll_ctl(int epfd, int op, int fd, const void *uev);
int sys_epoll_wait(int epfd, uint32_t uevents, int maxevents, int timeout_ms);
int sys_eventfd2(uint32_t, uint32_t);
int sys_memfd_create(const char *, uint32_t);
int sys_shmget_d(int key, uint32_t size, int flg);
int sys_shmat_d(int id, uint32_t addr, int flg);
int sys_shmdt_d(uint32_t addr);
int sys_shmctl_d(int id, int cmd, uint32_t buf);
int sys_ipc(uint32_t call, uint32_t first, uint32_t second, uint32_t third, uint32_t ptr);
int sys_setuid(uint32_t u);
int sys_setgid(uint32_t g);
int sys_setreuid(uint32_t r, uint32_t e);
int sys_setregid(uint32_t r, uint32_t e);
int sys_setresuid(uint32_t r, uint32_t e, uint32_t s);
int sys_setresgid(uint32_t r, uint32_t e, uint32_t s);
static int put3(uint32_t *r, uint32_t *e, uint32_t *s, uint32_t a, uint32_t b, uint32_t c);
int sys_getresuid(uint32_t *r, uint32_t *e, uint32_t *s);
int sys_getresgid(uint32_t *r, uint32_t *e, uint32_t *s);
int sys_getgroups(int size, uint32_t *list);
int sys_setfsuid(uint32_t u);      // we have no separate fs id: report the effective one
int sys_setfsgid(uint32_t g);
int sys_setgroups(int size, const uint32_t *list);