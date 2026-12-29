/* SD0 on the boot MIO. PIO, one data line, only CMD17 transfers data.
 * Leave card power and SLCR alone. Every controller wait has a finite bound. */
#include "uenv.h"
#include "xil_io.h"
#define SLCR(off) Xil_In32((UINTPTR)0xf8000000U + (off))
#define SD_BASE ((UINTPTR)0xe0100000U)
#define SD8(o) Xil_In8(SD_BASE + (o))
#define SD16(o) Xil_In16(SD_BASE + (o))
#define SD32(o) Xil_In32(SD_BASE + (o))
#define STATUS SD32(0x30)
#define RESPONSE SD32(0x10)
#define LIMIT 1000000u
#define R1 0x1au
static uint32_t last_error;
static int block_addressed;

static void delay(unsigned n)
{
    while (n--)
        __asm__ volatile("nop");
}

static int reset_lines(void)
{
    Xil_Out8(SD_BASE + 0x2f, 6);
    for (unsigned i = 0; i < LIMIT; ++i)
        if (!(SD8(0x2f) & 6))
            return 1;
    return 0;
}

static int clock_div(unsigned div)
{
    Xil_Out16(SD_BASE + 0x2c, 0);
    Xil_Out16(SD_BASE + 0x2c, (div << 7) | 1);
    for (unsigned i = 0; i < LIMIT; ++i)
        if (SD16(0x2c) & 2) {
            Xil_Out16(SD_BASE + 0x2c, (div << 7) | 5);
            return 1;
        }
    return 0;
}

static int event(unsigned mask)
{
    for (unsigned i = 0; i < LIMIT; ++i) {
        uint32_t flags = STATUS;
        if (flags & 0x8000)
            break;
        if (flags & mask) {
            Xil_Out32(SD_BASE + 0x30, mask);
            return 1;
        }
    }
    last_error |= STATUS >> 16;
    return 0;
}

static int sd_command(unsigned cmd, uint32_t arg, unsigned flags)
{
    last_error = cmd << 24;
    for (unsigned i = 0; i < LIMIT; ++i) {
        if (SD32(0x24) & 3)
            continue;
        Xil_Out32(SD_BASE + 0x30, 0xffffffff);
        Xil_Out32(SD_BASE + 8, arg);
        Xil_Out16(SD_BASE + 12, cmd == 17 ? 0x10 : 0); /* single block, read, no DMA */
        Xil_Out16(SD_BASE + 14, (cmd << 8) | flags);
        return event(1);
    }
    return 0;
}

static int select_card(void)
{
    if (!(SD8(0x29) & 1) || !reset_lines())
        return 0;
    Xil_Out32(SD_BASE + 0x38, 0); /* polled interrupts */
    Xil_Out32(SD_BASE + 0x34, 0x03ff0033);
    Xil_Out8(SD_BASE + 0x28, SD8(0x28) & 0xc0); /* keep SD card detect settings */
    Xil_Out8(SD_BASE + 0x2e, 14);
    if (!clock_div(256))
        return 0; /* 390.625 kHz with the 100 MHz SDIO clock */
    delay(500000);
    if (!sd_command(0, 0, 0))
        return 0;
    int v2 = sd_command(8, 0x1aa, R1);
    if (v2 && (RESPONSE & 0xfff) != 0x1aa)
        return 0;
    if (!v2 && !reset_lines())
        return 0;
    for (unsigned i = 0; i < 1000; ++i) {
        if (!sd_command(55, 0, R1) || !sd_command(41, v2 ? 0x40ff8000 : 0xff8000, 2))
            return 0;
        if (RESPONSE & 0x80000000u) {
            block_addressed = !!(RESPONSE & 0x40000000);
            if (!sd_command(2, 0, 9) || !sd_command(3, 0, R1))
                return 0;
            uint32_t rca = RESPONSE & 0xffff0000;
            if (!rca || !sd_command(7, rca, R1 | 1) || !event(2))
                return 0;
            if (!clock_div(8))
                return 0;
            return block_addressed || sd_command(16, 512, R1);
        }
        delay(1000000);
    }
    return 0;
}

static int sector(uint32_t lba, uint8_t *b)
{
    if (!block_addressed && lba > UINT32_MAX / 512)
        return 0;
    Xil_Out16(SD_BASE + 4, 512);
    Xil_Out16(SD_BASE + 6, 1);
    if (!sd_command(17, block_addressed ? lba : lba * 512, R1 | 0x20) || (RESPONSE & 0xfdffe008) ||
        !event(0x20))
        return 0;
    for (unsigned i = 0; i < 512; i += 4) {
        uint32_t w = SD32(0x20);
        b[i] = w;
        b[i + 1] = w >> 8;
        b[i + 2] = w >> 16;
        b[i + 3] = w >> 24;
    }
    return event(2);
}

int uenv_sd_config(uint8_t *host, uint32_t *err)
{
    *err = last_error = 0;
    if (!(SLCR(0x12c) & (1u << 10)) || !(SLCR(0x150) & 1) || (SLCR(0x218) & 0x11))
        return CLOCK_OFF;
    int result = select_card() ? uenv_read(host, sector) : INIT_ERROR;
    if (result == INIT_ERROR || result == IO_ERROR)
        *err = last_error;
    return result;
}
