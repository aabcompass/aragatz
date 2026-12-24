#include "diag.h"

/* UG585 SLCR and DDRC register summary. Only known PS registers, no GPV
 * probes or reads from the AXI-Lite address space of either bitstream. */
struct range {
    uint16_t first, last;
};
static const struct range fixed[] = {
    {0, 0},           {0x00c, 0x00c},   {0x100, 0x118},   {0x120, 0x1ac},   {0x1c4, 0x1c4},
    {0x200, 0x238},   {0x240, 0x244},   {0x24c, 0x24c},   {0x258, 0x25c},   {0x300, 0x304},
    {0x440, 0x448},   {0x530, 0x530},   {0x600, 0x600},   {0x61c, 0x620},   {0x700, 0x7d4},
    {0x804, 0x804},   {0x80c, 0x810},   {0x830, 0x834},   {0x900, 0x900},   {0x910, 0x910},
    {0xb00, 0xb0c},   {0xb14, 0xb18},   {0xb40, 0xb74},   {0x6000, 0x6048}, {0x6050, 0x606c},
    {0x6078, 0x607c}, {0x60a0, 0x60b8}, {0x60f4, 0x60f4}, {0x6114, 0x6124}, {0x612c, 0x6138},
    {0x6140, 0x614c}, {0x6154, 0x6160}, {0x6168, 0x6174}, {0x617c, 0x6188}, {0x6190, 0x6194},
    {0x61cc, 0x61d8}, {0x61e0, 0x61e8}, {0x6204, 0x6224}, {0x62a8, 0x62b4}};

static void add(struct snapshot *s, unsigned first, unsigned last)
{
    unsigned n = (last - first) / 4 + 1;
    if (s->count + n + 1 > MAX_WORDS)
        return;
    s->words[s->count++] = (n << 16) | first;
    for (unsigned off = first; off <= last; off += 4)
        s->words[s->count++] = SLCR(off);
}

void capture(struct snapshot *s, uint32_t sctlr)
{
    s->sctlr = sctlr;
    s->gem_ctrl = GEM(0);
    s->gem_cfg = GEM(4);
    s->count = 0;
    for (unsigned i = 0; i < sizeof fixed / sizeof *fixed; ++i)
        add(s, fixed[i].first, fixed[i].last);

    /* AFI is on the PS side. Skip the whole group unless U-Boot released
     * the interfaces (including AXDS resets). No FIFO/debug reads. */
    if (SLCR(0x240) == 0 && (SLCR(0x900) & 15) == 15) {
        for (unsigned off = 0x8000; off <= 0xb000; off += 0x1000) {
            add(s, off, off + 8);
            add(s, off + 0x14, off + 0x1c);
        }
    }
}
