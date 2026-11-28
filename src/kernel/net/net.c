#include "net/net.h"
#include "userspace/proc.h"
#include "kabi.h"
#include "net/sock.h"
#include "term/term.h"

struct netcfg netcfg;
struct net_stats netstat;
int net_verbose;
static struct netdev *def;

void net_register(struct netdev *d) { def = d; }
struct netdev *net_default(void)     { return def; }

void net_fmt_mac(char *out, const uint8_t *m)
{
    static const char hex[] = "0123456789ABCDEF";
    for (int i = 0; i < 6; i++) {
        out[i * 3]     = hex[m[i] >> 4];
        out[i * 3 + 1] = hex[m[i] & 15];
        out[i * 3 + 2] = i < 5 ? ':' : 0;
    }
}

uint16_t net_checksum(const void *data, uint32_t len)
{
    const uint8_t *p = data;
    uint32_t sum = 0;
    while (len > 1) { sum += ((uint32_t)p[0] << 8) | p[1]; p += 2; len -= 2; }
    if (len) sum += (uint32_t)p[0] << 8;
    while (sum >> 16) sum = (sum & 0xFFFF) + (sum >> 16);
    return htons((uint16_t)~sum);          // over a received header (checksum field included) this yields 0 when it's valid
}

void net_init(void)
{
    netcfg.ip   = IP4(10, 0, 2, 15);       // QEMU user-mode networking defaults; DHCP replaces these in stage 3
    netcfg.mask = IP4(255, 255, 255, 0);
    netcfg.gw   = IP4(10, 0, 2, 2);
    netcfg.dns  = IP4(10, 0, 2, 3);
    print("net: eth0 %u.%u.%u.%u/24 gateway %u.%u.%u.%u\n", IPF(netcfg.ip), IPF(netcfg.gw));
}

void net_rx(struct netdev *d, const uint8_t *f, uint32_t len)       // called by the driver for every frame
{
    d->rx_frames++;
    d->rx_bytes += len;
    eth_input(d, f, len);
}

void net_wait(struct netdev *d)
{
    if (proc_can_sleep()) {
        proc_sleep_ticks(1);               // the card's interrupt fills the caches while we sleep
        d->poll(d);                        // ...and poll once more in case that interrupt isn't wired up
        tcp_tick();
    } else {
        for (int i = 0; i < 20000; i++) d->poll(d);                 // boot: no scheduler or timer yet
        tcp_tick();
    }
}

void net_stats_dump(void)
{
    struct netdev *d = def;
    if (!d) { print("net: no interface\n"); return; }
    print("net: %s rx %u frames / %u bytes, tx %u frames / %u bytes\n", d->name, d->rx_frames, d->rx_bytes, d->tx_frames, d->tx_bytes);
    print("net: arp rx %u tx %u | ip rx %u (bad %u, other proto %u) | icmp echo in %u, reply in %u\n",
          netstat.arp_rx, netstat.arp_tx, netstat.ip_rx, netstat.ip_bad, netstat.ip_other,
          netstat.icmp_echo_in, netstat.icmp_reply_in);
}

void net_boot_test(void)
{
    struct netdev *d = def;
    if (!d) return;
    uint8_t mac[6];
    char s[18];
    if (!arp_resolve(d, netcfg.gw, mac)) { print("net: gateway did not answer ARP\n"); return; }
    net_fmt_mac(s, mac);
    print("net: gateway %u.%u.%u.%u is at %s\n", IPF(netcfg.gw), s);

    uint32_t ttl = 0;
    int r = net_ping(netcfg.gw, 100, &ttl);
    if (r < 0) print("net: ping to the gateway failed (error %u)\n", (uint32_t)-r);
    else       print("net: ping to the gateway ok, ttl %u\n", ttl);
}