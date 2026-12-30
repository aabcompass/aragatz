/* One foreground owner for the expander SPI, including all clearing reads.
 * A bit in an EC mask denotes a unit. Line masks have two bits per unit,
 * HVON first. Only these nine units occupy GP0..5 of the three ports. */
#include "hvps_power.h"
#if AR_HAVE_HVPS && !ARAGATZ_HVPS_LAB
#include <stdio.h>
#include <string.h>

#define BIT(k) (1U << (k))
#define PAIR(k) (3U << (2U*(k)))
#define PORT(mask,c) (((mask) >> (6U*(c))) & 0x3fU)
enum { RETRY_MS=5, AUDIT_MS=50, MAX_LOW=100, MAX_EVENTS=1000, MAX_PULSES=10 };

static XTime ms(unsigned n)
{
    return ((XTime)n * COUNTS_PER_SECOND + 999U)/1000U;
}

static volatile unsigned irq_count, notified;
static int irq_ok, chain;
#if defined(XPAR_FABRIC_HV_HK_BD_0_INTR_OUT_INTR) && defined(XPAR_SCUGIC_0_CPU_BASEADDR) && defined(XPAR_SCUGIC_0_DIST_BASEADDR)
#include "xscugic.h"
#define IRQ XPAR_FABRIC_HV_HK_BD_0_INTR_OUT_INTR
#define DIST XPAR_SCUGIC_0_DIST_BASEADDR
#if IRQ != 61
#error "Check HVPS IRQ_F2P wiring against the Aragatz block design"
#endif

static void mask_irq(void) { XScuGic_DisableIntr(DIST, IRQ); }
static void enable_irq(void) { XScuGic_EnableIntr(DIST, IRQ); }
static void interrupt(void *ref)
{
    (void)ref;
    mask_irq();
    ++irq_count;
    notified = 1;
}

void hvps_irq_init(void)
{
    /* The echo platform owns the dispatcher and CPU interface. Exercise
     * only our GIC ID with software pending. No expander is needed here. */
    mask_irq();
    XScuGic_RegisterHandler(XPAR_SCUGIC_0_CPU_BASEADDR, IRQ, interrupt, NULL);
    XScuGic_SetPriTrigTypeByDistAddr(DIST, IRQ, 0xa8, 1); /* active high level */
    if (hvps_intr_low()) return;
    enable_irq();
    XScuGic_WriteReg(DIST, XSCUGIC_PENDING_SET_OFFSET + 4U*(IRQ/32U), BIT(IRQ%32U));
    XTime start = now_ticks();
    while (!notified && now_ticks()-start < ms(2)) {}
    mask_irq();
    irq_ok = notified && !hvps_intr_low();
    notified = irq_count = 0;
}
#else
#define IRQ 0U
static void mask_irq(void) {}
static void enable_irq(void) {}
void hvps_irq_init(void) {}
#endif

void hvps_irq_info(char *out)
{
    size_t n = strlen(out);
    snprintf(out+n, RESPONSE_SIZE-n, " hvps_irq=%u hvps_irq_test=%s hvps_irq_count=%u hvps_irq_chain=%s",
             (unsigned)IRQ, !IRQ ? "unavailable" : irq_ok ? "pass" : "failed", irq_count,
             chain<0 ? "failed" : chain ? "pass" : "untested");
}

enum phase { IDLE, BEGIN, DISCHARGE, PULSE, RELEASE, SETTLE, CHECK, STOP, VERIFY };
static struct {
    enum phase phase;
    unsigned selected, todo, unit, pulses, active, tripped, uncertain;
    uint32_t cathode;
    unsigned watched, pending, high, inputs;
    unsigned events[2*HVPS_ECS], lows[2*HVPS_ECS];
    XTime due[2*HVPS_ECS], deadline, audit, low_since;
    const char *error, *fault;
} p;

static unsigned lines(unsigned units)
{
    unsigned v=0;
    for (unsigned i=0; i<HVPS_ECS; ++i)
        if (units & BIT(i)) v |= PAIR(i);
    return v;
}

int hvps_power_held(void)
{
    return p.active || p.phase!=IDLE || p.uncertain;
}

void hvps_wiring_changed(void)
{
    /* Only while fully off. Evidence from a different set of inputs
     * must not be presented as a test of the new wiring. */
    if (chain>0) chain=0; /* A failed test still requires a successful one. */
    memset(&p,0,sizeof p);
}

const char *hvps_config_interlock(void)
{
    if (p.uncertain || p.tripped || p.fault) return "HVPS_OFF_REQUIRED";
    if (p.phase!=IDLE || p.pending || notified || p.low_since) return "BUSY";
    return p.active ? hvps_cathode_ready(&p.cathode) : NULL;
}

/* The hardware image changes before the deferred readback commits config.
 * The protection audit can run between those two foreground steps. */
void hvps_expect_cathode(uint32_t word)
{
    p.cathode=word;
}

const char *hvps_on_ready(unsigned mask)
{
    if (!irq_ok || chain<0) return "HVPS_IRQ_REQUIRED";
#if ARAGATZ_BOOT_WDT
    if (!boot_wdt_confirmed()) return "HVPS_WDT_REQUIRED";
#endif
    if (p.uncertain || (p.tripped & mask)) return "HVPS_OFF_REQUIRED";
    if (p.active & mask) return "HVPS_ALREADY_ON";
    if (p.pending || notified || p.phase!=IDLE) return "BUSY";
    return NULL;
}

static const char *get(unsigned c, unsigned reg, uint8_t *v)
{
    return hvps_exp_access(c, reg, v, 0);
}

static const char *check(unsigned c, unsigned reg, unsigned expected)
{
    uint8_t value;
    const char *e = get(c, reg, &value);
    if (e) return e;
    return value == expected ? NULL : "HVPS_EXP_READBACK";
}

static const char *put(unsigned c, unsigned reg, uint8_t value)
{
    const char *e = hvps_exp_access(c, reg, &value, 1);
    return e ? e : check(c, reg, value);
}

static unsigned enabled(void) { return p.watched & ~p.pending; }
static unsigned direction(unsigned c) { return 0x2aU | PORT(p.inputs,c); }

/* Check the complete controlled image before using any pin data, including
 * both address enable and polarity. OLAT must never be copied from GPIO. */
static const char *audit(unsigned c)
{
    const char *e = check(c, MCP_IOCON, 0x3c);
    if (!e) e = check(c, MCP_IPOL, 0);
    if (!e) e = check(c, MCP_GPPU, 0);
    if (!e) e = check(c, MCP_IODIR, direction(c));
    if (!e) e = check(c, MCP_OLAT, PORT(p.high,c));
    if (!e) e = check(c, MCP_GPINTEN, PORT(enabled(),c));
    if (!e) e = check(c, MCP_DEFVAL, PORT(p.watched,c));
    if (!e) e = check(c, MCP_INTCON, PORT(p.watched,c));
    return e;
}

/* Off-state wiring test for the first selected HVOK. No writes to IODIR,
 * GPIO, OLAT, the DAC, or the cathode core, even on cleanup failure. */
const char *diag_hvps_irq(char *out)
{
    if (!hvps_initialized()) return "HVPS_INIT_REQUIRED";
    unsigned wired=hvps_ec_mask(), k=0;
    if (!wired) return "HVPS_EC_REQUIRED";
    while (!(wired & BIT(k))) ++k;
    const unsigned chip=k/3, hvok=BIT(2*(k%3)+1);
    if (!irq_ok) return "HVPS_IRQ_REQUIRED";
    if (hvps_power_held() || hvps_busy()) return "HVPS_ACTIVE";
    const char *e=hvps_job_ready();
    if (e) return e;
    for (unsigned c=0; c<EXP_CHIPS; ++c) {
        e=audit(c);
        if (!e) e=check(c,MCP_INTF,0);
        if (e) return e;
    }
    for (unsigned c=0; c<EXP_CHIPS; ++c) {
        uint8_t level;
        e=get(c,MCP_GPIO,&level);
        if (e) return e;
        if (level & PORT(lines(wired),c)) return "HVPS_NOT_OFF";
    }
    if (hvps_intr_low()) return "HVPS_INTR_ACTIVE";

    mask_irq();
    notified=0;
    chain=-1;
    e=put(chip,MCP_DEFVAL,hvok);
    if (!e) e=put(chip,MCP_INTCON,hvok);
    unsigned before=irq_count;
    if (!e) {
        enable_irq();
        if (notified || hvps_intr_low()) e="HVPS_INTR_ACTIVE";
        else e=put(chip,MCP_GPINTEN,hvok);
    }
    if (!e) {
        XTime start=now_ticks();
        while (!notified && now_ticks()-start < ms(2)) {}
        if (!notified || irq_count-before!=1U) e="HVPS_IRQ_MISSED";
        else if (!hvps_intr_low()) e="HVPS_IRQ_LEVEL";
        else e=check(chip,MCP_INTF,hvok);
    }
    mask_irq();
    notified=0;
    /* Read the capture only after masking the source, then verify the
     * complete off image, including shared INTR. Attempt every cleanup. */
    uint8_t captured=0;
    int bad=put(chip,MCP_GPINTEN,0)!=NULL;
    bad |= get(chip,MCP_INTCAP,&captured)!=NULL;
    bad |= put(chip,MCP_INTCON,0)!=NULL;
    bad |= put(chip,MCP_DEFVAL,0)!=NULL;
    bad |= audit(chip)!=NULL;
    bad |= check(chip,MCP_INTF,0)!=NULL;
    if (bad || hvps_intr_low()) {
        p.fault="HVPS_IRQ_RESTORE";
        p.uncertain=hvps_ec_mask();
        hvps_save_levels(NULL,NULL,p.fault);
        return p.fault;
    }
    if (e) return e;
    if (captured & hvok) return "HVPS_IRQ_CAPTURE";
    chain=1;
    snprintf(out,RESPONSE_SIZE,"OK irq=pass irq_id=%u exp=%u ec=%u intf=0x%02x"
             " intcap=0x%02x restored=1",(unsigned)IRQ,chip+1,k+1,hvok,(unsigned)captured);
    return NULL;
}

/* Disable both sources first. Load a low latch BEFORE driving HVON.
 * Still attempt the other writes and ports if the first readback fails. */
static const char *drive_off(unsigned units)
{
    unsigned bits=lines(units);
    p.watched &= ~bits;
    p.pending &= ~bits;
    p.high &= ~bits;
    p.inputs &= ~bits;
    p.active &= ~units;
    const char *first=NULL;
    for (unsigned c=0; c<EXP_CHIPS; ++c) {
        if (!PORT(bits,c)) continue;
        const char *e = put(c, MCP_GPINTEN, PORT(enabled(),c));
        if (!first) first=e;
        e = put(c, MCP_OLAT, PORT(p.high,c));
        if (!first) first=e;
        /* Never drive an unverified high latch as an output. */
        if (!e) e = put(c, MCP_IODIR, direction(c));
        if (!first) first=e;
        e = put(c, MCP_DEFVAL, PORT(p.watched,c));
        if (!first) first=e;
        e = put(c, MCP_INTCON, PORT(p.watched,c));
        if (!first) first=e;
    }
    return first;
}

/* A bus or image failure invalidates the entire port model. Do not report
 * OFF or re-arm automatically, even if a best-effort shutdown was sent. */
static void fail(const char *error)
{
    mask_irq();
    p.uncertain |= hvps_ec_mask();
    p.low_since = 0;
    p.fault = p.error = error;
    p.phase = IDLE;
    (void)drive_off(hvps_ec_mask());
    hvps_save_levels(NULL, NULL, error);
}

void hvps_live_write_failed(const char *error)
{
    /* Do not replace a trip already being processed by the power owner. */
    if (p.active && !p.fault) fail(error);
}

static void wait_for(enum phase phase, unsigned delay)
{
    p.phase=phase;
    p.deadline=now_ticks()+ms(delay);
}

void hvps_start_on(unsigned mask)
{
    p.selected=p.todo=mask;
    p.error=NULL;
    wait_for(BEGIN,0);
}

void hvps_start_off(unsigned mask)
{
    /* Supersede a whole unfinished list. Never resume its next pulse. */
    if (p.phase!=IDLE) mask |= p.selected;
    p.selected=mask | p.uncertain;
    p.error=NULL;
    wait_for(STOP,0);
}

static const char *stop(unsigned mask, const char *reason)
{
    if (reason) {
        p.tripped |= mask;
        p.fault = p.error = reason;
    }
    p.selected = mask;
    const char *e=drive_off(mask);
    if (!e) wait_for(VERIFY,20);
    return e;
}

static unsigned process_lines(unsigned flags, unsigned levels, XTime now, const char **reason)
{
    unsigned trip=0;
    for (unsigned i=0; i<2*HVPS_ECS; ++i) {
        unsigned b=BIT(i);
        if (!(p.watched & b)) continue;
        if (!(p.pending & b)) {
            if (!(flags & b) && (levels & b)) continue;
            p.pending |= b;
            p.due[i] = now+ms(RETRY_MS);
            p.lows[i]=0;
            if (++p.events[i] > MAX_EVENTS) {
                *reason="HVPS_IRQ_LIMIT";
                trip |= BIT(i/2);
            }
        } else if (now >= p.due[i]) {
            if (levels & b) {
                p.pending &= ~b;
                p.lows[i]=0;
            } else if (++p.lows[i] > MAX_LOW) {
                *reason="HVPS_LINE_LOW";
                trip |= BIT(i/2);
            } else p.due[i]=now+ms(RETRY_MS);
        }
    }
    return trip;
}

/* INTF before INTCAP, then current levels. A second low input can be
 * present even if it wasn't in the first interrupt capture. */
static const char *sample(unsigned *levels)
{
    uint8_t dir[EXP_CHIPS]={0}, gpio[EXP_CHIPS]={0}, flags[EXP_CHIPS]={0};
    unsigned wired=lines(hvps_ec_mask()), fired=0, old=enabled();
    *levels=0;
    for (unsigned c=0; c<EXP_CHIPS; ++c) {
        if (!PORT(wired,c)) continue;
        const char *e=audit(c);
        if (!e) e=get(c,MCP_INTF,&flags[c]);
        if (e) return e;
    }
    for (unsigned c=0; c<EXP_CHIPS; ++c) {
        if (!PORT(wired,c)) continue;
        const char *e=NULL;
        if (flags[c]) {
            uint8_t captured;
            e=get(c,MCP_INTCAP,&captured);
            if (e) return e;
            fired |= (unsigned)(flags[c] | (~captured & PORT(old,c))) << (6*c);
        }
        e=get(c,MCP_GPIO,&gpio[c]);
        if (e) return e;
        dir[c]=direction(c);
        *levels |= (unsigned)(gpio[c] & 0x3fU) << (6*c);
    }
    XTime now=now_ticks();
    const char *reason=NULL;
    unsigned trip=process_lines(fired,*levels,now,&reason);
    if (trip && p.phase!=IDLE) trip |= p.selected;
    for (unsigned c=0; c<EXP_CHIPS; ++c) {
        /* stop() updates shared GPINTEN on the tripped chips. Still
         * apply new pending/recovered sources on every other chip. */
        if (PORT(lines(trip),c) || !PORT(old ^ enabled(),c)) continue;
        const char *e=put(c,MCP_GPINTEN,PORT(enabled(),c));
        if (e) return e;
    }
    if (trip) return stop(trip,reason);
    p.audit=now+ms(AUDIT_MS);
    hvps_save_levels(dir,gpio,NULL);
    return NULL;
}

static const char *arm(unsigned k, unsigned code)
{
    unsigned c=k/3, shift=2*k;
    /* Code 1 keeps the legacy HVON-only policy for this entire ON cycle.
     * Later HVOK transitions must not silently change the protection. */
    p.watched |= code << shift;
    p.events[shift]=p.events[shift+1]=0;
    p.lows[shift]=p.lows[shift+1]=0;
    const char *e=put(c,MCP_DEFVAL,PORT(p.watched,c));
    if (!e) e=put(c,MCP_INTCON,PORT(p.watched,c));
    if (!e) e=put(c,MCP_GPINTEN,PORT(enabled(),c));
    if (!e) {
        p.active |= BIT(k);
        wait_for(CHECK,10);
    }
    return e;
}

static const char *advance(unsigned levels)
{
    unsigned k=p.unit, c=k/3, on=BIT(2*k);
    const char *e=NULL;
    switch (p.phase) {
    case BEGIN:
        if (p.pending) { wait_for(p.phase,RETRY_MS); break; }
        for (k=0; k<HVPS_ECS && !(p.todo & BIT(k)); ++k) {}
        if (k==HVPS_ECS) return "HVPS_EC";
        p.unit=k;
        p.pulses=0;
        e=drive_off(BIT(k));
        if (!e) wait_for(DISCHARGE,10);
        break;
    case DISCHARGE:
        if (levels & PAIR(k)) return stop(p.selected,"HVPS_NOT_OFF");
        if (hvps_intr_low()) return stop(p.selected,"HVPS_INTR_ACTIVE");
        if (p.pending) { wait_for(p.phase,RETRY_MS); break; }
        const uint32_t manual=0x3ffffU;
        e=hvps_cathode_ready(&manual);
        if (e) return e;
        p.high |= on;
        p.inputs &= ~on;
        e=put(c,MCP_OLAT,PORT(p.high,c));
        if (!e) e=put(c,MCP_IODIR,direction(c));
        if (!e) {
            ++p.pulses;
            wait_for(PULSE,10);
        }
        break;
    case PULSE:
        p.inputs |= on;
        e=put(c,MCP_IODIR,direction(c));
        if (!e) wait_for(RELEASE,5);
        break;
    case RELEASE:
        if (levels & on) wait_for(SETTLE,100);
        else if (p.pulses>=MAX_PULSES || (levels & (on<<1)))
            return stop(p.selected,"HVPS_NO_HVON");
        else wait_for(DISCHARGE,0);
        break;
    case SETTLE:
        if (!(levels & on)) return stop(p.selected,"HVPS_NO_HVON");
        e=arm(k,(levels>>(2*k)) & 3U);
        break;
    case CHECK:
        if (p.pending) { wait_for(p.phase,RETRY_MS); break; }
        p.todo &= ~BIT(k);
        if (p.todo) wait_for(BEGIN,0);
        else p.phase=IDLE;
        break;
    case VERIFY:
        if (levels & lines(p.selected)) return "HVPS_OFF_UNCONFIRMED";
        p.uncertain &= ~p.selected;
        if (!p.error) p.tripped &= ~p.selected;
        if (!p.tripped && !p.uncertain) p.fault=NULL;
        p.phase=IDLE;
        break;
    default:
        break;
    }
    return e;
}

static int poll_due(XTime now)
{
    if (p.phase!=IDLE && now>=p.deadline) return 1;
    if (now>=p.audit || notified || hvps_intr_low()) return 1;
    for (unsigned i=0; i<2*HVPS_ECS; ++i)
        if ((p.pending & BIT(i)) && now>=p.due[i]) return 1;
    return 0;
}

void hvps_power_service(void)
{
    if (p.phase==IDLE && !p.active) return;
    if (!poll_due(now_ticks())) return;
    mask_irq();
    notified=0;
    unsigned levels=0;
    const char *e=NULL;
    if (p.phase==STOP) e=stop(p.selected,NULL);
    else {
        if (p.active && p.phase!=VERIFY) e=hvps_cathode_ready(&p.cathode);
        if (!e) e=sample(&levels);
        if (!e && p.phase!=IDLE && now_ticks()>=p.deadline) e=advance(levels);
    }
    if (e) { fail(e); return; }
    if (p.phase!=IDLE) hvps_save_levels(NULL,NULL,"HVPS_TRANSITION");
    if ((p.active || p.phase!=IDLE) && hvps_intr_low()) {
        /* Allow the filtered input to settle. Don't spin in a level ISR
         * when the bus or an unexpected expander holds the wire low. */
        XTime now=now_ticks();
        if (!p.low_since) p.low_since=now;
        if (now-p.low_since >= ms(RETRY_MS)) fail("HVPS_INTR_STUCK");
    } else {
        p.low_since=0;
        if (p.active) enable_irq();
    }
}

int hvps_power_done(const char **error)
{
    if (p.phase!=IDLE) return 0;
    *error=p.error;
    return 1;
}

void hvps_power_status(const unsigned *ec, unsigned count, char *out)
{
    size_t n=strlen(out);
    snprintf(out+n, RESPONSE_SIZE-n,
             " active=0x%03x pending=0x%05x tripped=0x%03x unconfirmed=0x%03x"
             " fault=%s irq_count=%u",p.active,p.pending,p.tripped,p.uncertain,
             p.fault ? p.fault : "none",irq_count);
    for (unsigned i=0; i<count; ++i) {
        unsigned k=ec[i]-1, b=2*k, mode=(p.watched>>b)&3U;
        if (!(hvps_ec_mask() & BIT(k))) continue;
        n=strlen(out);
        snprintf(out+n, RESPONSE_SIZE-n,
                 " ec%u_protection=%s ec%u_hvon_events=%u ec%u_hvok_events=%u",
                 k+1, (p.uncertain & BIT(k)) ? "unknown" :
                      mode==3 ? "hvon_hvok" : mode==1 ? "hvon_only" : "none",
                 k+1,p.events[b], k+1,p.events[b+1]);
    }
}
#endif
