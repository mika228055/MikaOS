#include "net/net.h"
#include "net/sock.h"
#include "kabi.h"
#include "term/term.h"

struct lease { uint32_t ip, mask, gw, dns, server, secs; uint8_t type; };

static uint32_t be32(const uint8_t *p) { return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | p[3]; }

static uint32_t build(uint8_t *b, uint8_t type, uint32_t xid, const uint8_t *mac, uint32_t req_ip, uint32_t server)
{
    nzero(b, 300);
    b[0] = 1; b[1] = 1; b[2] = 6;                             // BOOTREQUEST, Ethernet, 6-byte hardware address
    b[4] = (uint8_t)(xid >> 24); b[5] = (uint8_t)(xid >> 16); b[6] = (uint8_t)(xid >> 8); b[7] = (uint8_t)xid;
    b[10] = 0x80;                                             // flags: reply by broadcast, we have no address yet
    ncopy(b + 28, mac, 6);                                    // chaddr
    b[236] = 99; b[237] = 130; b[238] = 83; b[239] = 99;      // magic cookie
    uint8_t *o = b + 240;
    *o++ = 53; *o++ = 1; *o++ = type;                         // DHCP message type
    if (req_ip) { *o++ = 50; *o++ = 4; put_ip(o, req_ip); o += 4; }    // requested address
    if (server) { *o++ = 54; *o++ = 4; put_ip(o, server); o += 4; }    // server identifier
    *o++ = 55; *o++ = 4; *o++ = 1; *o++ = 3; *o++ = 6; *o++ = 15;      // wanted: mask, router, DNS, domain
    *o++ = 255;
    return 300;                                               // the classic minimum BOOTP size
}

static int parse(const uint8_t *b, uint32_t len, uint32_t xid, const uint8_t *mac, struct lease *l)
{
    if (len < 241 || b[0] != 2 || be32(b + 4) != xid || !nmemeq(b + 28, mac, 6)) return 0;
    if (b[236] != 99 || b[237] != 130 || b[238] != 83 || b[239] != 99) return 0;
    nzero(l, sizeof *l);
    l->ip = be32(b + 16);                                     // yiaddr: the address on offer
    for (uint32_t i = 240; i < len; ) {
        uint8_t code = b[i++];
        if (code == 255) break;
        if (code == 0) continue;
        if (i >= len) break;
        uint8_t n = b[i++];
        if (i + n > len) break;
        const uint8_t *v = b + i;
        switch (code) {
        case 53: if (n >= 1) l->type = v[0]; break;
        case 1:  if (n >= 4) l->mask = get_ip(v); break;
        case 3:  if (n >= 4) l->gw = get_ip(v); break;
        case 6:  if (n >= 4) l->dns = get_ip(v); break;       // the first server is enough
        case 51: if (n >= 4) l->secs = be32(v); break;
        case 54: if (n >= 4) l->server = get_ip(v); break;
        }
        i += n;
    }
    return l->type != 0;
}

static int wait_for(struct socket *s, uint32_t xid, const uint8_t *mac, uint8_t want, struct lease *out)
{
    uint8_t buf[600];
    for (int tries = 0; tries < 8; tries++) {
        uint32_t src; uint16_t sport;
        int n = udp_recv_wait(s, buf, sizeof buf, &src, &sport, 100);       // roughly 1-2 s
        if (n < 0) return 0;
        struct lease l;
        if (parse(buf, (uint32_t)n, xid, mac, &l)) {
            if (l.type == want) { *out = l; return 1; }
            if (l.type == 6) return 0;                                      // DHCPNAK
        }
    }
    return 0;
}

int dhcp_configure(struct netdev *d)
{
    struct socket *s = udp_socket_new();
    if (!s) return -1;
    if (udp_bind(s, 0, 68) < 0) { udp_close(s); return -1; }

    struct netcfg saved;
    ncopy(&saved, &netcfg, sizeof saved);
    netcfg.ip = 0; netcfg.mask = 0; netcfg.gw = 0;                           // no address while we ask for one

    uint32_t xid = rdtsc32() | 1;
    uint8_t pkt[300];
    for (int attempt = 0; attempt < 3; attempt++) {
        struct lease offer, ack;
        udp_sendto(s, 0xFFFFFFFFu, 67, pkt, build(pkt, 1, xid, d->mac, 0, 0));                 // DISCOVER
        if (!wait_for(s, xid, d->mac, 2, &offer)) continue;
        print("dhcp: offer %u.%u.%u.%u from %u.%u.%u.%u\n", IPF(offer.ip), IPF(offer.server));
        udp_sendto(s, 0xFFFFFFFFu, 67, pkt, build(pkt, 3, xid, d->mac, offer.ip, offer.server)); // REQUEST
        if (!wait_for(s, xid, d->mac, 5, &ack)) continue;

        netcfg.ip   = ack.ip;
        netcfg.mask = ack.mask ? ack.mask : IP4(255, 255, 255, 0);
        netcfg.gw   = ack.gw;
        netcfg.dns  = ack.dns ? ack.dns : saved.dns;
        print("dhcp: leased %u.%u.%u.%u, gateway %u.%u.%u.%u, dns %u.%u.%u.%u, lease %u s\n",
              IPF(netcfg.ip), IPF(netcfg.gw), IPF(netcfg.dns), ack.secs);
        udp_close(s);
        return 0;
    }
    ncopy(&netcfg, &saved, sizeof saved);                                    // no answer: fall back to the static defaults
    udp_close(s);
    return -1;
}