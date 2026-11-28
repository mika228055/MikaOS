#include "net/net.h"
#include "userspace/proc.h"
#include "kabi.h"
#include "term/term.h"

#define ARP_SLOTS 16
static struct { uint32_t ip; uint8_t mac[6]; int valid; } cache[ARP_SLOTS];     // entries never expire yet
static int victim;

static int find(uint32_t ip)
{
    for (int i = 0; i < ARP_SLOTS; i++) if (cache[i].valid && cache[i].ip == ip) return i;
    return -1;
}

void arp_learn(uint32_t ip, const uint8_t *mac)
{
    if (ip == 0 || ip == 0xFFFFFFFFu) return;
    int i = find(ip);
    if (i < 0) {
        for (i = 0; i < ARP_SLOTS && cache[i].valid; i++) ;                  // prefer a free slot
        if (i == ARP_SLOTS) { i = victim; victim = (victim + 1) % ARP_SLOTS; }
        cache[i].ip = ip;
        cache[i].valid = 1;
    }
    ncopy(cache[i].mac, mac, 6);
}

int arp_lookup(uint32_t ip, uint8_t *mac)
{
    int i = find(ip);
    if (i < 0) return 0;
    ncopy(mac, cache[i].mac, 6);
    return 1;
}

static void arp_send(struct netdev *d, uint16_t op, const uint8_t *dst_mac, const uint8_t *tha, uint32_t tpa)
{
    struct arp_pkt a;
    a.htype = htons(1);                       // Ethernet
    a.ptype = htons(0x0800);                  // IPv4
    a.hlen = 6; a.plen = 4;
    a.oper = htons(op);
    ncopy(a.sha, d->mac, 6);
    put_ip(a.spa, netcfg.ip);
    ncopy(a.tha, tha, 6);
    put_ip(a.tpa, tpa);
    eth_send(d, dst_mac, 0x0806, &a, sizeof a);
    netstat.arp_tx++;
}

void arp_input(struct netdev *d, const uint8_t *p, uint32_t len)
{
    if (len < sizeof(struct arp_pkt)) return;
    const struct arp_pkt *a = (const struct arp_pkt *)p;
    if (ntohs(a->htype) != 1 || ntohs(a->ptype) != 0x0800 || a->hlen != 6 || a->plen != 4) return;
    netstat.arp_rx++;

    uint32_t spa = get_ip(a->spa), tpa = get_ip(a->tpa);
    uint16_t op = ntohs(a->oper);
    if (spa) arp_learn(spa, a->sha);                                         // requests and replies both teach us a mapping
    if (net_verbose) print("arp: %s from %u.%u.%u.%u\n", op == 1 ? "request" : "reply", IPF(spa));

    if (op == 1 && tpa == netcfg.ip)                                         // someone asks for OUR address: answer
        arp_send(d, 2, a->sha, a->sha, spa);
}

int arp_resolve(struct netdev *d, uint32_t ip, uint8_t *mac)
{
    static const uint8_t bcast[6] = { 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF };
    static const uint8_t zero[6]  = { 0, 0, 0, 0, 0, 0 };
    if (ip == 0xFFFFFFFFu) { ncopy(mac, bcast, 6); return 1; }
    if (arp_lookup(ip, mac)) return 1;

    for (int attempt = 0; attempt < 3; attempt++) {
        arp_send(d, 1, bcast, zero, ip);
        for (int w = 0; w < 30; w++) {                                       // ~300 ms per attempt
            if (arp_lookup(ip, mac)) return 1;
            if (proc_can_sleep() && signal_pending(current)) return 0;       // Ctrl+C
            net_wait(d);
        }
    }
    return arp_lookup(ip, mac);
}

void arp_dump(void)
{
    int n = 0;
    char s[18];
    for (int i = 0; i < ARP_SLOTS; i++) {
        if (!cache[i].valid) continue;
        net_fmt_mac(s, cache[i].mac);
        print("arp: %u.%u.%u.%u  %s\n", IPF(cache[i].ip), s);
        n++;
    }
    if (!n) print("arp: cache is empty\n");
}