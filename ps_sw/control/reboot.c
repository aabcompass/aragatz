/* Explicit, acknowledged Control reboot. No boot image, SD or REBOOT_STATUS
 * modifications. The PS reset sequence follows ps_diag and Zynq UG585. */
#include "hvps_power.h"

#define SCL          0xf8000000U
#define SLCR_LOCK    0xf8000004U
#define SLCR_UNLOCK  0xf8000008U
#define SLCR_LOCKSTA 0xf800000cU
#define PSS_RST_CTRL 0xf8000200U
#define GEM0_NWCTRL  XPAR_XEMACPS_0_BASEADDR

const char *reboot_check(void)
{
    if (Xil_In32(SCL) & 1U) return "REBOOT_LOCKED";
    /* Recovery after PS/layout failure must not probe an untrusted PL. */
    if (!control_ready()) return NULL;
    if (diag_busy() || (gen_rd(GEN_STATUS) & 1U)) return "BUSY";
#if AR_HAVE_HVPS
    if (hvps_busy()) return "BUSY";
#if !ARAGATZ_HVPS_LAB
    if (hvps_power_held()) return "HVPS_ACTIVE";
#endif
#endif
    for (unsigned i=0; i<channel_count; ++i) {
        struct channel *c = &channels[i];
        if (c->enabled || c->stopping || c->active>=0 || c->used || c->fault) return "BUSY";
        unsigned state = rd(c,CAP_STATUS) & 15U;
        if (state!=CAP_STATE_IDLE && state!=CAP_STATE_END) return "BUSY";
    }
    return NULL;
}

static inline void barrier(void)
{
#ifndef ARAGATZ_HOST_TEST
    __asm__ volatile ("dsb sy" ::: "memory");
#endif
}

void reboot_system(void)
{
    if (reboot_check()) return;
#ifndef ARAGATZ_HOST_TEST
    unsigned flags;
    __asm__ volatile ("mrs %0, cpsr\n\tcpsid i" : "=r"(flags) :: "memory");
#endif
    uint32_t gem = Xil_In32(GEM0_NWCTRL);
    uint32_t locked = Xil_In32(SLCR_LOCKSTA) & 1U;
    Xil_Out32(GEM0_NWCTRL, 0);
    barrier();
    if (locked) Xil_Out32(SLCR_UNLOCK, 0xdf0d);
    barrier();
    if (!(Xil_In32(SLCR_LOCKSTA) & 1U)) Xil_Out32(PSS_RST_CTRL, 1);
    barrier();

    /* If reset was ignored, restore SLCR protection and the lwIP adapter. */
    if (locked) Xil_Out32(SLCR_LOCK, 0x767b);
    barrier();
    Xil_Out32(GEM0_NWCTRL, gem);
    barrier();
#ifndef ARAGATZ_HOST_TEST
    if (!(flags & 0x80U)) __asm__ volatile ("cpsie i" ::: "memory");
#endif
}
