/* One-shot guard for network bring-up on Zynq-7000 CPU0. UG585, MPCore
 * private watchdog (AWDT0). This is separate from the lwIP private timer,
 * the global timer and the system watchdog. No interrupt handler or polling. */
#include "control.h"
#if ARAGATZ_BOOT_WDT
#include <stdio.h>
#include <string.h>

#define RESET_ROUTE  0xf800024cU
#define RESET_REASON 0xf8000258U
#define WD_LOAD      0xf8f00620U
#define WD_COUNTER   0xf8f00624U
#define WD_CONTROL   0xf8f00628U
#define WD_DISABLE   0xf8f00634U
#define WD_ENABLE    1U
#define WD_MODE      8U
#define WD_DIVISOR   16U
#define WD_RUNNING   (((WD_DIVISOR-1U)<<8) | WD_MODE | WD_ENABLE)
#define TIMEOUT_S    60U
/* PERIPHCLK is half the A9 frequency. Do not use the optional BSP sleep
 * timer frequency. At 800 MHz this loads 1,500,000,000 ticks. */
#define WD_SCALE     (2ULL * WD_DIVISOR)
#define WD_TICKS     ((1ULL * XPAR_CPU_CORTEXA9_CORE_CLOCK_FREQ_HZ * TIMEOUT_S + WD_SCALE-1U) / WD_SCALE)
_Static_assert(WD_TICKS > 0 && WD_TICKS <= UINT32_MAX, "Invalid AWDT0 timeout");

static uint32_t reason;
static XTime confirmed_at;
enum wdt_state { WD_NO_HOOK, WD_CPU_ONLY, WD_IN_USE, WD_ARM_ERROR, WD_ARMED, WD_STOP_ERROR, WD_CONFIRMED };
static enum wdt_state state;
static int owned;
static const char *const names[] = {
    [WD_NO_HOOK]="no_hook", [WD_CPU_ONLY]="cpu_only", [WD_IN_USE]="in_use",
    [WD_ARM_ERROR]="arm_error", [WD_ARMED]="armed", [WD_STOP_ERROR]="stop_error",
    [WD_CONFIRMED]="confirmed"
};

static void barrier(void)
{
#ifndef ARAGATZ_HOST_TEST
    __asm__ volatile ("dsb sy" ::: "memory");
#endif
}

void boot_wdt_start(void)
{
    reason = Xil_In32(RESET_REASON);
    /* Never change the inherited reset routing, take over an active timer
     * or deliberately reset only CPU0 while leaving the rest of the PS up. */
    if (Xil_In32(RESET_ROUTE) & 1U) { state = WD_CPU_ONLY; return; }
    if (Xil_In32(WD_CONTROL) & WD_ENABLE) { state = WD_IN_USE; return; }

    Xil_Out32(WD_LOAD, (uint32_t)WD_TICKS);
    Xil_Out32(WD_CONTROL, WD_RUNNING);
    barrier();
    owned = 1;
    state = ((Xil_In32(WD_CONTROL) & 0xff0fU) == WD_RUNNING &&
             Xil_In32(WD_COUNTER) != 0) ? WD_ARMED : WD_ARM_ERROR;
}

/* Called only on a successful Control request. No servicing on a periodic
 * tick, an incoming packet, a malformed request or a data connection. */
void boot_wdt_confirm(void)
{
    if (!owned) return;
#ifndef ARAGATZ_HOST_TEST
    unsigned flags;
    __asm__ volatile ("mrs %0, cpsr\n\tcpsid i" : "=r"(flags) :: "memory");
#endif
    /* Clear watchdog mode with consecutive keys, then stop the timer. */
    Xil_Out32(WD_DISABLE, 0x12345678U);
    Xil_Out32(WD_DISABLE, 0x87654321U);
    Xil_Out32(WD_CONTROL, 0);
    barrier();
    uint32_t control = Xil_In32(WD_CONTROL);
#ifndef ARAGATZ_HOST_TEST
    if (!(flags & 0x80U)) __asm__ volatile ("cpsie i" ::: "memory");
#endif
    owned = 0;
    if (control & (WD_MODE | WD_ENABLE)) state = WD_STOP_ERROR;
    else if (state == WD_ARMED) {
        confirmed_at = now_ticks();
        state = WD_CONFIRMED;
    }
}

int boot_wdt_confirmed(void) { return state == WD_CONFIRMED; }

void boot_wdt_info(char *out)
{
    size_t n = strlen(out);
    snprintf(out+n, RESPONSE_SIZE-n,
             " boot_wdt=%s wdt_timeout_s=%u reboot_status=0x%08x",
             names[state], TIMEOUT_S, (unsigned)reason);
    if (state == WD_CONFIRMED) {
        n = strlen(out);
        snprintf(out+n, RESPONSE_SIZE-n, " wdt_confirmed_s=%u",
                 (unsigned)((now_ticks()-confirmed_at)/COUNTS_PER_SECOND));
    }
}
#endif
