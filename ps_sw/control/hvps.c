/* HVPS diagnostics for the legacy Module References. No startup code, IRQ
 * changes, SPI transactions or writes to outputs. See docs/hvps.md. */
#include "control.h"
#include <stdio.h>

#if AR_HAVE_HVPS
#define CATH_BASE XPAR_AXI_CATHODE_CTRL_BD_0_BASEADDR
#define HK_BASE   XPAR_HV_HK_BD_0_BASEADDR
enum {
    CATH_ADCV = 0x04, CATH_GTU_WIDTH = 0x18, CATH_DIVIDER = 0x30,
    HK_READY = 0x04, HK_EXP_NOT_DAC = 0x08, HK_INTR_LEVEL = 0x0c
};

/* slv_reg15 and slv_reg31 are independent, unused 32-bit storage in
 * hvps_ctrl 5b5b3e8. Re-audit both offsets before changing that revision. */
static const char *test_scratch(void)
{
    const UINTPTR cath = (UINTPTR)CATH_BASE + 0x3cU;
    const UINTPTR hk = (UINTPTR)HK_BASE + 0x7cU;
    const uint32_t saved_cath = Xil_In32(cath);
    const uint32_t saved_hk = Xil_In32(hk);
    int mismatch = 0;
    for (unsigned i = 0; i < 2; ++i) {
        uint32_t pattern = i ? 0x5aa55aa5U : 0xa55aa55aU;
        Xil_Out32(cath, pattern);
        Xil_Out32(hk, ~pattern);
        uint32_t read_cath = Xil_In32(cath);
        uint32_t read_hk = Xil_In32(hk);
        if (read_cath != pattern || read_hk != ~pattern) {
            mismatch = 1;
            break;
        }
    }
    /* Always restore and read back both words, including on mismatch. */
    Xil_Out32(cath, saved_cath);
    Xil_Out32(hk, saved_hk);
    uint32_t final_cath = Xil_In32(cath);
    uint32_t final_hk = Xil_In32(hk);
    if (final_cath != saved_cath || final_hk != saved_hk) return "HVPS_RESTORE";
    return mismatch ? "HVPS_AXIL_READBACK" : NULL;
}

const char *diag_hvps(int test_axi, char *out)
{
    if (test_axi) {
        if (diag_busy()) return "BUSY";
        const char *error = test_scratch();
        if (error) return error;
    }
    /* Mask undriven upper bits. INTR is a filtered, active-low input.
     * The manual width register does not report the live pulse width in ADCV. */
    unsigned ready = Xil_In32(HK_BASE + HK_READY) & 1U;
    unsigned exp = Xil_In32(HK_BASE + HK_EXP_NOT_DAC) & 1U;
    unsigned intr = Xil_In32(HK_BASE + HK_INTR_LEVEL) & 1U;
    unsigned adcv = Xil_In32(CATH_BASE + CATH_ADCV) & 1U;
    unsigned width = Xil_In32(CATH_BASE + CATH_GTU_WIDTH) & 0x1fU;
    unsigned divider = Xil_In32(CATH_BASE + CATH_DIVIDER) & 0xffffU;
    snprintf(out, RESPONSE_SIZE,
             "OK cath_base=0x%08x hk_base=0x%08x ready=%u spi_target=%s intr_level=%u"
             " adcv=%u gtu_width=%u divider=%u hvon=unknown hvok=unknown%s",
             (unsigned)CATH_BASE, (unsigned)HK_BASE, ready, exp ? "exp" : "dac",
             intr, adcv, width, divider, test_axi ? " axi=pass restored=1" : "");
    return NULL;
}
#else
const char *diag_hvps(int test_axi, char *out)
{
    (void)test_axi;
    (void)out;
    return "HVPS_UNAVAILABLE";
}
#endif
