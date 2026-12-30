/* Zynq-7000, UG585. Read the inherited PS state after the C runtime has
 * started but before the Vitis echo main initializes the network. The ELF
 * already runs from DDR. Never replay ps7_init or reprogram PLLs here. */
#include "control.h"
#include <stdio.h>
#include <string.h>

#define SLCR(off) Xil_In32((UINTPTR)0xf8000000U + (off))
static const unsigned hp_ports[] = { AR_CAPTURE_HP_PORT };
static struct {
    uint32_t arm_pll, ddr_pll, io_pll, lock, boot_mode;
    uint32_t arm_clk, ddr_clk, gem_clk, fpga_clk, throttle;
    uint32_t reset, shifters;
    unsigned hp_mask, hp_rd32, hp_wr32, fclk_hz;
    int captured;
} boot;

/* Aragatz PS_CLK = 100/3 MHz. Check the programmed ratio, not the order
 * of the two dividers. This does not measure a pin or identify the BIT. */
static unsigned fclk0_hz(void)
{
    unsigned src = (boot.fpga_clk >> 4) & 3U;
    unsigned index = src < 2 ? 2 : src == 2 ? 0 : 1;
    uint32_t pll = index == 2 ? boot.io_pll : index == 0 ? boot.arm_pll : boot.ddr_pll;
    unsigned mul = (pll >> 12) & 127U;
    unsigned div = ((boot.fpga_clk >> 8) & 63U) * ((boot.fpga_clk >> 20) & 63U);
    if (!div || !mul || (pll & 0x13U) || ((pll & 8U) && (boot.boot_mode & 16U)) ||
        !(boot.lock & (1U << index))) return 0;
    return (unsigned)((100000000ULL * mul) / (3U * div));
}

static void ps_startup(void)
{
    boot.arm_pll = SLCR(0x100);
    boot.ddr_pll = SLCR(0x104);
    boot.io_pll = SLCR(0x108);
    boot.lock = SLCR(0x10c);
    boot.arm_clk = SLCR(0x120);
    boot.ddr_clk = SLCR(0x124);
    boot.gem_clk = SLCR(0x140);
    boot.fpga_clk = SLCR(0x170);
    boot.throttle = SLCR(0x178) & 0xffffU;
    boot.reset = SLCR(0x240);
    boot.boot_mode = SLCR(0x25c);
    boot.shifters = SLCR(0x900) & 15U;
    boot.fclk_hz = fclk0_hz();
    boot.captured = 1;

    /* As in ps_diag, skip AFI reads until PS-PL interfaces are released.
     * Only inspect ports actually used in the exported capture layout. */
    if (boot.reset || boot.shifters != 15U || boot.fclk_hz != ARAGATZ_PL_CLOCK_HZ ||
        boot.throttle) return;
    for (unsigned i=0; i<sizeof hp_ports / sizeof hp_ports[0]; ++i) {
        unsigned port = hp_ports[i];
        UINTPTR afi = (UINTPTR)0xf8008000U + 0x1000U * port;
        boot.hp_mask |= 1U << port;
        boot.hp_rd32 |= (Xil_In32(afi) & 1U) << port;
        boot.hp_wr32 |= (Xil_In32(afi+0x14U) & 1U) << port;
    }
}

extern int __real_main(void);
int __wrap_main(void)
{
#if ARAGATZ_BOOT_WDT
    boot_wdt_start();
#endif
    ps_startup();
    return __real_main();
}

const char *ps_startup_error(void)
{
    if (!boot.captured) return "NO_HOOK";
    if (boot.reset) return "FPGA_RESET";
    if (boot.shifters != 15U) return "LEVEL_SHIFTERS";
    if (boot.fclk_hz != ARAGATZ_PL_CLOCK_HZ) return "FCLK0";
    if (boot.throttle) return "FCLK0_THROTTLE";
    if (boot.hp_rd32 || boot.hp_wr32) return "HP_WIDTH";
    return NULL;
}

void diag_ps(char *out)
{
    const char *error = ps_startup_error();
    snprintf(out, RESPONSE_SIZE,
             "OK ps=%s pl=%s reason=%s stage=%s ps_writes=0 fclk0_hz=%u"
             " fpga0_clk=0x%08x throttle=%u fpga_rst=0x%08x lvl_shftr=0x%x"
             " boot_mode=0x%08x pll_status=0x%08x io_pll=0x%08x"
             " arm_pll=0x%08x arm_clk=0x%08x ddr_pll=0x%08x ddr_clk=0x%08x gem0_clk=0x%08x",
             error ? "mismatch" : "ok", error ? "skipped" : control_ready() ? "ready" : "failed",
             error ? error : control_ready() ? "none" : "LAYOUT", boot.captured ? "pre_main" : "missing",
             boot.fclk_hz, (unsigned)boot.fpga_clk, (unsigned)boot.throttle, (unsigned)boot.reset,
             (unsigned)boot.shifters, (unsigned)boot.boot_mode, (unsigned)boot.lock,
             (unsigned)boot.io_pll, (unsigned)boot.arm_pll, (unsigned)boot.arm_clk,
             (unsigned)boot.ddr_pll, (unsigned)boot.ddr_clk, (unsigned)boot.gem_clk);
    for (unsigned port=0; port<4; ++port) {
        if (!(boot.hp_mask & (1U<<port))) continue;
        size_t used = strlen(out);
        snprintf(out+used, RESPONSE_SIZE-used, " hp%u_rd=%u hp%u_wr=%u",
                 port, (boot.hp_rd32 >> port & 1U) ? 32U : 64U,
                 port, (boot.hp_wr32 >> port & 1U) ? 32U : 64U);
    }
}
