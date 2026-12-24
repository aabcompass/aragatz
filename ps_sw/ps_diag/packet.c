/* Minimal request/response transport on the instrument's local Ethernet.
 * ARP, ICMP echo and one fixed UDP query. No IP fragments or routing. */
#include "diag.h"
#define IP 14
#define UDP (IP + 20)
#define DATA (UDP + 8)

static unsigned get(const uint8_t *p) { return ((unsigned)p[0] << 8) | p[1]; }
static void put(uint8_t *p, unsigned v)
{
    p[0] = v >> 8;
    p[1] = v;
}
static void copy(uint8_t *d, const uint8_t *p, unsigned n)
{
    for (unsigned i = 0; i < n; ++i)
        d[i] = p[i];
}
static void address(uint8_t *p, unsigned host)
{
    p[0] = 192;
    p[1] = 168;
    p[2] = 7;
    p[3] = host;
}
static int match(const uint8_t *p, unsigned host)
{
    return p[0] == 192 && p[1] == 168 && p[2] == 7 && p[3] == host;
}
static unsigned checksum(const uint8_t *p, unsigned n, unsigned sum)
{
    while (n >= 2) {
        sum += get(p);
        p += 2;
        n -= 2;
    }
    if (n)
        sum += (unsigned)*p << 8;
    while (sum >> 16)
        sum = (sum & 0xffff) + (sum >> 16);
    return (~sum) & 0xffff;
}
static unsigned udp_sum(const uint8_t *p, unsigned n)
{
    unsigned sum = n + 17;
    for (unsigned i = IP + 12; i < UDP; i += 2)
        sum += get(p + i);
    return checksum(p + UDP, n, sum);
}

unsigned announce(const struct snapshot *s, const uint8_t mac[6], uint8_t *t)
{
    for (unsigned i = 0; i < 6; ++i) {
        t[i] = 255;
        t[32 + i] = 0;
    }
    copy(t + 6, mac, 6);
    put(t + 12, 0x806);
    put(t + 14, 1);
    put(t + 16, 0x800);
    put(t + 18, 0x0604);
    put(t + 20, 1);
    copy(t + 22, mac, 6);
    address(t + 28, s->host);
    address(t + 38, s->host);
    return 42;
}

unsigned respond(const struct snapshot *s, const uint8_t mac[6], const uint8_t *r, unsigned n,
                 uint8_t *t)
{
    if (n < 42 || n > FRAME || (r[6] & 1))
        return 0;
    if (get(r + 12) == 0x806) {
        if (get(r + 14) != 1 || get(r + 16) != 0x800 || get(r + 18) != 0x0604 || get(r + 20) != 1 ||
            !match(r + 38, s->host))
            return 0;
        announce(s, mac, t);
        put(t + 20, 2);
        copy(t, r + 6, 6);
        copy(t + 32, r + 22, 10);
        return 42;
    }
    unsigned len = get(r + IP + 2);
    if (get(r + 12) != 0x800 || r[IP] != 0x45 || (get(r + IP + 6) & 0xbfff) || len < 28 ||
        len > 1500 || len + IP > n || !match(r + IP + 16, s->host) || checksum(r + IP, 20, 0))
        return 0;
    copy(t, r + 6, 6);
    copy(t + 6, mac, 6);
    put(t + 12, 0x800);
    put(t + IP, 0x4500);
    put(t + IP + 4, 0);
    put(t + IP + 6, 0x4000);
    t[IP + 8] = 64;
    t[IP + 9] = r[IP + 9];
    address(t + IP + 12, s->host);
    copy(t + IP + 16, r + IP + 12, 4);

    if (r[IP + 9] == 1 && get(r + UDP) == 0x0800 && !checksum(r + UDP, len - 20, 0)) {
        copy(t + UDP + 4, r + UDP + 4, len - 24);
        put(t + UDP, 0);
        put(t + UDP + 2, 0);
        put(t + UDP + 2, checksum(t + UDP, len - 20, 0));
    } else if (r[IP + 9] == 17 && match(r + IP + 12, 2) && len == 36 && get(r + UDP + 2) == PORT &&
               get(r + UDP + 4) == 16 && (!get(r + UDP + 6) || !udp_sum(r, 16)) &&
               get(r + DATA) == 0x5053 && get(r + DATA + 2) == 0x3f31) {
        unsigned bytes = offsetof(struct snapshot, words) + 4 * s->count;
        _Static_assert(DATA + 8 + sizeof(struct snapshot) <= 1514, "avoid fragmentation");
        copy(t + DATA, r + DATA, 8);
        t[DATA + 2] = '0'; /* PS?1 -> PS01 */
        copy(t + DATA + 8, (const uint8_t *)s, bytes);
        len = 36 + bytes;
        put(t + UDP, PORT);
        put(t + UDP + 2, get(r + UDP));
        put(t + UDP + 4, len - 20);
        put(t + UDP + 6, 0);
        unsigned check = udp_sum(t, len - 20);
        put(t + UDP + 6, check ? check : 0xffff);
    } else
        return 0;
    put(t + IP + 2, len);
    put(t + IP + 10, 0);
    put(t + IP + 10, checksum(t + IP, 20, 0));
    return IP + len;
}
