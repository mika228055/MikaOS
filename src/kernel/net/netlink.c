#include "net/sock.h"
#include "mem/kheap.h"
#include "kabi.h"
#include "userspace/proc.h"

struct nlsock { struct socket s; uint32_t pid; uint32_t q[4][12]; uint8_t ql[4], head, count; };
#define NL(s) ((struct nlsock *)(s))

#define NLMSG_ERROR 2
#define NLMSG_DONE  3

struct socket *netlink_socket_new(void)
{
    struct nlsock *n = kzalloc(sizeof *n);
    if (!n) return 0;
    n->s.kind = 4;
    return &n->s;
}

int netlink_bind(struct socket *s, uint32_t pid)
{
    NL(s)->pid = pid ? pid : (uint32_t)current->tgid;
    return 0;
}
uint32_t netlink_pid(struct socket *s) { return NL(s)->pid; }
uint32_t netlink_poll(struct socket *s) { return POLLOUT | (NL(s)->count ? POLLIN : 0); }

static void reply(struct nlsock *n, const uint32_t *req, int type, int32_t err)
{
    if (n->count == 4) return;                               // nobody is reading: drop
    uint8_t slot = (uint8_t)((n->head + n->count) & 3);
    uint32_t *m = n->q[slot];
    for (int i = 0; i < 12; i++) m[i] = 0;
    m[0] = type == NLMSG_ERROR ? 36 : 20;                    // header (16) + error (4) [+ the request's header (16)]
    m[1] = (uint32_t)type;                                   // flags 0
    m[2] = req[2]; m[3] = req[3];                            // echo seq and pid
    m[4] = (uint32_t)err;
    if (type == NLMSG_ERROR) for (int i = 0; i < 4; i++) m[5 + i] = req[i];
    n->ql[slot] = (uint8_t)m[0];
    n->count++;
}

int netlink_send(struct socket *s, const void *buf, uint32_t n)
{
    struct nlsock *nl = NL(s);
    const uint8_t *p = buf;
    uint32_t off = 0;
    while (n - off >= 16) {
        uint32_t h[4];
        for (int i = 0; i < 4; i++) {
            const uint8_t *q = p + off + 4 * i;
            h[i] = q[0] | (uint32_t)q[1] << 8 | (uint32_t)q[2] << 16 | (uint32_t)q[3] << 24;
        }
        uint32_t len = h[0], type = h[1] & 0xFFFF, flags = h[1] >> 16;
        if (len < 16 || len > n - off) break;
        if (type >= 16) {
            switch (type) {
            case 16: case 17: case 19: case 20: case 21: case 24: case 25:      // NEW/DEL/SET link, addr, route: accepted, nothing to change
                if (flags & 4) reply(nl, h, NLMSG_ERROR, 0);                     // NLM_F_ACK
                break;
            case 18: case 22: case 26:                                           // GETLINK/ADDR/ROUTE
                if ((flags & 0x300) == 0x300) reply(nl, h, NLMSG_DONE, 0);       // a dump: an empty list
                else                          reply(nl, h, NLMSG_ERROR, -19);    // ENODEV
                break;
            default:
                reply(nl, h, NLMSG_ERROR, -95);                                  // EOPNOTSUPP
            }
        }
        off += (len + 3) & ~3u;
    }
    return (int)n;
}

int netlink_recv(struct socket *s, void *buf, uint32_t n)
{
    struct nlsock *nl = NL(s);
    if (!nl->count) return -11;                              // EAGAIN: replies are queued during send, so waiting would never end
    uint8_t slot = nl->head & 3;
    uint32_t len = nl->ql[slot];
    if (len > n) len = n;
    const uint8_t *src = (const uint8_t *)nl->q[slot];
    uint8_t *dst = buf;
    for (uint32_t i = 0; i < len; i++) dst[i] = src[i];
    nl->head = (uint8_t)((nl->head + 1) & 3);
    nl->count--;
    return (int)len;
}