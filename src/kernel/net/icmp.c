#include "net/net.h"
#include "userspace/proc.h"
#include "kabi.h"
#include "term/term.h"

static struct { int active, got; uint32_t dst; uint16_t seq; uint32_t t_send, t_recv; uint8_t ttl; } ping;

static uint32_t tsc_per_ms;                          // calibrated on first use, against the timer ticks

static void tsc_calibrate(void)
{
    if (tsc_per_ms || !proc_can_sleep()) return;     // needs the timer: skipped during the boot self-test
    proc_sleep_ticks(1);                             // align to a tick boundary
    uint32_t t0 = ticks, a = rdtsc32();
    proc_sleep_ticks(5);
    uint32_t dt = ticks - t0, b = rdtsc32();
    if (dt) tsc_per_ms = (b - a) / (dt * (1000 / TIMER_HZ));
}

static uint32_t tsc_to_us(uint32_t cycles)
{
    uint32_t per_us = tsc_per_ms / 1000;
    return per_us ? cycles / per_us : 0;             // 0 = unknown (before calibration)
}

void icmp_input(struct netdev *d, uint32_t src, uint8_t ttl, const uint8_t *src_mac, const uint8_t *p, uint32_t len)
{
    if (len < sizeof(struct icmp_hdr)) return;
    if (net_checksum(p, len) != 0) return;
    const struct icmp_hdr *h = (const struct icmp_hdr *)p;

    if (h->type == 8) {                                            // echo request: answer with the same payload
        uint8_t buf[1480];
        if (len > sizeof buf) return;
        netstat.icmp_echo_in++;
        ncopy(buf, p, len);
        struct icmp_hdr *r = (struct icmp_hdr *)buf;
        r->type = 0;
        r->csum = 0;
        r->csum = net_checksum(buf, len);
        ip_output(d, src, src_mac, 1, buf, len);                   // straight back to the sender's MAC: no ARP, safe in an interrupt
    } else if (h->type == 0) {                                     // echo reply
        netstat.icmp_reply_in++;
        if (ping.active && ntohs(h->id) == 0x4D4B && ntohs(h->seq) == ping.seq && src == ping.dst) {
            ping.t_recv = rdtsc32();                               // stamped here, in the interrupt: the sleeping process adds no error
            ping.ttl = ttl;
            ping.got = 1;
        }
    } else if (h->type == 3 && net_verbose) {
        print("icmp: destination unreachable (code %u) from %u.%u.%u.%u\n", h->code, IPF(src));
    }
}

int net_ping(uint32_t dst, uint32_t timeout_ticks, uint32_t *ttl_out)
{
    struct netdev *d = net_default();
    static uint16_t seq;
    uint8_t mac[6], pkt[64];
    if (!d) return -ENODEV;

    tsc_calibrate();                                               // first ping only; takes ~60 ms
    int r = ip_route(d, dst, mac);                                 // ARP first, so its delay isn't part of the round trip
    if (r < 0) return r;

    struct icmp_hdr *h = (struct icmp_hdr *)pkt;
    h->type = 8; h->code = 0;
    h->id = htons(0x4D4B);
    h->seq = htons(++seq);
    for (int i = 8; i < 64; i++) pkt[i] = (uint8_t)(i - 8);
    h->csum = 0;
    h->csum = net_checksum(pkt, 64);

    ping.dst = dst; ping.seq = seq; ping.got = 0; ping.active = 1;
    ping.t_send = rdtsc32();
    if ((r = ip_output(d, dst, mac, 1, pkt, 64)) < 0) { ping.active = 0; return r; }

    for (uint32_t w = 0; w < timeout_ticks && !ping.got; w++) {
        if (proc_can_sleep() && signal_pending(current)) { ping.active = 0; return -EINTR; }
        net_wait(d);
    }
    ping.active = 0;
    if (!ping.got) return -ETIMEDOUT;
    if (ttl_out) *ttl_out = ping.ttl;
    return (int)tsc_to_us(ping.t_recv - ping.t_send);
}