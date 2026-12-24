/* Read-only FAT16/FAT32 root lookup. uEnv.txt has a short 8.3 alias. */
#include "diag.h"

static unsigned u16(const uint8_t *p) { return p[0] | (unsigned)p[1] << 8; }
static uint32_t u32(const uint8_t *p) { return u16(p) | u16(p + 2) << 16; }

static int parse(const uint8_t *buf, unsigned n, uint8_t *host)
{
    static const char key[] = "ipaddr=192.168.7.";
    for (unsigned i = 0; i < n;) {
        unsigned end = i;
        while (end < n && buf[end] != '\r' && buf[end] != '\n' && buf[end])
            ++end;
        unsigned p = i;
        i = end + 1;
        while (p < end && (buf[p] == ' ' || buf[p] == '\t'))
            ++p;
        unsigned k = 0;
        while (p < end && key[k] && key[k] == buf[p]) {
            ++p;
            ++k;
        }
        if (key[k])
            continue;
        unsigned start = p, v = 0;
        while (p < end && buf[p] >= '0' && buf[p] <= '9') {
            if (p - start == 3)
                return BAD_IP;
            v = v * 10 + buf[p++] - '0';
        }
        while (p < end && (buf[p] == ' ' || buf[p] == '\t'))
            ++p;
        if (p != end || !v || v == 2 || v > 254)
            return BAD_IP;
        *host = (uint8_t)v;
        return FROM_SD;
    }
    return BAD_IP;
}

void identity(struct snapshot *s, uint8_t mac[6])
{
    unsigned v = s->sd_result == FROM_SD ? s->raw_host : 10;
    s->host = v == 103 ? 10 : v; /* Legacy Mini-EUSO address mapping. */
    mac[0] = 0;
    mac[1] = 0x0a;
    mac[2] = 0x35;
    mac[3] = 0;
    mac[4] = 1;
    mac[5] = (uint8_t)(s->host - 8);
}

struct volume {
    uint32_t fat, fat_len, root, data, end, last;
    unsigned spc, width;
};

static int bpb(const uint8_t *b)
{
    return u16(b + 510) == 0xaa55 && u16(b + 11) == 512 && b[13] && b[13] <= 128 &&
           !(b[13] & (b[13] - 1)) && u16(b + 14) && (b[16] == 1 || b[16] == 2);
}

static int next(const struct volume *v, uint32_t *cluster, uint8_t *b,
                int (*rd)(uint32_t, uint8_t *))
{
    uint32_t pos = *cluster * v->width;
    if (pos / 512 >= v->fat_len)
        return BROKEN_CHAIN;
    if (!rd(v->fat + pos / 512, b))
        return IO_ERROR;
    *cluster = v->width == 4 ? u32(b + pos % 512) & 0x0fffffff : u16(b + pos % 512);
    return FROM_SD;
}

int read_config(uint8_t *host, int (*rd)(uint32_t, uint8_t *))
{
    uint8_t b[512], file[4096];
    struct volume v;
    uint32_t start = 0, size = 0, cluster = 0;
    if (!rd(0, b))
        return IO_ERROR;
    if (!bpb(b)) {
        if (u16(b + 510) != 0xaa55)
            return NO_FAT;
        for (unsigned i = 446; i < 510; i += 16) {
            unsigned type = b[i + 4];
            if (type == 4 || type == 6 || type == 0x0e || type == 11 || type == 12) {
                start = u32(b + i + 8);
                break;
            }
        }
        if (!start)
            return NO_FAT;
        if (!rd(start, b))
            return IO_ERROR;
        if (!bpb(b))
            return NO_FAT;
    }

    uint32_t sectors = u16(b + 19) ? u16(b + 19) : u32(b + 32);
    if (!sectors || sectors > UINT32_MAX - start)
        return NO_FAT;
    v.end = start + sectors;
    v.spc = b[13];
    v.width = u16(b + 22) ? 2 : 4;
    v.fat_len = v.width == 2 ? u16(b + 22) : u32(b + 36);
    unsigned root_sectors = (u16(b + 17) + 15) / 16;
    uint64_t root = (uint64_t)start + u16(b + 14) + (uint64_t)b[16] * v.fat_len;
    if (!v.fat_len || root + root_sectors >= v.end || (v.width == 4) != (root_sectors == 0))
        return NO_FAT;
    v.fat = start + u16(b + 14);
    v.root = (uint32_t)root;
    v.data = v.root + root_sectors;
    unsigned shift = 0;
    while ((1u << shift) < v.spc)
        ++shift;
    v.last = ((v.end - v.data) >> shift) + 1;
    if (v.last < 4086 || (v.width == 2 && v.last > 65525) || v.last > 0x0fffffef)
        return NO_FAT;

    uint32_t dir = v.width == 4 ? u32(b + 44) & 0x0fffffff : 0;
    for (unsigned sec = 0; sec < 256; ++sec) {
        uint32_t lba = v.root + sec;
        if (v.width == 2) {
            if (sec >= root_sectors)
                return NO_FILE;
        } else {
            unsigned index = sec & (v.spc - 1);
            if (sec && !index) {
                int err = next(&v, &dir, b, rd);
                if (err)
                    return err;
                if (dir >= 0x0ffffff8)
                    return NO_FILE;
            }
            if (dir < 2 || dir > v.last)
                return BROKEN_CHAIN;
            lba = v.data + (dir - 2) * v.spc + index;
        }
        if (!rd(lba, b))
            return IO_ERROR;
        for (unsigned p = 0; p < 512; p += 32) {
            if (!b[p])
                return NO_FILE;
            if (b[p] == 0xe5 || (b[p + 11] & 0x18))
                continue;
            unsigned j = 0;
            while (j < 11 && b[p + j] == "UENV    TXT"[j])
                ++j;
            if (j == 11) {
                cluster = u16(b + p + 26);
                if (v.width == 4)
                    cluster |= (u16(b + p + 20) & 0xfff) << 16;
                size = u32(b + p + 28);
                goto found;
            }
        }
    }
    return NO_FILE;
found:
    if (size > sizeof file)
        return TOO_LARGE;
    for (unsigned p = 0; p < size; p += 512) {
        unsigned sector = (p / 512) & (v.spc - 1);
        if (p && !sector) {
            int err = next(&v, &cluster, b, rd);
            if (err)
                return err;
        }
        if (cluster < 2 || cluster > v.last)
            return BROKEN_CHAIN;
        if (!rd(v.data + (cluster - 2) * v.spc + sector, file + p))
            return IO_ERROR;
    }
    return parse(file, size, host);
}
