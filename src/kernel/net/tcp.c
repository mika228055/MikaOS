#include "net/sock.h"
#include "net/net.h"
#include "userspace/proc.h"
#include "mem/kheap.h"
#include "kabi.h"

#define TCP_BUF    32768
#define MAX_FLIGHT 14600                                     // ten full segments
#define MSS_MAX    1460

#define TH_FIN 0x01
#define TH_SYN 0x02
#define TH_RST 0x04
#define TH_PSH 0x08
#define TH_ACK 0x10

enum { T_CLOSED, T_SYN_SENT, T_ESTABLISHED, T_FIN_WAIT1, T_FIN_WAIT2, T_CLOSING, T_TIME_WAIT, T_CLOSE_WAIT, T_LAST_ACK };

#define SEQ_LT(a, b)  ((int32_t)((a) - (b)) < 0)
#define SEQ_LEQ(a, b) ((int32_t)((a) - (b)) <= 0)

struct tcp_hdr { uint16_t sport, dport; uint32_t seq, ack; uint8_t off, flags; uint16_t wnd, csum, urg; } __attribute__((packed));
_Static_assert(sizeof(struct tcp_hdr) == 20, "tcp_hdr");

struct tcb {
    int state;
    uint32_t laddr, raddr;
    uint16_t lport, rport;
    uint8_t mac[6];                                          // next hop: resolved in process context, used from interrupts
    uint32_t iss, snd_una, snd_nxt, snd_wnd;                 // our side of the sequence space
    uint32_t irs, rcv_nxt;                                   // the peer's side
    uint16_t mss;
    uint8_t *snd, *rcv;                                      // ring buffers
    uint32_t snd_head, snd_len;                              // snd[snd_head] holds sequence snd_una; snd_len = unacknowledged + unsent bytes
    uint32_t rcv_head, rcv_len;
    int fin_pending, fin_sent, fin_rcvd;
    uint32_t timer;                                          // tick deadline, 0 = off
    int retries, err, orphan;
    struct socket *owner;                                    // wait channel; NULL once the file was closed
    struct tcb *next;
};

static struct tcb *tcbs;
static uint16_t next_port = 40000;

static void wake(struct tcb *t) { if (t->owner) proc_wakeup(t->owner); }
static uint32_t rto(const struct tcb *t) { uint32_t r = 30u << t->retries; return r > 500 ? 500 : r; }     // 300 ms, doubling, capped at 5 s
static uint32_t window(const struct tcb *t) { uint32_t w = TCP_BUF - t->rcv_len; return w > 65535 ? 65535 : w; }
static uint32_t data_flight(const struct tcb *t) { uint32_t f = t->snd_nxt - t->snd_una; return (t->fin_sent && f) ? f - 1 : f; }

static uint16_t tcp_csum(uint32_t src, uint32_t dst, const uint8_t *seg, uint32_t len)
{
    uint8_t buf[12 + 1480];
    if (len > 1480) return 1;                                // never valid
    put_ip(buf, src);
    put_ip(buf + 4, dst);
    buf[8] = 0; buf[9] = 6;
    buf[10] = (uint8_t)(len >> 8); buf[11] = (uint8_t)len;
    ncopy(buf + 12, seg, len);
    return net_checksum(buf, 12 + len);
}

static int seg_send(struct tcb *t, uint32_t seq, uint8_t flags, const uint8_t *data, uint32_t len, int syn_opt)
{
    struct netdev *d = net_default();
    uint8_t pkt[24 + MSS_MAX];
    struct tcp_hdr *h = (struct tcp_hdr *)pkt;
    uint32_t hl = syn_opt ? 24 : 20;
    if (!d) return -1;

    h->sport = htons(t->lport);
    h->dport = htons(t->rport);
    h->seq = htonl(seq);
    h->ack = (flags & TH_ACK) ? htonl(t->rcv_nxt) : 0;
    h->off = (uint8_t)((hl / 4) << 4);
    h->flags = flags;
    h->wnd = htons((uint16_t)window(t));
    h->csum = 0;
    h->urg = 0;
    if (syn_opt) { pkt[20] = 2; pkt[21] = 4; pkt[22] = MSS_MAX >> 8; pkt[23] = MSS_MAX & 0xFF; }     // MSS option
    if (len) ncopy(pkt + hl, data, len);
    h->csum = tcp_csum(t->laddr, t->raddr, pkt, hl + len);
    return ip_output(d, t->raddr, t->mac, 6, pkt, hl + len);
}

static void rst_reply(struct netdev *d, uint32_t src, uint32_t dst, const uint8_t *mac, const struct tcp_hdr *in, uint32_t dlen)
{
    uint8_t pkt[20];
    struct tcp_hdr *h = (struct tcp_hdr *)pkt;
    uint8_t fl = in->flags;
    h->sport = in->dport;
    h->dport = in->sport;
    if (fl & TH_ACK) { h->seq = in->ack; h->ack = 0; h->flags = TH_RST; }
    else {
        h->seq = 0;
        h->ack = htonl(ntohl(in->seq) + dlen + ((fl & TH_SYN) ? 1 : 0) + ((fl & TH_FIN) ? 1 : 0));
        h->flags = TH_RST | TH_ACK;
    }
    h->off = 5 << 4; h->wnd = 0; h->csum = 0; h->urg = 0;
    h->csum = tcp_csum(dst, src, pkt, 20);
    ip_output(d, src, mac, 6, pkt, 20);
}

static void tcb_free(struct tcb *t)
{
    for (struct tcb **pp = &tcbs; *pp; pp = &(*pp)->next)
        if (*pp == t) { *pp = t->next; break; }
    kfree(t->snd); kfree(t->rcv); kfree(t);
}

static struct tcb *find(uint32_t raddr, uint16_t rport, uint32_t laddr, uint16_t lport)
{
    for (struct tcb *t = tcbs; t; t = t->next)
        if (t->state != T_CLOSED && t->raddr == raddr && t->rport == rport && t->laddr == laddr && t->lport == lport) return t;
    return 0;
}

static int port_in_use(uint16_t p)
{
    for (struct tcb *t = tcbs; t; t = t->next) if (t->lport == p && t->state != T_CLOSED) return 1;
    return 0;
}

static uint16_t alloc_port(void)
{
    for (int i = 0; i < 20000; i++) {
        uint16_t p = next_port;
        next_port = next_port == 59999 ? 40000 : next_port + 1;
        if (!port_in_use(p)) return p;
    }
    return 0;
}

/* ---------- sending ---------- */

static void tcp_output(struct tcb *t)
{
    if (t->state == T_ESTABLISHED || t->state == T_CLOSE_WAIT) {
        for (;;) {
            uint32_t fl = data_flight(t), unsent = t->snd_len - fl;
            if (!unsent) break;
            uint32_t wnd = t->snd_wnd < MAX_FLIGHT ? t->snd_wnd : MAX_FLIGHT;
            uint32_t avail = wnd > fl ? wnd - fl : 0;
            if (t->snd_wnd == 0 && fl == 0) avail = 1;                     // zero window: a one-byte probe, retried by the timer
            uint32_t n = unsent < t->mss ? unsent : t->mss;
            if (n > avail) n = avail;
            if (!n) break;

            uint8_t seg[MSS_MAX];
            for (uint32_t i = 0; i < n; i++) seg[i] = t->snd[(t->snd_head + fl + i) % TCP_BUF];
            seg_send(t, t->snd_nxt, TH_ACK | TH_PSH, seg, n, 0);
            t->snd_nxt += n;
            if (!t->timer) t->timer = ticks + rto(t);
        }
        if (t->fin_pending && !t->fin_sent && t->snd_len == data_flight(t)) {   // everything is out: now the FIN
            seg_send(t, t->snd_nxt, TH_FIN | TH_ACK, 0, 0, 0);
            t->snd_nxt += 1;
            t->fin_sent = 1;
            t->state = t->state == T_ESTABLISHED ? T_FIN_WAIT1 : T_LAST_ACK;
            if (!t->timer) t->timer = ticks + rto(t);
        }
    }
}

static void enter_time_wait(struct tcb *t) { t->state = T_TIME_WAIT; t->timer = ticks + 200; wake(t); }   // 2 s: a short 2*MSL

static void fin_acked(struct tcb *t)
{
    switch (t->state) {
    case T_FIN_WAIT1: t->state = T_FIN_WAIT2; if (t->orphan) t->timer = ticks + 3000; break;   // don't wait forever for a peer that never closes
    case T_CLOSING:   enter_time_wait(t); break;
    case T_LAST_ACK:  t->state = T_CLOSED; t->timer = 0; wake(t); break;
    }
}

static void ack_input(struct tcb *t, uint32_t ack, uint32_t wnd)
{
    if (SEQ_LT(t->snd_nxt, ack)) return;                                       // acknowledges something we never sent
    if (SEQ_LT(t->snd_una, ack)) {
        uint32_t acked = ack - t->snd_una;
        int fin_part = (t->fin_sent && ack == t->snd_nxt);
        uint32_t data = acked - (fin_part ? 1 : 0);
        if (data > t->snd_len) data = t->snd_len;
        t->snd_head = (t->snd_head + data) % TCP_BUF;
        t->snd_len -= data;
        t->snd_una = ack;
        t->retries = 0;
        t->timer = (t->snd_una == t->snd_nxt) ? 0 : ticks + rto(t);
        wake(t);                                                               // send space freed: wake a blocked writer
        if (fin_part) fin_acked(t);
    }
    t->snd_wnd = wnd;
}

static void retransmit(struct tcb *t)
{
    if (++t->retries > 6) { t->err = ETIMEDOUT; t->state = T_CLOSED; t->timer = 0; wake(t); return; }
    if (t->state == T_SYN_SENT) {
        seg_send(t, t->iss, TH_SYN, 0, 0, 1);
    } else {
        t->snd_nxt = t->snd_una;                                               // go-back-N: send everything unacknowledged again
        if (t->fin_sent) {
            t->fin_sent = 0;
            if (t->state == T_FIN_WAIT1) t->state = T_ESTABLISHED;
            else if (t->state == T_LAST_ACK || t->state == T_CLOSING) t->state = T_CLOSE_WAIT;
        }
        tcp_output(t);
    }
    t->timer = ticks + rto(t);
}

void tcp_tick(void)                                                            // from the timer interrupt
{
    for (struct tcb **pp = &tcbs; *pp; ) {
        struct tcb *t = *pp;
        int due = t->timer && (int32_t)(ticks - t->timer) >= 0;
        if (due && (t->state == T_TIME_WAIT || t->state == T_FIN_WAIT2)) { t->state = T_CLOSED; t->timer = 0; wake(t); }
        else if (due) retransmit(t);
        if (t->state == T_CLOSED && t->orphan) { *pp = t->next; tcb_free(t); continue; }
        pp = &t->next;
    }
}

/* ---------- receiving ---------- */

void tcp_input(struct netdev *d, uint32_t src, uint32_t dst, const uint8_t *mac, const uint8_t *p, uint32_t len)
{
    if (len < 20) return;
    const struct tcp_hdr *h = (const struct tcp_hdr *)p;
    uint32_t hl = (uint32_t)(h->off >> 4) * 4;
    if (hl < 20 || hl > len) return;
    if (tcp_csum(src, dst, p, len) != 0) return;

    uint16_t sport = ntohs(h->sport), dport = ntohs(h->dport);
    uint32_t seq = ntohl(h->seq), ack = ntohl(h->ack), wnd = ntohs(h->wnd);
    uint8_t fl = h->flags;
    const uint8_t *data = p + hl;
    uint32_t dlen = len - hl;

    struct tcb *t = find(src, sport, dst, dport);
    if (!t) { if (!(fl & TH_RST)) rst_reply(d, src, dst, mac, h, dlen); return; }

    if (t->state == T_SYN_SENT) {
        if ((fl & TH_ACK) && ack != t->iss + 1) { if (!(fl & TH_RST)) rst_reply(d, src, dst, mac, h, dlen); return; }
        if (fl & TH_RST) {
            if (fl & TH_ACK) { t->err = ECONNREFUSED; t->state = T_CLOSED; t->timer = 0; wake(t); }
            return;
        }
        if ((fl & TH_SYN) && (fl & TH_ACK)) {
            t->irs = seq;
            t->rcv_nxt = seq + 1;
            t->snd_una = ack;
            t->snd_wnd = wnd;
            t->retries = 0;
            t->timer = 0;
            t->mss = 536;                                                      // the default if the peer sends no MSS option
            for (uint32_t i = 20; i + 1 < hl; ) {
                uint8_t kind = p[i];
                if (kind == 0) break;
                if (kind == 1) { i++; continue; }
                uint8_t olen = p[i + 1];
                if (olen < 2 || i + olen > hl) break;
                if (kind == 2 && olen == 4) { uint16_t m = (uint16_t)((p[i + 2] << 8) | p[i + 3]); t->mss = m > MSS_MAX ? MSS_MAX : (m ? m : 536); }
                i += olen;
            }
            t->state = T_ESTABLISHED;
            seg_send(t, t->snd_nxt, TH_ACK, 0, 0, 0);
            wake(t);
        }
        return;
    }

    if (fl & TH_RST) { t->err = ECONNRESET; t->state = T_CLOSED; t->timer = 0; wake(t); return; }
    if ((fl & TH_SYN) || !(fl & TH_ACK)) return;

    ack_input(t, ack, wnd);
    if (t->state == T_CLOSED) return;
    tcp_output(t);                                                             // the ACK may have opened the window

    uint32_t end = seq + dlen + ((fl & TH_FIN) ? 1 : 0);
    if (SEQ_LEQ(end, t->rcv_nxt)) {                                            // nothing new (a pure ACK, or a retransmission)
        if (dlen || (fl & TH_FIN)) seg_send(t, t->snd_nxt, TH_ACK, 0, 0, 0);   // our ACK must have been lost: repeat it
        return;
    }
    if (SEQ_LT(seq, t->rcv_nxt)) {                                             // overlaps what we already have: trim the front
        uint32_t cut = t->rcv_nxt - seq;
        if (cut >= dlen) dlen = 0; else { data += cut; dlen -= cut; }
        seq = t->rcv_nxt;
    }
    if (seq != t->rcv_nxt) { seg_send(t, t->snd_nxt, TH_ACK, 0, 0, 0); return; }   // a gap: ask again for what we expect

    int take = (t->state == T_ESTABLISHED || t->state == T_FIN_WAIT1 || t->state == T_FIN_WAIT2);
    uint32_t accepted = 0;
    if (dlen && take) {
        uint32_t room = TCP_BUF - t->rcv_len;
        accepted = dlen < room ? dlen : room;
        for (uint32_t i = 0; i < accepted; i++) t->rcv[(t->rcv_head + t->rcv_len + i) % TCP_BUF] = data[i];
        t->rcv_len += accepted;
        t->rcv_nxt += accepted;
        if (t->orphan) { t->rcv_len = 0; t->rcv_head = 0; }                    // nobody will ever read it
    }
    if ((fl & TH_FIN) && take && accepted == dlen) {                           // the FIN counts only once all its data arrived
        t->rcv_nxt++;
        t->fin_rcvd = 1;
        switch (t->state) {
        case T_ESTABLISHED: t->state = T_CLOSE_WAIT; break;
        case T_FIN_WAIT1:   t->state = T_CLOSING; break;                       // our FIN isn't acknowledged yet
        case T_FIN_WAIT2:   enter_time_wait(t); break;
        }
    }
    if (accepted || ((fl & TH_FIN) && t->fin_rcvd)) seg_send(t, t->snd_nxt, TH_ACK, 0, 0, 0);
    wake(t);
}

/* ---------- the socket-facing API ---------- */

struct socket *tcp_socket_new(void)
{
    struct socket *s = kzalloc(sizeof *s);
    if (s) s->kind = 2;
    return s;
}

int tcp_bind(struct socket *s, uint32_t addr, uint16_t port)
{
    if (s->lport) return -EINVAL;
    if (port == 0) { port = alloc_port(); if (!port) return -EADDRINUSE; }
    else if (port_in_use(port)) return -EADDRINUSE;
    s->lport = port;
    s->laddr = addr;
    return 0;
}

static int wait_connected(struct socket *s, struct tcb *t)
{
    for (;;) {
        if (t->state == T_ESTABLISHED || t->state == T_CLOSE_WAIT) return 0;
        if (t->state == T_CLOSED) { int e = t->err ? t->err : ECONNREFUSED; t->err = 0; return -e; }
        proc_sleep_on(s);
        if (signal_pending(current)) return -EINTR;
    }
}

int tcp_connect(struct socket *s, uint32_t ip, uint16_t port, int nonblock)
{
    struct netdev *d = net_default();
    if (!d) return -ENETUNREACH;
    if (s->tcp) {
        struct tcb *o = s->tcp;
        if (o->state == T_ESTABLISHED) return -EISCONN;
        if (o->state == T_SYN_SENT)    return -EALREADY;
        if (o->state != T_CLOSED)      return -EINVAL;
        o->owner = 0; o->orphan = 1;                          // a failed earlier attempt: let the timer free it, then retry
        s->tcp = 0;
    }
    uint8_t mac[6];
    int r = ip_route(d, ip, mac);                             // ARP now, in process context
    if (r < 0) return r;

    struct tcb *t = kzalloc(sizeof *t);
    if (!t) return -ENOMEM;
    t->snd = kmalloc(TCP_BUF);
    t->rcv = kmalloc(TCP_BUF);
    if (!t->snd || !t->rcv) { kfree(t->snd); kfree(t->rcv); kfree(t); return -ENOMEM; }
    if (!s->lport && (r = tcp_bind(s, 0, 0)) < 0) { kfree(t->snd); kfree(t->rcv); kfree(t); return r; }

    t->laddr = netcfg.ip; t->raddr = ip; t->lport = s->lport; t->rport = port;
    t->mss = 536;
    ncopy(t->mac, mac, 6);
    t->iss = rdtsc32() * 2654435761u + ticks;
    t->snd_una = t->iss;
    t->snd_nxt = t->iss + 1;                                  // the SYN occupies one sequence number
    t->state = T_SYN_SENT;
    t->owner = s;
    s->tcp = t;
    t->next = tcbs;
    tcbs = t;
    t->timer = ticks + rto(t);
    seg_send(t, t->iss, TH_SYN, 0, 0, 1);

    return nonblock ? -EINPROGRESS : wait_connected(s, t);
}

int tcp_send(struct socket *s, const void *buf, uint32_t n, int nonblock, int nosignal)
{
    struct tcb *t = s->tcp;
    const uint8_t *in = buf;
    uint32_t done = 0;
    if (!t) return -ENOTCONN;

    while (done < n) {
        if (t->err) { int e = t->err; t->err = 0; return done ? (int)done : -e; }
        if (t->state == T_SYN_SENT) return done ? (int)done : (nonblock ? -EAGAIN : -ENOTCONN);
        if ((t->state != T_ESTABLISHED && t->state != T_CLOSE_WAIT) || t->fin_pending) {
            if (!nosignal) sig_send(current, SIGPIPE);
            return done ? (int)done : -EPIPE;
        }
        uint32_t room = TCP_BUF - t->snd_len;
        if (room == 0) {
            if (nonblock) return done ? (int)done : -EAGAIN;
            proc_sleep_on(s);                                 // woken by the ACKs that free space
            if (signal_pending(current)) return done ? (int)done : -ERESTARTSYS;
            continue;
        }
        uint32_t c = n - done < room ? n - done : room;
        for (uint32_t i = 0; i < c; i++) t->snd[(t->snd_head + t->snd_len + i) % TCP_BUF] = in[done + i];
        t->snd_len += c;
        done += c;
        tcp_output(t);
        if (nonblock) break;                                  // non-blocking: take what fits
    }
    return (int)done;
}

int tcp_recv(struct socket *s, void *buf, uint32_t n, int nonblock)
{
    struct tcb *t = s->tcp;
    uint8_t *out = buf;
    if (!t) return -ENOTCONN;
    if (n == 0) return 0;

    for (;;) {
        if (t->rcv_len) {
            uint32_t before = TCP_BUF - t->rcv_len;
            uint32_t c = n < t->rcv_len ? n : t->rcv_len;
            for (uint32_t i = 0; i < c; i++) out[i] = t->rcv[(t->rcv_head + i) % TCP_BUF];
            t->rcv_head = (t->rcv_head + c) % TCP_BUF;
            t->rcv_len -= c;
            uint32_t after = TCP_BUF - t->rcv_len;
            if (before < 2 * (uint32_t)t->mss && after >= 2 * (uint32_t)t->mss && t->state != T_CLOSED)
                seg_send(t, t->snd_nxt, TH_ACK, 0, 0, 0);     // window update: the sender may have stalled at zero
            return (int)c;
        }
        if (t->err) { int e = t->err; t->err = 0; return -e; }
        if (t->fin_rcvd || t->state == T_CLOSED) return 0;    // end of stream
        if (nonblock) return -EAGAIN;
        proc_sleep_on(s);
        if (signal_pending(current)) return -ERESTARTSYS;
    }
}

int tcp_shutdown_wr(struct socket *s)
{
    struct tcb *t = s->tcp;
    if (!t) return -ENOTCONN;
    if (t->state == T_ESTABLISHED || t->state == T_CLOSE_WAIT) { t->fin_pending = 1; tcp_output(t); }
    return 0;
}

void tcp_close(struct socket *s)                              // the file was closed: finish the connection in the background
{
    struct tcb *t = s->tcp;
    if (!t) return;
    t->owner = 0;
    t->orphan = 1;
    if (t->state == T_SYN_SENT) t->state = T_CLOSED;          // abandon the attempt
    else if (t->state == T_ESTABLISHED || t->state == T_CLOSE_WAIT) { t->fin_pending = 1; tcp_output(t); }
    s->tcp = 0;
}

uint32_t tcp_poll_mask(struct socket *s)
{
    struct tcb *t = s->tcp;
    if (!t) return POLLOUT | POLLHUP;
    if (t->state == T_SYN_SENT) return 0;
    uint32_t m = 0;
    if (t->rcv_len || t->fin_rcvd) m |= POLLIN;
    if (t->err) m |= POLLERR;
    if (t->state == T_CLOSED) return m | POLLHUP | POLLIN | POLLOUT;           // also reports a failed connect()
    if ((t->state == T_ESTABLISHED || t->state == T_CLOSE_WAIT) && t->snd_len < TCP_BUF) m |= POLLOUT;
    return m;
}

int tcp_take_error(struct socket *s)
{
    struct tcb *t = s->tcp;
    if (!t) return 0;
    int e = t->err;
    t->err = 0;
    return e;                                                 // a positive errno; 0 = connected fine
}

uint32_t tcp_rcv_avail(struct socket *s) { return s->tcp ? s->tcp->rcv_len : 0; }

void tcp_addrs(struct socket *s, uint32_t *la, uint16_t *lp, uint32_t *ra, uint16_t *rp)
{
    struct tcb *t = s->tcp;
    *la = t ? t->laddr : (s->laddr ? s->laddr : netcfg.ip);
    *lp = t ? t->lport : s->lport;
    *ra = (t && t->state != T_CLOSED && t->state != T_SYN_SENT) ? t->raddr : 0;     // 0 = not connected
    *rp = t ? t->rport : 0;
}