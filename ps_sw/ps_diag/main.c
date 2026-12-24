#include "diag.h"

#define RING 16
#define USED (1u << 31)
#define ADDR(p) ((uint32_t)(uintptr_t)(p))

struct bd {
    volatile uint32_t addr, flags;
};
static _Alignas(64) struct bd rx[RING], tx[2];
static _Alignas(64) uint8_t buffers[RING][FRAME], reply[2][FRAME];
static struct snapshot boot;
static struct reboot_gate gate;
static uint8_t mac[6];
static unsigned head, tail;

static void barrier(void) { __asm__ volatile("dsb sy" ::: "memory"); }

static void start_gem(void)
{
    gate.remaining = 0;
    /* TFTP already negotiated the PHY and the speed-dependent GEM clocks.
     * Retain speed, duplex, bus width and MDC divisor. RX offset=0, strip FCS. */
    GEM(0) = 0;
    GEM(0x2c) = 0xffffffff;
    GEM(4) = (boot.gem_cfg & 0x003c0403) | 0x20000;
    GEM(0x10) = 0x00180704; /* RX in 24 x 64 B buffers, INCR4 */
    GEM(0x88) = mac[0] | (mac[1] << 8) | (mac[2] << 16) | ((uint32_t)mac[3] << 24);
    GEM(0x8c) = mac[4] | (mac[5] << 8);
    for (unsigned i = 0; i < RING; ++i) {
        rx[i].flags = 0;
        rx[i].addr = ADDR(buffers[i]) | (i == RING - 1 ? 2 : 0);
    }
    for (unsigned i = 0; i < 2; ++i) {
        tx[i].addr = ADDR(reply[i]);
        tx[i].flags = USED | (i ? 1u << 30 : 0);
    }
    head = tail = 0;
    barrier();
    GEM(0x18) = ADDR(rx);
    GEM(0x1c) = ADDR(tx);
    GEM(0x14) = 0x17f;
    GEM(0x20) = 15;
    GEM(0) = 0x1c; /* MDIO, TX and RX */
    barrier();
}

static int transmit(unsigned len, int final_ack)
{
    if (!len)
        return 1;
    while (len < 60)
        reply[tail][len++] = 0;
    if (final_ack)
        GEM(0x14) = 0x17f; /* Clear stale TX completion/errors (W1C). */
    barrier();
    tx[tail].flags = len | 0x8000 | (tail ? 1u << 30 : 0);
    barrier();
    GEM(0) = 0x21c; /* start queue */
    for (unsigned i = 0; i < 2000000; ++i) {
        if (tx[tail].flags & USED) {
            barrier();
            if (final_ack) {
                /* The DMA descriptor alone does not confirm transmission. */
                uint32_t status = GEM(0x14);
                if (status & 0x154) /* HRESP, underrun, exhausted, retry limit */
                    return 0;
                if (!(status & 0x20))
                    continue;
            }
            tail ^= 1;
            return 1;
        }
    }
    return 0;
}

static void reset_system(void)
{
    /* As in zynq_board's RebootZynq(). Keep REBOOT_STATUS and SD intact. */
    GEM(0) = 0;
    barrier();
    uint32_t was_locked = SLCR(0x00c) & 1;
    SLCR(0x008) = 0xdf0d;
    barrier();
    SLCR(0x200) = 1;
    barrier();
    /* If the write was ignored, restore protection and keep serving. */
    if (was_locked)
        SLCR(0x004) = 0x767b;
    barrier();
    start_gem();
}

void diag_main(uint32_t sctlr)
{
    capture(&boot, sctlr);
    uint8_t host = 0;
    boot.sd_result = sd_config(&host, &boot.sd_error);
    boot.raw_host = host;
    identity(&boot, mac);
    start_gem();
    if (!transmit(announce(&boot, mac, reply[tail]), 0))
        start_gem();

    for (;;) {
        ++gate.poll;
        if (gate.remaining)
            --gate.remaining;
        if (GEM(0x20) & 13) {
            start_gem();
            continue;
        }
        uint32_t addr = rx[head].addr;
        if (!(addr & 1))
            continue;
        barrier();
        unsigned flags = rx[head].flags, len = 0;
        int reboot = 0;
        if ((flags & 0xc000) == 0xc000)
            len = respond(&boot, mac, buffers[head], flags & 0x1fff, reply[tail], &gate, &reboot);
        rx[head].flags = 0;
        barrier();
        rx[head].addr = addr & ~1u;
        head = (head + 1) % RING;
        if (!transmit(len, reboot))
            start_gem();
        else if (reboot && len)
            reset_system();
    }
}
