#include "net/net.h"
#include "kabi.h"
#include "term/term.h"
#include "net/sock.h"

static uint16_t ip_id;

void ip_input(struct netdev *d, const uint8_t *p, uint32_t len, const uint8_t *src_mac)
{
    if (len < sizeof(struct ip_hdr)) return;
    const struct ip_hdr *h = (const struct ip_hdr *)p;
    uint32_t hl = (h->vhl & 0x0F) * 4, total = ntohs(h->len);
    if ((h->vhl >> 4) != 4 || hl < 20 || total < hl || total > len) { netstat.ip_bad++; return; }
    if (net_checksum(p, hl) != 0)                                  { netstat.ip_bad++; return; }
    if (ntohs(h->frag) & 0x3FFF) return;                           // fragments (MF flag or an offset): not supported

    uint32_t src = get_ip(h->src), dst = get_ip(h->dst);
    int for_us = netcfg.ip == 0 || dst == netcfg.ip || dst == 0xFFFFFFFFu || dst == (netcfg.ip | ~netcfg.mask);
    if (!for_us) return;
    netstat.ip_rx++;

    if ((src & netcfg.mask) == (netcfg.ip & netcfg.mask)) arp_learn(src, src_mac);   // on-link sender: remember its MAC for free

    const uint8_t *payload = p + hl;
    uint32_t plen = total - hl;
    switch (h->proto) {
    case 1: icmp_input(d, src, h->ttl, src_mac, payload, plen); break;
    case 17: udp_input(d, src, dst, payload, plen); break;
    case 6: tcp_input(d, src, dst, src_mac, payload, plen); break;
    default:                                                      // TCP (6) arrive in the next stages
        netstat.ip_other++;
        if (net_verbose) print("ip: protocol %u from %u.%u.%u.%u (not handled yet)\n", h->proto, IPF(src));
        break;
    }
}

int ip_route(struct netdev *d, uint32_t dst, uint8_t *mac)
{
    static const uint8_t bcast[6] = { 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF };
    if (dst == 0xFFFFFFFFu || dst == (netcfg.ip | ~netcfg.mask)) { ncopy(mac, bcast, 6); return 0; }
    uint32_t hop = ((dst & netcfg.mask) == (netcfg.ip & netcfg.mask)) ? dst : netcfg.gw;   // on-link, or via the router
    return arp_resolve(d, hop, mac) ? 0 : -EHOSTUNREACH;
}

int ip_output(struct netdev *d, uint32_t dst, const uint8_t *dst_mac, uint8_t proto, const void *payload, uint32_t len)
{
    uint8_t pkt[1500], mac[6];
    if (len > 1480) return -1;

    struct ip_hdr *h = (struct ip_hdr *)pkt;
    h->vhl = 0x45;                                                 // IPv4, 20-byte header
    h->tos = 0;
    h->len = htons(20 + len);
    h->id = htons(++ip_id);
    h->frag = htons(0x4000);                                       // don't fragment
    h->ttl = 64;
    h->proto = proto;
    h->csum = 0;
    put_ip(h->src, netcfg.ip);
    put_ip(h->dst, dst);
    h->csum = net_checksum(h, 20);
    ncopy(pkt + 20, payload, len);

    if (dst_mac) ncopy(mac, dst_mac, 6);
    else { int r = ip_route(d, dst, mac); if (r < 0) return r; }
    return eth_send(d, mac, 0x0800, pkt, 20 + len);
}