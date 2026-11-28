#include "net/sock.h"
#include "net/net.h"
#include "userspace/proc.h"
#include "mem/kheap.h"
#include "term/term.h"
#include "kabi.h"

struct udp_hdr { uint16_t sport, dport, len, csum; } __attribute__((packed));

static struct socket *socks;                                 // bound sockets
static uint16_t next_port = 49152;
static struct socket *port_owner(uint16_t port)
{
    for (struct socket *s = socks; s; s = s->next) if (s->lport == port) return s;
    return 0;
}

struct socket *udp_socket_new(void)
{
    struct socket *s = kzalloc(sizeof *s);
    if (!s) return 0;
    s->kind = 1;
    s->q = kzalloc(sizeof(struct dgram) * SOCK_RXQ);        // TCP sockets don't pay for this
    if (!s->q) { kfree(s); return 0; }
    return s;
}

int udp_bind(struct socket *s, uint32_t addr, uint16_t port)
{
    if (s->lport) return -EINVAL;                            // already bound
    if (port == 0) {
        int i;
        for (i = 0; i < 16384; i++) {
            uint16_t p = next_port;
            next_port = next_port == 65535 ? 49152 : next_port + 1;
            if (!port_owner(p)) { port = p; break; }
        }
        if (i == 16384) return -EADDRINUSE;
    } else if (port_owner(port)) {
        return -EADDRINUSE;
    }
    s->lport = port;
    s->laddr = addr;
    s->next = socks;
    socks = s;
    return 0;
}

void udp_close(struct socket *s)
{
    for (struct socket **pp = &socks; *pp; pp = &(*pp)->next)
        if (*pp == s) { *pp = s->next; break; }
    kfree(s->q);
    kfree(s);
}

static uint16_t udp_csum(uint32_t src, uint32_t dst, const uint8_t *udp, uint32_t len)
{
    uint8_t buf[12 + 1480];                                  // IPv4 pseudo-header, then the UDP datagram
    put_ip(buf, src);
    put_ip(buf + 4, dst);
    buf[8] = 0; buf[9] = 17;
    buf[10] = (uint8_t)(len >> 8); buf[11] = (uint8_t)len;
    ncopy(buf + 12, udp, len);
    return net_checksum(buf, 12 + len);
}

int udp_sendto(struct socket *s, uint32_t dst, uint16_t dport, const void *data, uint32_t len)
{
    struct netdev *d = net_default();
    uint8_t pkt[8 + 1472];
    if (!d) return -ENETUNREACH;
    if (len > 1472) return -EMSGSIZE;
    if (s->lport == 0) { int r = udp_bind(s, 0, 0); if (r < 0) return r; }

    struct udp_hdr *h = (struct udp_hdr *)pkt;
    h->sport = htons(s->lport);
    h->dport = htons(dport);
    h->len = htons(8 + len);
    h->csum = 0;
    ncopy(pkt + 8, data, len);
    uint16_t c = udp_csum(netcfg.ip, dst, pkt, 8 + len);
    h->csum = c ? c : 0xFFFF;                                // 0 on the wire means "no checksum"
    int r = ip_output(d, dst, 0, 17, pkt, 8 + len);
    return r < 0 ? r : (int)len;
}

void udp_input(struct netdev *d, uint32_t src, uint32_t dst, const uint8_t *p, uint32_t len)
{
    (void)d;
    if (len < sizeof(struct udp_hdr)) return;
    const struct udp_hdr *h = (const struct udp_hdr *)p;
    uint32_t ulen = ntohs(h->len);
    if (ulen < 8 || ulen > len) return;
    if (h->csum) {
    uint16_t result = udp_csum(src, dst, p, ulen);

    if (result != 0) {
        print("UDP: invalid checksum: %x\n", result);
        return;
    }
}

    uint16_t dport = ntohs(h->dport), sport = ntohs(h->sport);
    for (struct socket *s = socks; s; s = s->next) {
        if (s->lport != dport) continue;
        if (s->laddr && s->laddr != dst && dst != 0xFFFFFFFFu) continue;
        if (s->connected && (s->raddr != src || s->rport != sport)) continue;
        if (s->qcount < SOCK_RXQ) {                          // a full queue drops the datagram, like a real UDP socket
            struct dgram *q = &s->q[(s->qhead + s->qcount) % SOCK_RXQ];
            q->src_ip = src;
            q->src_port = sport;
            q->len = (uint16_t)(ulen - 8);
            ncopy(q->data, p + 8, ulen - 8);
            s->qcount++;
            proc_wakeup(s);                                  // a blocked recv() continues
        }
        return;
    }
}

int udp_recv(struct socket *s, void *buf, uint32_t n, uint32_t *src, uint16_t *sport, int nonblock)
{
    for (;;) {
        if (s->qcount) {
            struct dgram *q = &s->q[s->qhead];
            uint32_t c = q->len < n ? q->len : n;            // a datagram longer than the buffer is truncated
            ncopy(buf, q->data, c);
            if (src) *src = q->src_ip;
            if (sport) *sport = q->src_port;
            s->qhead = (s->qhead + 1) % SOCK_RXQ;
            s->qcount--;
            return (int)c;
        }
        if (nonblock) return -EAGAIN;
        proc_sleep_on(s);
        if (signal_pending(current)) return -ERESTARTSYS;
    }
}

int udp_recv_wait(struct socket *s, void *buf, uint32_t n, uint32_t *src, uint16_t *sport, uint32_t waits)
{
    struct netdev *d = net_default();
    for (uint32_t w = 0; w < waits; w++) {
        if (s->qcount) return udp_recv(s, buf, n, src, sport, 1);
        net_wait(d);                                         // sleeps a tick, or polls the card before the scheduler runs
    }
    return s->qcount ? udp_recv(s, buf, n, src, sport, 1) : -ETIMEDOUT;
}