#include "ksys.h"
#include "fs/file.h"
#include "net/sock.h"
#include "term/term.h"
#include "net/net.h"
#include "mem/kheap.h"
#include "userspace/proc.h"
#include "fs/uaccess.h"
#include "kabi.h"
#include "fs/vfs.h"

#define AF_INET      2
#define SOCK_STREAM  1
#define SOCK_DGRAM   2
#define MSG_DONTWAIT 0x40
#define SOL_SOCKET   1
#define SOL_TCP 6
#define SO_TYPE      3
#define SO_ERROR     4
#define SO_SNDBUF    7
#define SO_RCVBUF    8
#define AF_UNIX    1
#define SO_ACCEPTCONN 30
#define SO_PEERCRED   17

struct sockaddr_in { uint16_t family, port; uint8_t addr[4]; uint8_t zero[8]; };
_Static_assert(sizeof(struct sockaddr_in) == 16, "sockaddr_in");

#define MSG_OOB        0x01
#define MSG_PEEK       0x02
#define MSG_CTRUNC     0x08
#define MSG_TRUNC      0x20
#define MSG_DONTWAIT   0x40
#define MSG_EOR        0x80
#define MSG_WAITALL    0x100
#define MSG_NOSIGNAL   0x4000

#define AF_NETLINK 16
static inline int is_stream(const struct socket *s) { return s->kind == 2 || s->kind == 3; }

struct msghdr32 { uint32_t name, namelen, iov, iovlen, control, controllen, flags; };
struct kiovec   { uint32_t base, len; };
_Static_assert(sizeof(struct msghdr32) == 28, "msghdr layout");

#define MSG_ERRQUEUE 0x2000
#define MAX_IOV      16

/* Linux i386 userspace msghdr layout */
struct k_msghdr {
    void *msg_name;
    uint32_t msg_namelen;
    struct k_iovec *msg_iov;
    uint32_t msg_iovlen;
    void *msg_control;
    uint32_t msg_controllen;
    uint32_t msg_flags;
};

static int stream_send(struct socket *s, const void *b, uint32_t n, int nb, int nosig)
{ return s->kind == 2 ? tcp_send(s, b, n, nb, nosig) : unix_send(s, b, n, nb, nosig); }

static int stream_recv(struct socket *s, void *b, uint32_t n, int nb)
{ return s->kind == 2 ? tcp_recv(s, b, n, nb) : unix_recv(s, b, n, nb); }


_Static_assert(sizeof(struct k_msghdr) == 28, "i386 msghdr size");

/* ---- the file operations of a socket (read()/write()/close()/poll()/ioctl() work on it like on any fd) ---- */

static void sock_destroy(struct socket *s)
{
    if (s->kind == 3)      { unix_close(s); kfree(s); }
    else if (s->kind == 2) { tcp_close(s);  kfree(s); }
    else if (s->kind == 4) kfree(s);
    else                   udp_close(s);
}

static int get_unix_addr(const void *uaddr, uint32_t len, char *path, uint32_t *plen, int *abstract)
{
    if (len < 3 || len > 110) return -EINVAL;
    if (!uok_r(uaddr, len)) return -EFAULT;
    const uint8_t *a = uaddr;
    if (*(const uint16_t *)a != AF_UNIX) return -EAFNOSUPPORT;
    uint32_t n = len - 2;
    if (a[2] == 0) {
        if (n < 2) return -EINVAL;                                   // an empty abstract name would be "autobind"
        *abstract = 1;
        *plen = n - 1;
        ncopy(path, a + 3, n - 1);
        return 0;
    }
    uint32_t l = 0;
    while (l < n && a[2 + l]) l++;
    *abstract = 0;
    *plen = l;
    ncopy(path, a + 2, l);
    path[l] = 0;
    return 0;
}

static int put_unix_name(void *uaddr, uint32_t *ualen, struct socket *s, int want_peer)
{
    if (!uaddr) return 0;
    if (!ualen || !uok_r(ualen, 4) || !uok_w(ualen, 4)) return -EFAULT;
    uint8_t buf[110];
    nzero(buf, sizeof buf);
    buf[0] = AF_UNIX;
    uint32_t total = 2 + unix_get_name(s, want_peer, (char *)buf + 2);
    uint32_t n = *ualen < total ? *ualen : total;
    if (!uok_w(uaddr, n)) return -EFAULT;
    ncopy(uaddr, buf, n);
    *ualen = total;
    return 0;
}

static int sock_read(struct file *f, void *buf, uint32_t n)
{
    struct socket *s = f->priv;
    int nb = (f->flags & O_NONBLOCK) != 0;
    if (s->kind == 4) return netlink_recv(s, buf, n);
    return is_stream(s) ? stream_recv(s, buf, n, nb) : udp_recv(s, buf, n, 0, 0, nb);
}

static int sock_write(struct file *f, const void *buf, uint32_t n)
{
    struct socket *s = f->priv;
    if (s->kind == 4) return netlink_send(s, buf, n);
    if (is_stream(s)) return stream_send(s, buf, n, (f->flags & O_NONBLOCK) != 0, 0);
    if (!s->connected) return -EDESTADDRREQ;
    return udp_sendto(s, s->raddr, s->rport, buf, n);
}

static void sock_close(struct file *f) { sock_destroy(f->priv); }

static uint32_t sock_poll(struct file *f)
{
    struct socket *s = f->priv;
    if (s->kind == 2) return tcp_poll_mask(s);
    if (s->kind == 3) return unix_poll_mask(s);
    if (s->kind == 4) return netlink_poll(s);
    return POLLOUT | (s->qcount ? POLLIN : 0) | (s->err ? POLLERR : 0);
}

static int if_index_of(const char *n)
{
    if (n[0] == 'l' && n[1] == 'o' && !n[2]) return 1;
    if (n[0] == 'e' && n[1] == 't' && n[2] == 'h' && n[3] == '0' && !n[4]) return 2;
    return 0;
}

static int if_ioctl(uint32_t cmd, uint32_t arg)                 // struct ifreq: 16 bytes of name, then a 16-byte union
{
    if (!uok_r((void *)arg, 32) || !uok_w((void *)arg, 32)) return -EFAULT;
    char *name = (char *)arg;
    uint32_t *u = (uint32_t *)(name + 16);
    if (cmd == 0x8910) {                                        // SIOCGIFNAME: index -> name
        int i = (int)u[0];
        if (i != 1 && i != 2) return -ENODEV;
        nzero(name, 16);
        ncopy(name, i == 1 ? "lo" : "eth0", i == 1 ? 3 : 5);
        return 0;
    }
    char nm[17];
    ncopy(nm, name, 16); nm[16] = 0;
    int idx = if_index_of(nm);
    if (!idx) return -ENODEV;
    switch (cmd) {
    case 0x8933: u[0] = (uint32_t)idx; return 0;                                 // SIOCGIFINDEX
    case 0x8913: nzero(u, 16); *(uint16_t *)u = idx == 1 ? 0x49 : 0x1043; return 0;   // SIOCGIFFLAGS: UP|RUNNING|LOOPBACK, or UP|BROADCAST|RUNNING|MULTICAST
    case 0x8914: return 0;                                                       // SIOCSIFFLAGS: accepted
    case 0x8921: u[0] = idx == 1 ? 65536 : 1500; return 0;                       // SIOCGIFMTU
    case 0x8915: {                                                               // SIOCGIFADDR
        nzero(u, 16);
        ((uint16_t *)u)[0] = AF_INET;
        put_ip((uint8_t *)u + 4, idx == 1 ? 0x7F000001u : netcfg.ip);
        return 0;
    }
    }
    return -EOPNOTSUPP;
}

static int sock_ioctl(struct file *f, uint32_t cmd, uint32_t arg)
{
    struct socket *s = f->priv;
    if (cmd == 0x541B) {                                     // FIONREAD: size of the next datagram
        if (!uok_w((void *)arg, 4)) return -EFAULT;
        *(int *)arg = s->kind == 2 ? (int)tcp_rcv_avail(s)
            : s->kind == 3 ? (int)unix_rcv_avail(s)
            : (s->qcount ? s->q[s->qhead].len : 0);
        return 0;
    }
    if (cmd == 0x5421) {                                     // FIONBIO
        if (!uok_r((void *)arg, 4)) return -EFAULT;
        if (*(int *)arg) f->flags |= O_NONBLOCK; else f->flags &= ~(uint32_t)O_NONBLOCK;
        return 0;
    }
    if (cmd >= 0x8910 && cmd <= 0x8933) return if_ioctl(cmd, arg);
    return -ENOTTY;
}

static const struct file_ops sock_ops = {
    .read = sock_read, .write = sock_write, .ioctl = sock_ioctl, .close = sock_close, .poll = sock_poll,
};

/* ---- helpers ---- */

static struct socket *get_sock(int fd, struct file **fp, int *err)
{
    struct file *f = get_file((uint32_t)fd);
    if (!f)                   { *err = -EBADF;    return 0; }
    if (f->type != F_SOCKET)  { *err = -ENOTSOCK; return 0; }
    if (fp) *fp = f;
    return f->priv;
}

static int get_addr(const void *uaddr, uint32_t len, uint32_t *ip, uint16_t *port)
{
    if (len < sizeof(struct sockaddr_in)) return -EINVAL;
    if (!uok_r(uaddr, sizeof(struct sockaddr_in))) return -EFAULT;
    const struct sockaddr_in *a = uaddr;
    if (a->family != AF_INET) return -EAFNOSUPPORT;
    *port = ntohs(a->port);
    *ip = get_ip(a->addr);
    return 0;
}

static int put_addr(void *uaddr, uint32_t *ulen, uint32_t ip, uint16_t port)       // sockaddr out, length in/out
{
    if (!uaddr) return 0;
    if (!ulen || !uok_r(ulen, 4) || !uok_w(ulen, 4)) return -EFAULT;
    struct sockaddr_in a;
    nzero(&a, sizeof a);
    a.family = AF_INET;
    a.port = htons(port);
    put_ip(a.addr, ip);
    uint32_t n = *ulen < sizeof a ? *ulen : (uint32_t)sizeof a;
    if (!uok_w(uaddr, n)) return -EFAULT;
    ncopy(uaddr, &a, n);
    *ulen = sizeof a;                                        // the real size, as POSIX asks
    return 0;
}

/* ---- the syscalls ---- */

int sys_socket(int domain, int type, int proto)
{
    int base = type & 0xF, flags = type & ~0xF;
    struct socket *s;
    if (domain == AF_UNIX) {
        if ((base != SOCK_STREAM && base != SOCK_DGRAM && base != 5) || proto != 0) {
            print("[%s: unix socket type %X proto %d refused]\n", current->name, (uint32_t)type, proto);
            return -EPROTONOSUPPORT;                       // DGRAM and SEQPACKET are served as streams
        }
        struct socket *us = unix_socket_new();
        if (!us) return -ENOMEM;
        struct file *uf = file_alloc(F_SOCKET);
        if (!uf) { sock_destroy(us); return -ENOMEM; }
        uf->ops = &sock_ops; uf->priv = us; uf->flags = 2 | (flags & O_NONBLOCK);
        int ufd = fd_alloc(uf, 0, (flags & O_CLOEXEC) != 0);
        if (ufd < 0) file_put(uf);
        return ufd;
    }
    if (domain == AF_NETLINK) {
        if (proto != 0 || (base != 2 && base != 3)) return -EPROTONOSUPPORT;     // NETLINK_ROUTE only
        struct socket *ns = netlink_socket_new();
        if (!ns) return -ENOMEM;
        struct file *nf = file_alloc(F_SOCKET);
        if (!nf) { sock_destroy(ns); return -ENOMEM; }
        nf->ops = &sock_ops; nf->priv = ns; nf->flags = 2 | (flags & O_NONBLOCK);
        int nfd = fd_alloc(nf, 0, (flags & O_CLOEXEC) != 0);
        if (nfd < 0) file_put(nf);
        return nfd;
    }
    if (base == SOCK_DGRAM)       { if (proto != 0 && proto != 17) return -EPROTONOSUPPORT; s = udp_socket_new(); }
    else if (base == SOCK_STREAM) { if (proto != 0 && proto != 6)  return -EPROTONOSUPPORT; s = tcp_socket_new(); }
    else return -EPROTONOSUPPORT;
    if (!s) return -ENOMEM;

    struct file *f = file_alloc(F_SOCKET);
    if (!f) { sock_destroy(s); return -ENOMEM; }
    f->ops = &sock_ops;
    f->priv = s;
    f->flags = 2 | (flags & O_NONBLOCK);
    int fd = fd_alloc(f, 0, (flags & O_CLOEXEC) != 0);
    if (fd < 0) file_put(f);
    return fd;
}

static int sys_bind(int fd, const void *uaddr, uint32_t len)
{
    int err; uint32_t ip; uint16_t port;
    struct socket *s = get_sock(fd, 0, &err);
    if (!s) return err;
    if (s->kind == 4) {
        if (len < 12) return -EINVAL;
        if (!uok_r(uaddr, 12)) return -EFAULT;
        return netlink_bind(s, ((const uint32_t *)uaddr)[1]);
    }
    if (s->kind == 3) {
        char path[110]; uint32_t pl; int abs;
        if ((err = get_unix_addr(uaddr, len, path, &pl, &abs)) < 0) return err;
        if (abs) return unix_bind_abstract(s, path, pl);
        if (pl == 0) return -ENOENT;
        struct inode *dir, *node = 0;
        char name[256];
        if ((err = resolve_parent_k(AT_FDCWD, path, &dir, name)) < 0) return err;
        err = (dir->ops && dir->ops->create) ? dir->ops->create(dir, name, S_IFSOCK | (0777 & ~current->umask), &node) : -EROFS;
        iput(dir);
        if (err == -EEXIST) return -EADDRINUSE;
        if (err < 0) return err;
        err = unix_bind_fs(s, node->sb, node->ino, path);
        iput(node);
        return err;
    }
    if ((err = get_addr(uaddr, len, &ip, &port)) < 0) return err;
    if (ip != 0 && ip != netcfg.ip) return -EADDRNOTAVAIL;
    return s->kind == 2 ? tcp_bind(s, ip, port) : udp_bind(s, ip, port);
}

static int sys_connect(int fd, const void *uaddr, uint32_t len)
{
    int err; uint32_t ip; uint16_t port;
    struct file *f;
    struct socket *s = get_sock(fd, &f, &err);
    if (!s) return err;
    if (s->kind == 2) {
        if ((err = get_addr(uaddr, len, &ip, &port)) < 0) return err;
        return tcp_connect(s, ip, port, (f->flags & O_NONBLOCK) != 0);
    }
    if (s->kind == 3) {
        char path[110]; uint32_t pl; int abs;
        int nb = (f->flags & O_NONBLOCK) != 0;
        if ((err = get_unix_addr(uaddr, len, path, &pl, &abs)) < 0) return err;
        if (abs) return unix_connect_abstract(s, path, pl, nb);
        struct inode *in;
        if ((err = resolve_k(AT_FDCWD, path, 1, &in, 0)) < 0) return err;
        if (!S_ISSOCK(in->mode)) { iput(in); return -ECONNREFUSED; }
        const struct superblock *sb = in->sb;
        uint32_t ino = in->ino;
        iput(in);
        return unix_connect_fs(s, sb, ino, nb);
    }
    if (s->kind == 4) return 0;
    if (len >= 2 && uok_r(uaddr, 2) && *(const uint16_t *)uaddr == 0) { s->connected = 0; s->raddr = 0; s->rport = 0; return 0; }
    if ((err = get_addr(uaddr, len, &ip, &port)) < 0) return err;
    if (s->lport == 0 && (err = udp_bind(s, 0, 0)) < 0) return err;
    s->raddr = ip; s->rport = port; s->connected = 1;
    return 0;
}

static int sys_sendto(int fd, const void *buf, uint32_t len, uint32_t flags, const void *uaddr, uint32_t alen)
{
    int err; uint32_t ip; uint16_t port;
    struct file *f;
    struct socket *s = get_sock(fd, &f, &err);
    if (!s) return err;
    if (!uok_r(buf, len)) return -EFAULT;
    if (s->kind == 4) return netlink_send(s, buf, len);
    if (is_stream(s)) return stream_send(s, buf, len, (f->flags & O_NONBLOCK) || (flags & MSG_DONTWAIT), (flags & MSG_NOSIGNAL) != 0);
    if (uaddr) { if ((err = get_addr(uaddr, alen, &ip, &port)) < 0) return err; }
    else if (s->connected) { ip = s->raddr; port = s->rport; }
    else return -EDESTADDRREQ;
    return udp_sendto(s, ip, port, buf, len);
}

static int sys_recvfrom(int fd, void *buf, uint32_t len, uint32_t flags, void *uaddr, uint32_t *ualen)
{
    int err; struct file *f;
    struct socket *s = get_sock(fd, &f, &err);
    if (!s) return err;
    if (!uok_w(buf, len)) return -EFAULT;
    int nb = (f->flags & O_NONBLOCK) || (flags & MSG_DONTWAIT);
    uint32_t src = 0; uint16_t sport = 0;
    int r;
    if (s->kind == 2) { uint32_t la; uint16_t lp; r = tcp_recv(s, buf, len, nb); tcp_addrs(s, &la, &lp, &src, &sport); }
    if (s->kind == 4) {
        r = netlink_recv(s, buf, len);
        if (r >= 0 && uaddr && ualen && uok_w(ualen, 4) && *ualen >= 12 && uok_w(uaddr, 12)) {
            uint32_t sa[3] = { AF_NETLINK, 0, 0 };           // family, kernel pid 0, no groups
            ncopy(uaddr, sa, 12); *ualen = 12;
        }
        return r;
    }
    else if (s->kind == 3) { r = unix_recv(s, buf, len, nb); if (r >= 0 && uaddr && ualen) put_unix_name(uaddr, ualen, s, 1); return r; }
    else r = udp_recv(s, buf, len, &src, &sport, nb);
    if (r >= 0 && (err = put_addr(uaddr, ualen, src, sport)) < 0) return err;
    return r;
}

static int sys_socketpair(int domain, int type, int proto, int *usv)
{
    int base = type & 0xF, flags = type & ~0xF;
    if (domain != AF_UNIX) return -EAFNOSUPPORT;
     if (domain != AF_UNIX) return -EAFNOSUPPORT;
    if ((base != SOCK_STREAM && base != SOCK_DGRAM && base != 5) || proto != 0) return -EPROTONOSUPPORT;
    if (!uok_w(usv, 8)) return -EFAULT;

    struct socket *a, *b;
    int r = unix_pair(&a, &b);
    if (r < 0) return r;
    struct file *fa = file_alloc(F_SOCKET), *fb = file_alloc(F_SOCKET);
    if (!fa || !fb) {
        if (fa) { fa->ops = &sock_ops; fa->priv = a; file_put(fa); } else sock_destroy(a);
        if (fb) { fb->ops = &sock_ops; fb->priv = b; file_put(fb); } else sock_destroy(b);
        return -ENOMEM;
    }
    fa->ops = fb->ops = &sock_ops;
    fa->priv = a; fb->priv = b;
    fa->flags = fb->flags = 2 | (flags & O_NONBLOCK);
    int cl = (flags & O_CLOEXEC) != 0;
    int x = fd_alloc(fa, 0, cl);
    if (x < 0) { file_put(fa); file_put(fb); return x; }
    int y = fd_alloc(fb, 0, cl);
    if (y < 0) { current->files->fds[x] = 0; CLOEXEC_CLR(current, x); file_put(fa); file_put(fb); return y; }
    usv[0] = x; usv[1] = y;
    return 0;
}

static int sys_accept4(int fd, void *uaddr, uint32_t *ualen, uint32_t flags)
{
    int err; struct file *f;
    struct socket *s = get_sock(fd, &f, &err);
    if (!s) return err;
    if (s->kind != 3) return -EOPNOTSUPP;
    struct socket *ns = unix_accept(s, (f->flags & O_NONBLOCK) != 0, &err);
    if (!ns) return err;

    struct file *nf = file_alloc(F_SOCKET);
    if (!nf) { sock_destroy(ns); return -ENOMEM; }
    nf->ops = &sock_ops; nf->priv = ns; nf->flags = 2 | (flags & O_NONBLOCK);
    int nfd = fd_alloc(nf, 0, (flags & O_CLOEXEC) != 0);
    if (nfd < 0) { file_put(nf); return nfd; }
    put_unix_name(uaddr, ualen, ns, 1);                              // the client is unnamed: just the family
    return nfd;
}

static int sys_listen(int fd, int backlog)
{
    int err;
    struct socket *s = get_sock(fd, 0, &err);
    if (!s) return err;
    return s->kind == 3 ? unix_listen(s, backlog) : -EOPNOTSUPP;
}

static int sys_getsockname(int fd, void *uaddr, uint32_t *ualen)
{
    int err; uint32_t la, ra; uint16_t lp, rp;
    struct socket *s = get_sock(fd, 0, &err);
    if (!s) return err;
        if (s->kind == 4) {
        if (!uaddr) return 0;
        if (!ualen || !uok_w(ualen, 4) || !uok_r(ualen, 4) || !uok_w(uaddr, 12)) return -EFAULT;
        uint32_t sa[3] = { AF_NETLINK, netlink_pid(s), 0 };
        uint32_t n = *ualen < 12 ? *ualen : 12;
        ncopy(uaddr, sa, n); *ualen = 12;
        return 0;
    }
    if (s->kind == 3) return put_unix_name(uaddr, ualen, s, 0);
    if (s->kind == 2) { tcp_addrs(s, &la, &lp, &ra, &rp); return put_addr(uaddr, ualen, lp ? la : 0, lp); }
    return put_addr(uaddr, ualen, s->lport ? (s->laddr ? s->laddr : netcfg.ip) : 0, s->lport);
}

static int sys_getpeername(int fd, void *uaddr, uint32_t *ualen)
{
    int err; uint32_t la, ra; uint16_t lp, rp;
    struct socket *s = get_sock(fd, 0, &err);
    if (!s) return err;
    if (s->kind == 3) { if (!unix_connected(s)) return -ENOTCONN; return put_unix_name(uaddr, ualen, s, 1); }
    if (s->kind == 2) { tcp_addrs(s, &la, &lp, &ra, &rp); if (!ra) return -ENOTCONN; return put_addr(uaddr, ualen, ra, rp); }
    if (!s->connected) return -ENOTCONN;
    return put_addr(uaddr, ualen, s->raddr, s->rport);
}

static int sys_setsockopt(int fd, int level, int opt, const void *val, uint32_t len)
{
    (void)level; (void)opt; (void)val; (void)len;
    int err;
    return get_sock(fd, 0, &err) ? 0 : err;                  // options are accepted and ignored (SO_REUSEADDR, SO_BROADCAST, timeouts...)
}

static int sys_getsockopt(int fd, int level, int opt, void *val, uint32_t *ulen)
{
    int err, v;
    struct socket *s = get_sock(fd, 0, &err);
    if (!s) return err;
    if (level == SOL_SOCKET && opt == SO_PEERCRED && s->kind == 3) {
        if (!ulen || !uok_r(ulen, 4) || !uok_w(ulen, 4) || *ulen < 12 || !uok_w(val, 12)) return -EFAULT;
        uint32_t pid = 0;
        unix_peer_pid(s, &pid);
        uint32_t *cr = val;
        cr[0] = pid; cr[1] = 0; cr[2] = 0;                          // struct ucred: pid, uid, gid (everyone is root)
        *ulen = 12;
        return 0;
    }
    if (!ulen || !uok_r(ulen, 4) || !uok_w(ulen, 4) || *ulen < 4 || !uok_w(val, 4)) return -EFAULT;
    if (level == SOL_TCP) v = 0;                                          // TCP_NODELAY and friends: report "off"
    else if (level != SOL_SOCKET) return -ENOPROTOOPT;
    else switch (opt) {
    case SO_ERROR:  v = s->kind == 2 ? tcp_take_error(s) : 0; break;      // the result of a non-blocking connect()
    case SO_TYPE:      v = s->kind == 1 ? SOCK_DGRAM : SOCK_STREAM; break;
    case SO_ACCEPTCONN: v = s->kind == 3 ? unix_is_listening(s) : 0; break;
    case SO_SNDBUF: case SO_RCVBUF: v = 65536; break;
    default: return -ENOPROTOOPT;
    }
    *(int *)val = v;
    *ulen = 4;
    return 0;
}

static int sys_shutdown(int fd, int how)
{
    int err;
    struct socket *s = get_sock(fd, 0, &err);
    if (!s) return err;
    if (s->kind == 2 && (how == 1 || how == 2)) return tcp_shutdown_wr(s);   // SHUT_WR / SHUT_RDWR send our FIN
    if (s->kind == 3) return unix_shutdown(s, how == 0 ? 0 : how == 1 ? 1 : 2);
    return 0;
}

static int load_msg(const void *umsg, struct msghdr32 *m)
{
    if (!uok_r(umsg, sizeof *m)) return -EFAULT;
    ncopy(m, umsg, sizeof *m);
    if (m->iovlen > MAX_IOV) return -EMSGSIZE;
    if (m->iovlen && !uok_r((void *)m->iov, m->iovlen * sizeof(struct kiovec))) return -EFAULT;
    return 0;
}

static int sys_sendmsg(int fd, const void *umsg, uint32_t flags)
{
    (void)flags;
    struct msghdr32 m;
    struct file *f;
    int err; uint32_t ip; uint16_t port;
    struct socket *s = get_sock(fd, &f, &err);
    if (!s) return err;
    if (s->kind == 4) return -EOPNOTSUPP;
    if ((err = load_msg(umsg, &m)) < 0) return err;
    if (is_stream(s)) {
        const struct kiovec *iv = (const struct kiovec *)m.iov;
        int total = 0;
        for (uint32_t i = 0; i < m.iovlen; i++) {
            if (!uok_r((void *)iv[i].base, iv[i].len)) return total ? total : -EFAULT;
            int r = stream_send(s, (void *)iv[i].base, iv[i].len, (f->flags & O_NONBLOCK) != 0, (flags & MSG_NOSIGNAL) != 0);
            if (r < 0) return total ? total : r;
            total += r;
            if ((uint32_t)r < iv[i].len) break;
        }
        return total;
    }

    uint8_t buf[1472];                                       // gather the iovecs into one datagram
    uint32_t total = 0;
    const struct kiovec *iov = (const struct kiovec *)m.iov;
    for (uint32_t i = 0; i < m.iovlen; i++) {
        if (iov[i].len > sizeof buf - total) return -EMSGSIZE;
        if (!uok_r((void *)iov[i].base, iov[i].len)) return -EFAULT;
        ncopy(buf + total, (void *)iov[i].base, iov[i].len);
        total += iov[i].len;
    }
    if (m.name) { if ((err = get_addr((void *)m.name, m.namelen, &ip, &port)) < 0) return err; }
    else if (s->connected) { ip = s->raddr; port = s->rport; }
    else return -EDESTADDRREQ;
    return udp_sendto(s, ip, port, buf, total);
}

static int sys_recvmsg(int fd, void *umsg, uint32_t flags)
{
    struct msghdr32 m;
    struct file *f;
    int err;
    struct socket *s = get_sock(fd, &f, &err);
    if (!s) return err;    if (flags & MSG_ERRQUEUE) return -EAGAIN;                // musl asks for queued ICMP errors: there are none
    if (s->kind == 4) return -EOPNOTSUPP;
    if ((err = load_msg(umsg, &m)) < 0) return err;
    if (!uok_w(umsg, sizeof m)) return -EFAULT;

    const struct kiovec *iov = (const struct kiovec *)m.iov;
    uint32_t cap = 0;
    for (uint32_t i = 0; i < m.iovlen; i++) {
        if (!uok_w((void *)iov[i].base, iov[i].len)) return -EFAULT;
        cap += iov[i].len;
    }
    if (m.name && m.namelen && !uok_w((void *)m.name, m.namelen < 16 ? m.namelen : 16)) return -EFAULT;

    if (is_stream(s)) {
        int total = 0;
        for (uint32_t i = 0; i < m.iovlen; i++) {
            int r = stream_recv(s, (void *)iov[i].base, iov[i].len, total > 0 || (f->flags & O_NONBLOCK) || (flags & MSG_DONTWAIT));
            if (r < 0) return total ? total : r;
            total += r;
            if (r == 0 || (uint32_t)r < iov[i].len) break;
        }
        uint32_t *um = umsg;
        um[1] = 0; um[5] = 0; um[6] = 0;
        return total;
    }

    uint8_t buf[1472];                                       // big enough for any datagram we can receive
    uint32_t src = 0;
    uint16_t sport = 0;
    int n = udp_recv(s, buf, sizeof buf, &src, &sport, (f->flags & O_NONBLOCK) || (flags & MSG_DONTWAIT));
    if (n < 0) return n;

    uint32_t done = 0;                                       // scatter into the iovecs
    for (uint32_t i = 0; i < m.iovlen && done < (uint32_t)n; i++) {
        uint32_t c = iov[i].len < (uint32_t)n - done ? iov[i].len : (uint32_t)n - done;
        ncopy((void *)iov[i].base, buf + done, c);
        done += c;
    }

    if (m.name) {                                            // who sent it
        struct sockaddr_in a;
        nzero(&a, sizeof a);
        a.family = AF_INET;
        a.port = htons(sport);
        put_ip(a.addr, src);
        ncopy((void *)m.name, &a, m.namelen < 16 ? m.namelen : 16);
    }
    uint32_t *um = umsg;
    um[1] = m.name ? 16 : 0;                                 // msg_namelen
    um[5] = 0;                                               // msg_controllen: no ancillary data
    um[6] = ((uint32_t)n > cap) ? MSG_TRUNC : 0;             // msg_flags
    return (int)done;
}

/* i386 has a single multiplexed entry point as well as the direct syscalls; musl may use either. */
int sys_socketcall(uint32_t call, const uint32_t *uargs)
{
    static const uint8_t nargs[21] = { 0, 3, 3, 3, 2, 3, 3, 3, 4, 4, 4, 6, 6, 2, 5, 5, 3, 3, 4, 5, 4 };
    uint32_t a[6] = { 0, 0, 0, 0, 0, 0 };
    if (call < 1 || call > 20) return -EINVAL;
    if (!uok_r(uargs, nargs[call] * 4)) return -EFAULT;
    for (uint32_t i = 0; i < nargs[call]; i++) a[i] = uargs[i];

    switch (call) {
    case 1:  return sys_socket((int)a[0], (int)a[1], (int)a[2]);
    case 2:  return sys_bind((int)a[0], (const void *)a[1], a[2]);
    case 3:  return sys_connect((int)a[0], (const void *)a[1], a[2]);
    case 4:  return sys_listen((int)a[0], (int)a[1]);
    case 5:  return sys_accept4((int)a[0], (void *)a[1], (uint32_t *)a[2], 0);
    case 8:  return sys_socketpair((int)a[0], (int)a[1], (int)a[2], (int *)a[3]);
    case 18: return sys_accept4((int)a[0], (void *)a[1], (uint32_t *)a[2], a[3]);
    case 6:  return sys_getsockname((int)a[0], (void *)a[1], (uint32_t *)a[2]);
    case 7:  return sys_getpeername((int)a[0], (void *)a[1], (uint32_t *)a[2]);
    case 9:  return sys_sendto((int)a[0], (const void *)a[1], a[2], a[3], 0, 0);               // send
    case 10: return sys_recvfrom((int)a[0], (void *)a[1], a[2], a[3], 0, 0);                   // recv
    case 11: return sys_sendto((int)a[0], (const void *)a[1], a[2], a[3], (const void *)a[4], a[5]);
    case 12: return sys_recvfrom((int)a[0], (void *)a[1], a[2], a[3], (void *)a[4], (uint32_t *)a[5]);
    case 13: return sys_shutdown((int)a[0], (int)a[1]);
    case 14: return sys_setsockopt((int)a[0], (int)a[1], (int)a[2], (const void *)a[3], a[4]);
    case 15: return sys_getsockopt((int)a[0], (int)a[1], (int)a[2], (void *)a[3], (uint32_t *)a[4]);
    case 16: return sys_sendmsg((int)a[0], (struct k_msghdr *)a[1], a[2]);
    case 17: return sys_recvmsg((int)a[0], (struct k_msghdr *)a[1], a[2]);                         // socketpair
    default: return -ENOSYS;                                 // sendmsg/recvmsg and the mmsg calls: later
    }
}

// the direct i386 syscalls, called from the dispatcher
int sock_direct(uint32_t nr, uint32_t a, uint32_t b, uint32_t c, uint32_t d, uint32_t e, uint32_t f)
{
    switch (nr) {
    case 360: return sys_socketpair((int)a, (int)b, (int)c, (int *)d);
    case 363: return sys_listen((int)a, (int)b);
    case 364: return sys_accept4((int)a, (void *)b, (uint32_t *)c, d);
    case 359: return sys_socket((int)a, (int)b, (int)c);
    case 361: return sys_bind((int)a, (const void *)b, c);
    case 362: return sys_connect((int)a, (const void *)b, c);
    case 365: return sys_getsockopt((int)a, (int)b, (int)c, (void *)d, (uint32_t *)e);
    case 366: return sys_setsockopt((int)a, (int)b, (int)c, (const void *)d, e);
    case 367: return sys_getsockname((int)a, (void *)b, (uint32_t *)c);
    case 368: return sys_getpeername((int)a, (void *)b, (uint32_t *)c);
    case 369: return sys_sendto((int)a, (const void *)b, c, d, (const void *)e, f);
    case 371: return sys_recvfrom((int)a, (void *)b, c, d, (void *)e, (uint32_t *)f);
    case 373: return sys_shutdown((int)a, (int)b);
    case 370: return sys_sendmsg((int)a, (void *)b, (int)c);
    case 372: return sys_recvmsg((int)a, (void *)b, (int)c);
    default:  return -ENOSYS;
    }
}