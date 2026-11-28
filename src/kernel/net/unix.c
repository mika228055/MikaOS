#include "net/sock.h"
#include "net/net.h"
#include "fs/vfs.h"
#include "userspace/proc.h"
#include "mem/kheap.h"
#include "kabi.h"

#define UBUF     32768
#define UBACKLOG 32

enum { U_NEW, U_LISTEN, U_CONNECTED };

struct usock {
    int state;
    struct socket *owner;                   // the file-level socket: also the wait channel. NULL until accept() attaches one
    struct usock *peer;                     // the other end, or NULL after it closed
    int peer_closed, rd_eof, we_shut_wr;
    uint8_t *rbuf;                          // bytes sent to US by the peer
    uint32_t rhead, rlen;
    struct usock *backlog[UBACKLOG];        // listeners: connected, not yet accepted
    int nback, max_back;
    int bound, abstract;
    const struct superblock *bsb;           // the socket file's identity (filesystem names)
    uint32_t bino;
    char name[108];
    uint32_t namelen;
    uint32_t pid;                           // creator, for SO_PEERCRED
    struct usock *next;                     // in the list of bound sockets
};

static struct usock *bound_list;

static void wake(struct usock *u) { if (u && u->owner) proc_wakeup(u->owner); }

static struct usock *usock_new(void)
{
    struct usock *u = kzalloc(sizeof *u);
    if (!u) return 0;
    u->rbuf = kmalloc(UBUF);
    if (!u->rbuf) { kfree(u); return 0; }
    u->pid = current ? (uint32_t)current->pid : 0;
    return u;
}

static void usock_free(struct usock *u) { kfree(u->rbuf); kfree(u); }

struct socket *unix_socket_new(void)
{
    struct socket *s = kzalloc(sizeof *s);
    if (!s) return 0;
    s->kind = 3;
    s->un = usock_new();
    if (!s->un) { kfree(s); return 0; }
    s->un->owner = s;
    return s;
}

/* ---------- names ---------- */

static void add_bound(struct usock *u) { u->bound = 1; u->next = bound_list; bound_list = u; }

int unix_bind_fs(struct socket *s, const struct superblock *sb, uint32_t ino, const char *path)
{
    struct usock *u = s->un;
    if (u->bound) return -EINVAL;
    uint32_t l = 0;
    while (path[l] && l < 107) l++;
    u->abstract = 0;
    u->bsb = sb;
    u->bino = ino;
    ncopy(u->name, path, l);
    u->namelen = l;
    add_bound(u);
    return 0;
}

int unix_bind_abstract(struct socket *s, const char *name, uint32_t len)
{
    struct usock *u = s->un;
    if (u->bound) return -EINVAL;
    if (len == 0 || len > 107) return -EINVAL;
    for (struct usock *b = bound_list; b; b = b->next)
        if (b->abstract && b->namelen == len && nmemeq(b->name, name, len)) return -EADDRINUSE;
    u->abstract = 1;
    ncopy(u->name, name, len);
    u->namelen = len;
    add_bound(u);
    return 0;
}

int unix_listen(struct socket *s, int backlog)
{
    struct usock *u = s->un;
    if (!u->bound || u->state == U_CONNECTED) return -EINVAL;
    u->state = U_LISTEN;
    u->max_back = backlog < 1 ? 1 : backlog > UBACKLOG ? UBACKLOG : backlog;
    return 0;
}

static struct usock *find_listener_fs(const struct superblock *sb, uint32_t ino)
{
    for (struct usock *b = bound_list; b; b = b->next)
        if (!b->abstract && b->bsb == sb && b->bino == ino && b->state == U_LISTEN) return b;
    return 0;
}

static struct usock *find_listener_abs(const char *name, uint32_t len)
{
    for (struct usock *b = bound_list; b; b = b->next)
        if (b->abstract && b->state == U_LISTEN && b->namelen == len && nmemeq(b->name, name, len)) return b;
    return 0;
}

/* ---------- connecting ---------- */

static int try_connect(struct socket *c, struct usock *l)           // 0, or -EAGAIN while the backlog is full
{
    struct usock *u = c->un;
    if (u->state == U_CONNECTED) return -EISCONN;
    if (u->state == U_LISTEN)    return -EINVAL;
    if (l->nback >= l->max_back) return -EAGAIN;

    struct usock *s = usock_new();                                  // the server's end: lives in the backlog until accept()
    if (!s) return -ENOMEM;
    s->state = U_CONNECTED;
    s->pid = l->pid;                                                // what the client sees through SO_PEERCRED
    s->peer = u;
    u->peer = s;
    u->state = U_CONNECTED;
    l->backlog[l->nback++] = s;
    wake(l);                                                        // accept() or poll() on the listener
    return 0;
}

int unix_connect_fs(struct socket *c, const struct superblock *sb, uint32_t ino, int nonblock)
{
    for (;;) {
        struct usock *l = find_listener_fs(sb, ino);
        if (!l) return -ECONNREFUSED;
        void *chan = l->owner;
        int r = try_connect(c, l);
        if (r != -EAGAIN) return r;
        if (nonblock) return -EAGAIN;
        proc_sleep_on(chan);                                        // woken when a slot frees up, or the listener closes
        if (signal_pending(current)) return -ERESTARTSYS;
    }
}

int unix_connect_abstract(struct socket *c, const char *name, uint32_t len, int nonblock)
{
    for (;;) {
        struct usock *l = find_listener_abs(name, len);
        if (!l) return -ECONNREFUSED;
        void *chan = l->owner;
        int r = try_connect(c, l);
        if (r != -EAGAIN) return r;
        if (nonblock) return -EAGAIN;
        proc_sleep_on(chan);
        if (signal_pending(current)) return -ERESTARTSYS;
    }
}

struct socket *unix_accept(struct socket *ls, int nonblock, int *err)
{
    struct usock *l = ls->un;
    if (l->state != U_LISTEN) { *err = -EINVAL; return 0; }
    for (;;) {
        if (l->nback) {
            struct usock *s = l->backlog[0];
            for (int i = 1; i < l->nback; i++) l->backlog[i - 1] = l->backlog[i];
            l->nback--;
            struct socket *ns = kzalloc(sizeof *ns);
            if (!ns) {
                if (s->peer) { s->peer->peer = 0; s->peer->peer_closed = 1; wake(s->peer); }
                usock_free(s);
                *err = -ENOMEM;
                return 0;
            }
            ns->kind = 3;
            ns->un = s;
            s->owner = ns;
            wake(l);                                                // a connect() blocked on a full backlog can go on now
            return ns;
        }
        if (nonblock) { *err = -EAGAIN; return 0; }
        proc_sleep_on(ls);
        if (signal_pending(current)) { *err = -ERESTARTSYS; return 0; }
    }
}

int unix_pair(struct socket **a, struct socket **b)
{
    struct socket *x = unix_socket_new(), *y = unix_socket_new();
    if (!x || !y) {
        if (x) { unix_close(x); kfree(x); }
        if (y) { unix_close(y); kfree(y); }
        return -ENOMEM;
    }
    x->un->peer = y->un;  y->un->peer = x->un;
    x->un->state = y->un->state = U_CONNECTED;
    *a = x; *b = y;
    return 0;
}

/* ---------- data ---------- */

int unix_send(struct socket *s, const void *buf, uint32_t n, int nonblock, int nosignal)
{
    struct usock *u = s->un;
    const uint8_t *in = buf;
    uint32_t done = 0;
    if (!u || u->state != U_CONNECTED) return -ENOTCONN;

    while (done < n) {
        struct usock *p = u->peer;
        if (!p || u->peer_closed || u->we_shut_wr) {
            if (!nosignal) sig_send(current, SIGPIPE);
            return done ? (int)done : -EPIPE;
        }
        uint32_t room = UBUF - p->rlen;
        if (room == 0) {
            if (nonblock) return done ? (int)done : -EAGAIN;
            proc_sleep_on(s);                                       // the reader wakes us when it drains
            if (signal_pending(current)) return done ? (int)done : -ERESTARTSYS;
            continue;
        }
        uint32_t c = n - done < room ? n - done : room;
        for (uint32_t i = 0; i < c; i++) p->rbuf[(p->rhead + p->rlen + i) % UBUF] = in[done + i];
        p->rlen += c;
        done += c;
        wake(p);
        if (nonblock) break;
    }
    return (int)done;
}

int unix_recv(struct socket *s, void *buf, uint32_t n, int nonblock)
{
    struct usock *u = s->un;
    uint8_t *out = buf;
    if (!u || u->state != U_CONNECTED) return -ENOTCONN;
    if (n == 0) return 0;

    for (;;) {
        if (u->rlen) {
            uint32_t c = n < u->rlen ? n : u->rlen;
            for (uint32_t i = 0; i < c; i++) out[i] = u->rbuf[(u->rhead + i) % UBUF];
            u->rhead = (u->rhead + c) % UBUF;
            u->rlen -= c;
            wake(u->peer);                                          // there is room again for a blocked writer
            return (int)c;
        }
        if (u->peer_closed || u->rd_eof) return 0;                  // end of stream
        if (nonblock) return -EAGAIN;
        proc_sleep_on(s);
        if (signal_pending(current)) return -ERESTARTSYS;
    }
}

int unix_shutdown(struct socket *s, int how)
{
    struct usock *u = s->un;
    if (!u || u->state != U_CONNECTED) return -ENOTCONN;
    if (how == 1 || how == 2) {
        u->we_shut_wr = 1;
        if (u->peer) { u->peer->rd_eof = 1; wake(u->peer); }        // the peer's reads end after what is buffered
    }
    if (how == 0 || how == 2) u->rd_eof = 1;
    return 0;
}

void unix_close(struct socket *s)
{
    struct usock *u = s->un;
    if (!u) return;
    s->un = 0;
    for (struct usock **pp = &bound_list; *pp; pp = &(*pp)->next)
        if (*pp == u) { *pp = u->next; break; }

    if (u->peer) { u->peer->peer = 0; u->peer->peer_closed = 1; wake(u->peer); }
    for (int i = 0; i < u->nback; i++) {                            // connections nobody ever accepted
        struct usock *b = u->backlog[i];
        if (b->peer) { b->peer->peer = 0; b->peer->peer_closed = 1; wake(b->peer); }
        usock_free(b);
    }
    proc_wakeup(s);                                                 // connectors blocked on this listener re-check and fail
    usock_free(u);
}

/* ---------- queries ---------- */

uint32_t unix_poll_mask(struct socket *s)
{
    struct usock *u = s->un;
    if (!u) return POLLHUP;
    if (u->state == U_LISTEN) return u->nback ? POLLIN : 0;
    if (u->state != U_CONNECTED) return POLLOUT | POLLHUP;
    uint32_t m = 0;
    if (u->rlen) m |= POLLIN;
    if (u->peer_closed || u->rd_eof) m |= POLLIN;                   // a read would return 0
    if (u->peer_closed && !u->rlen) m |= POLLHUP;
    if (u->peer && !u->peer_closed && !u->we_shut_wr && u->peer->rlen < UBUF) m |= POLLOUT;
    return m;
}

uint32_t unix_rcv_avail(struct socket *s) { return s->un ? s->un->rlen : 0; }
int unix_connected(struct socket *s)      { return s->un && s->un->state == U_CONNECTED; }
int unix_is_listening(struct socket *s)   { return s->un && s->un->state == U_LISTEN; }

void unix_peer_pid(struct socket *s, uint32_t *pid)
{
    *pid = (s->un && s->un->peer) ? s->un->peer->pid : (s->un ? s->un->pid : 0);
}

uint32_t unix_get_name(struct socket *s, int want_peer, char *out)    // the sun_path part; 0 = an unnamed socket
{
    struct usock *u = s->un;
    if (u && want_peer) u = u->peer;
    if (!u || !u->bound) return 0;
    if (u->abstract) { out[0] = 0; ncopy(out + 1, u->name, u->namelen); return u->namelen + 1; }
    ncopy(out, u->name, u->namelen);
    out[u->namelen] = 0;
    return u->namelen + 1;
}