/* Fixed expander setup at boot. Only an explicit job sends DAC codes. */
#include "hvps_power.h"
#include <stdio.h>
#include <string.h>

#if AR_HAVE_HVPS
/* Set explicitly by the operator after every ELF start. A zero value means
 * the wiring is unspecified, never a request to probe floating inputs. */
static unsigned connected_ecs;
unsigned hvps_ec_mask(void) { return connected_ecs; }

#define CATH_BASE XPAR_AXI_CATHODE_CTRL_BD_0_BASEADDR
#define HK_BASE   XPAR_HV_HK_BD_0_BASEADDR
enum {
    CATH_SW = 0x00, CATH_ADCV = 0x04, CATH_CTRL = 0x08,
    CATH_GTU_WIDTH = 0x18, CATH_DIVIDER = 0x30, CATH_MASK = 0x3ffffU,
    HK_START = 0x00, HK_READY = 0x04, HK_EXP_NOT_DAC = 0x08, HK_INTR_LEVEL = 0x0c,
    HK_DATA1 = 0x10, HK_DATAOUT = 0x14, HK_DATA2 = 0x18, HK_DATA3 = 0x1c
};

/* READY is multiplexed by EXP_NOT_DAC. Keep selection and data stable
 * throughout each frame. Expander sessions only need DATA1. */
static int spi_locked;
static const unsigned spi_regs[] = {
    HK_EXP_NOT_DAC, HK_DATA1, HK_DATA2, HK_DATA3
};
enum { SPI_WORDS = sizeof spi_regs / sizeof spi_regs[0] };
enum spi_target { SPI_EXP, SPI_DAC, SPI_POWER };
struct spi_session {
    unsigned words;
    uint32_t start, saved[SPI_WORDS];
};

static int spi_idle(void)
{
    return !(Xil_In32(HK_BASE + HK_START) & 1U) && (Xil_In32(HK_BASE + HK_READY) & 1U);
}

static const char *spi_frame(const struct spi_session *s, unsigned exp,
                             const uint32_t data[3], unsigned *us)
{
    for (unsigned i=0; i<s->words; ++i) {
        UINTPTR reg = HK_BASE + spi_regs[i];
        uint32_t value = i ? data[i-1] : ((s->saved[0] & ~1U) | exp);
        Xil_Out32(reg, value);
        if (Xil_In32(reg) != value) return "HVPS_SPI_SETUP";
        if (!i && !spi_idle()) return "HVPS_SPI_BUSY";
    }
    if (!spi_idle()) return "HVPS_SPI_BUSY";
    /* spi_if.vhd waits for START high and then low before dropping READY.
     * Poll on the PS immediately after the falling edge, without logging. */
    Xil_Out32(HK_BASE + HK_START, s->start | 1U);
    XTime begin = now_ticks();
    Xil_Out32(HK_BASE + HK_START, s->start);
    int busy_seen = 0;
    const XTime ticks_per_second = COUNTS_PER_SECOND;
    const XTime limit = (ticks_per_second + 4999ULL) / 5000ULL;  /* 200 us */
    for (unsigned poll=0; poll<4096; ++poll) {
        unsigned ready = Xil_In32(HK_BASE + HK_READY) & 1U;
        XTime elapsed = now_ticks() - begin;
        if (elapsed >= limit) break;
        if (!ready) busy_seen = 1;
        else if (busy_seen) {
            if (us) *us = (unsigned)((elapsed * 1000000ULL + ticks_per_second/2) / ticks_per_second);
            return NULL;
        }
    }
    if (!busy_seen) return exp ? "HVPS_EXP_UNCONFIRMED" : "HVPS_DAC_UNCONFIRMED";
    return exp ? "HVPS_EXP_TIMEOUT" : "HVPS_DAC_TIMEOUT";
}

static const char *hvps_spi_ready(void)
{
    if (spi_locked) return "HVPS_SPI_LOCKED";
    if (diag_busy() || (gen_rd(GEN_STATUS) & 1U)) return "BUSY";
    for (unsigned i=0; i<channel_count; ++i) {
        struct channel *c = &channels[i];
        if (c->enabled || c->stopping || c->active >= 0 || c->used || c->fault) return "BUSY";
        unsigned state = rd(c,CAP_STATUS) & 15U;
        if (state != CAP_STATE_IDLE && state != CAP_STATE_END) return "BUSY";
    }
    return spi_idle() ? NULL : "HVPS_SPI_BUSY";
}

static const char *spi_begin(struct spi_session *s, enum spi_target target)
{
    /* OFF and protection must still work during capture and faults. */
    const char *error;
    if (target == SPI_POWER)
        error = spi_locked ? "HVPS_SPI_LOCKED" : !spi_idle() ? "HVPS_SPI_BUSY" : NULL;
    else error = target == SPI_DAC ? hvps_job_ready() : hvps_spi_ready();
    if (error) return error;
    /* The lab SPI test switches from EXP to DAC within a single session. */
    s->words = (target == SPI_DAC || ARAGATZ_HVPS_LAB) ? SPI_WORDS : 2;
    s->start = Xil_In32(HK_BASE + HK_START);
    if (s->start & 1U) return "HVPS_SPI_BUSY";
    for (unsigned i=0; i<s->words; ++i) s->saved[i] = Xil_In32(HK_BASE + spi_regs[i]);
    return NULL;
}

static const char *spi_end(const struct spi_session *s, const char *error)
{
    /* A stuck engine may still be using the parallel inputs. Never switch
     * the mux or issue another START while its state is uncertain. */
    if (!spi_idle()) {
        spi_locked = 1;
        return error ? error : "HVPS_SPI_LOCKED";
    }
    /* Restore data first and selector last. START is already low. */
    for (unsigned i=s->words; i>0; --i) Xil_Out32(HK_BASE + spi_regs[i-1], s->saved[i-1]);
    int restored = Xil_In32(HK_BASE + HK_START) == s->start;
    for (unsigned i=0; i<s->words; ++i)
        if (Xil_In32(HK_BASE + spi_regs[i]) != s->saved[i]) restored = 0;
    if (!restored || !spi_idle()) {
        spi_locked = 1;
        return "HVPS_SPI_RESTORE";
    }
    return error;
}

#if ARAGATZ_HVPS_LAB
const char *diag_hvps_spi(char *out)
{
    struct spi_session s;
    const char *error = spi_begin(&s, SPI_DAC);
    if (error) return error;
    unsigned exp_us = 0, dac_us = 0;
    error = spi_frame(&s, 1, (uint32_t[]){0x410000U, 0, 0}, &exp_us);
    if (!error) error = spi_frame(&s, 0, (uint32_t[]){0, 0, 0}, &dac_us);
    error = spi_end(&s, error);
    if (error) return error;
    snprintf(out, RESPONSE_SIZE,
             "OK spi=pass exp_ready=1-0-1 exp_us=%u dac_ready=1-0-1 dac_us=%u"
             " restored=1 hvon=unknown hvok=unknown", exp_us, dac_us);
    return NULL;
}
#endif

static const char *exp_read(const struct spi_session *s, unsigned chip,
                            unsigned addr, uint8_t *value)
{
    unsigned opcode = 0x41U + 2U*chip;
    uint32_t data[3] = {(opcode << 16) | (addr << 8) | 0xffU, 0, 0};
    const char *error = spi_frame(s, 1, data, NULL);
    if (!error) *value = Xil_In32(HK_BASE + HK_DATAOUT) & 0xffU;
    return error;
}

/* Keep EXP1 IODIR first (the final read of hv_cath expIni), then check
 * the complete non-clearing snapshot on all addresses. Never read GPIO
 * or INTCAP here. The first two entries also serve --expanders. */
static const struct { unsigned addr; const char *name; uint8_t expected; } exp_regs[] = {
    {MCP_IODIR, "iodir", 0x2a}, {MCP_IOCON, "iocon", 0x3c}, {MCP_IPOL, "ipol", 0},
    {MCP_GPINTEN, "gpinten", 0}, {MCP_DEFVAL, "defval", 0}, {MCP_INTCON, "intcon", 0},
    {MCP_GPPU, "gppu", 0}, {MCP_INTF, "intf", 0}, {MCP_OLAT, "olat", 0}
};
enum { REG_COUNT = sizeof exp_regs / sizeof exp_regs[0] };

static struct {
    int attempted;
    const char *error;
    unsigned frames, chip, reg;
    uint8_t actual;
    int mismatch;
} boot_exp;

void hvps_boot_init(void)
{
    /* hv_cath main calls expIni(), not InitHV(). Disable address decoding
     * at each possible address, send the common setup via 0x40, then
     * restore HAEN. Load zero into the latches BEFORE driving HVON low.
     * This applies to the whole port, including GP6 and GP7. */
    static const uint32_t writes[] = {
        0x400534, 0x420534, 0x440534,                 /* IOCON, HAEN=0 */
        0x400100, 0x400200, 0x400300, 0x400400,     /* IPOL .. INTCON */
        0x400900, 0x400a00, 0x40002a, 0x400600,     /* GPIO OLAT IODIR GPPU */
        0x40053c                                     /* IOCON, HAEN=1 */
    };
    if (boot_exp.attempted || !control_ready()) return;
    boot_exp.attempted = 1;
    struct spi_session s;
    const char *error = spi_begin(&s, SPI_EXP);
    if (error) {
        boot_exp.error = error;
        return;
    }
    for (unsigned i=0; !error && i<sizeof writes/sizeof writes[0]; ++i) {
        const uint32_t data[3] = {writes[i], 0, 0};
        error = spi_frame(&s, 1, data, NULL);
        if (!error) ++boot_exp.frames;
    }
    for (unsigned chip=0; !error && chip<EXP_CHIPS; ++chip) {
        for (unsigned i=0; !error && i<REG_COUNT; ++i) {
            uint8_t value;
            error = exp_read(&s, chip, exp_regs[i].addr, &value);
            if (error) break;
            ++boot_exp.frames;
            if (value != exp_regs[i].expected) {
                boot_exp.mismatch = 1;
                boot_exp.chip = chip+1;
                boot_exp.reg = i;
                boot_exp.actual = value;
                error = "READBACK";
            }
        }
    }
    /* Restore the controller only. Do not retry or undo expander writes. */
    boot_exp.error = spi_end(&s, error);
}

void append_hvps_init(char *out)
{
    const char *state = !boot_exp.attempted ? "skipped" : boot_exp.error ? "failed" : "ok";
    size_t n = strlen(out);
    snprintf(out+n, RESPONSE_SIZE-n, " hvps_init=%s hvps_init_frames=%u hvps_init_error=%s",
             state, boot_exp.frames, boot_exp.error ? boot_exp.error : "none");
    if (boot_exp.mismatch) {
        n = strlen(out);
        snprintf(out+n, RESPONSE_SIZE-n,
                 " hvps_init_exp=%u hvps_init_reg=%s hvps_init_read=0x%02x hvps_init_expected=0x%02x",
                 boot_exp.chip, exp_regs[boot_exp.reg].name, (unsigned)boot_exp.actual,
                 (unsigned)exp_regs[boot_exp.reg].expected);
    }
#if !ARAGATZ_HVPS_LAB
    hvps_irq_info(out);
#endif
}

const char *diag_hvps_expanders(int snapshot, char *out)
{
    const unsigned count = snapshot ? REG_COUNT : 2;
    uint8_t value[EXP_CHIPS][REG_COUNT];
    struct spi_session s;
    const char *error = spi_begin(&s, SPI_EXP);
    if (error) return error;
    for (unsigned chip=0; chip<EXP_CHIPS; ++chip) {
        for (unsigned i=0; i<count; ++i) {
            error = exp_read(&s, chip, exp_regs[i].addr, &value[chip][i]);
            if (error) return spi_end(&s, error);
        }
    }
    error = spi_end(&s, NULL);
    if (error) return error;

    int n = snprintf(out, RESPONSE_SIZE, "OK frames=%u restored=1", EXP_CHIPS*count);
    if (n < 0 || (size_t)n >= RESPONSE_SIZE) return "RESPONSE_SIZE";
    size_t used = (size_t)n;
    for (unsigned chip=0; chip<EXP_CHIPS; ++chip) {
        for (unsigned i=0; i<count; ++i) {
            n = snprintf(out+used, RESPONSE_SIZE-used, " exp%u_%s=0x%02x",
                         chip+1, exp_regs[i].name, (unsigned)value[chip][i]);
            if (n < 0 || (size_t)n >= RESPONSE_SIZE-used) return "RESPONSE_SIZE";
            used += (size_t)n;
        }
    }
    n = snprintf(out+used, RESPONSE_SIZE-used, " hvon=unknown hvok=unknown");
    if (n < 0 || (size_t)n >= RESPONSE_SIZE-used) return "RESPONSE_SIZE";
    return NULL;
}

struct gpio_sample {
    uint8_t iodir, ipol, gpio;
};

static const char *gpio_check(const struct spi_session *s, unsigned chip,
                              struct gpio_sample *sample)
{
    uint8_t iocon, enabled, pending;
    const char *error = exp_read(s, chip, MCP_IOCON, &iocon);
    if (error) return error;
    /* Require hardware addressing and open drain on the shared INTR line.
     * Reserved bits must read zero. Reject a stuck MISO in either state. */
    if ((iocon & 0x0cU) != 0x0cU || (iocon & 0xc1U)) return "HVPS_GPIO_IOCON";
    error = exp_read(s, chip, MCP_IODIR, &sample->iodir);
    if (!error) error = exp_read(s, chip, MCP_IPOL, &sample->ipol);
    if (!error) error = exp_read(s, chip, MCP_GPINTEN, &enabled);
    if (error) return error;
    if (enabled) return "HVPS_GPIO_IRQ_ENABLED";
    error = exp_read(s, chip, MCP_INTF, &pending);
    if (error) return error;
    return pending ? "HVPS_GPIO_PENDING" : NULL;
}

static unsigned pin_levels(const struct gpio_sample *sample)
{
    /* Undo IPOL only on inputs. Output readback already reflects the pin. */
    return sample->gpio ^ (sample->ipol & sample->iodir);
}

static const char *pin_level(const struct gpio_sample *sample, unsigned bit)
{
    unsigned mask = 1U << bit;
    unsigned high = pin_levels(sample) & mask;
    if (sample->iodir & mask) return high ? "in1" : "in0";
    return high ? "out1" : "out0";
}

static const char *read_gpio(struct gpio_sample samples[EXP_CHIPS])
{
    struct spi_session s;
    const char *error = spi_begin(&s, SPI_EXP);
    if (error) return error;
    if (!(Xil_In32(HK_BASE + HK_INTR_LEVEL) & 1U)) return "HVPS_INTR_ACTIVE";

    /* GPIO acknowledges an interrupt. Check ALL addresses before the first
     * GPIO read, without relying on a previous snapshot or the wiring mask. */
    for (unsigned chip=0; chip<EXP_CHIPS; ++chip) {
        error = gpio_check(&s, chip, &samples[chip]);
        if (error) return spi_end(&s, error);
    }
    for (unsigned chip=0; chip<EXP_CHIPS; ++chip) {
        if (!(Xil_In32(HK_BASE + HK_INTR_LEVEL) & 1U))
            return spi_end(&s, "HVPS_INTR_ACTIVE");
        error = exp_read(&s, chip, MCP_GPIO, &samples[chip].gpio);
        if (error) return spi_end(&s, error);
    }
    if (!(Xil_In32(HK_BASE + HK_INTR_LEVEL) & 1U)) error = "HVPS_INTR_ACTIVE";
    return spi_end(&s, error);
}

#if !ARAGATZ_HVPS_LAB
/* The two-bit code is a digital observation, not a voltage measurement. */
static const char *format_ec_status(char *out, const struct gpio_sample *samples,
                                    const unsigned *ec, unsigned count)
{
    static const char *const labels[] = {"off", "on_not_ok", "unexpected", "on_ok"};
    size_t used = strlen(out);
    for (unsigned i=0; i<count; ++i) {
        unsigned id = ec[i], k = id-1U, shift = 2U*(k%3U);
        int n;
        if (!connected_ecs) {
            n = snprintf(out+used, RESPONSE_SIZE-used, " ec%u=unknown", id);
        } else if (!(connected_ecs & (1U<<k))) {
            n = snprintf(out+used, RESPONSE_SIZE-used, " ec%u=not_connected", id);
        } else if (!samples) {
            n = snprintf(out+used, RESPONSE_SIZE-used, " ec%u=unknown", id);
        } else {
            const struct gpio_sample *v = &samples[k/3U];
            unsigned code = (pin_levels(v)>>shift) & 3U;
            n = snprintf(out+used, RESPONSE_SIZE-used,
                         " ec%u=%s ec%u_code=%u ec%u_hvon_pin=%s ec%u_hvok_pin=%s",
                         id, labels[code], id, code, id, pin_level(v,shift),
                         id, pin_level(v,shift+1U));
        }
        if (n < 0 || (size_t)n >= RESPONSE_SIZE-used) return "RESPONSE_SIZE";
        used += (size_t)n;
    }
    return NULL;
}

/* Only the guarded diagnostic and the power owner can publish samples. */
static struct {
    struct gpio_sample samples[EXP_CHIPS];
    unsigned sequence;
    XTime acquired;
    const char *error;
} gpio_cache;

int hvps_initialized(void) { return boot_exp.attempted && !boot_exp.error; }
int hvps_intr_low(void) { return !(Xil_In32(HK_BASE + HK_INTR_LEVEL) & 1U); }

const char *hvps_exp_access(unsigned chip, unsigned addr, uint8_t *value, int write)
{
    struct spi_session s;
    const char *error = spi_begin(&s, SPI_POWER);
    if (error) return error;
    if (write) {
        uint32_t data[3] = {((0x40U+2U*chip)<<16) | (addr<<8) | *value, 0, 0};
        error = spi_frame(&s, 1, data, NULL);
    } else error = exp_read(&s, chip, addr, value);
    return spi_end(&s, error);
}

void hvps_save_levels(const uint8_t *dir, const uint8_t *gpio, const char *error)
{
    gpio_cache.error = error;
    if (error) return;
    for (unsigned i=0; i<EXP_CHIPS; ++i)
        gpio_cache.samples[i] = (struct gpio_sample){dir[i], 0, gpio[i]};
    gpio_cache.acquired = now_ticks();
    if (!++gpio_cache.sequence) ++gpio_cache.sequence;
}

const char *hvps_gpio_status(const unsigned *ec, unsigned count, char *out)
{
    unsigned valid = gpio_cache.sequence && !gpio_cache.error;
    char age[24] = "unknown";
    if (valid) {
        XTime elapsed = now_ticks() - gpio_cache.acquired;
        XTime hz = COUNTS_PER_SECOND;
        /* Split before multiplying so long uptimes do not wrap at 400 MHz. */
        unsigned long long ms = (elapsed/hz)*1000ULL + (elapsed%hz)*1000ULL/hz;
        snprintf(age, sizeof age, "%llu", ms);
    }
    int n = snprintf(out, RESPONSE_SIZE,
                     "OK source=gpio_cache valid=%u sample_id=%u age_ms=%s error=%s hvps_ec_mask=0x%03x",
                     valid, gpio_cache.sequence, age, !connected_ecs ? "HVPS_EC_REQUIRED" :
                     gpio_cache.error ? gpio_cache.error : "none",
                     hvps_ec_mask());
    if (n < 0 || (size_t)n >= RESPONSE_SIZE) return "RESPONSE_SIZE";
    return format_ec_status(out, valid ? gpio_cache.samples : NULL, ec, count);
}
#endif

const char *hvps_init_ecs(unsigned mask, char *out)
{
    if (!mask || mask >= (1U << HVPS_ECS)) return "HVPS_EC";
    if (hvps_busy()) return "BUSY";
#if !ARAGATZ_HVPS_LAB
    if (!hvps_initialized()) return "HVPS_INIT_REQUIRED";
    if (hvps_power_held()) return "HVPS_ACTIVE";
    const char *blocked = hvps_config_interlock();
    if (blocked) return blocked;
#endif
    const char *error = hvps_spi_ready();
    if (error) return error;
    if (mask != connected_ecs) {
#if !ARAGATZ_HVPS_LAB
        memset(&gpio_cache, 0, sizeof gpio_cache);
        hvps_wiring_changed();
#endif
        connected_ecs = mask;
    }
    snprintf(out, RESPONSE_SIZE, "OK hvps_ec_mask=0x%03x", connected_ecs);
    return NULL;
}

static const char *format_gpio(const struct gpio_sample *samples, char *out)
{
    const unsigned connected = hvps_ec_mask();
    int n = snprintf(out, RESPONSE_SIZE, "OK frames=18 restored=1 hvps_ec_mask=0x%03x", connected);
    if (n < 0 || (size_t)n >= RESPONSE_SIZE) return "RESPONSE_SIZE";
    size_t used = (size_t)n;
    for (unsigned chip=0; chip<EXP_CHIPS; ++chip) {
        const struct gpio_sample *v = &samples[chip];
        unsigned id = chip+1;
        n = snprintf(out+used, RESPONSE_SIZE-used,
                     " exp%u_gpio=0x%02x exp%u_iodir=0x%02x exp%u_ipol=0x%02x",
                     id, (unsigned)v->gpio, id, (unsigned)v->iodir, id, (unsigned)v->ipol);
        if (n < 0 || (size_t)n >= RESPONSE_SIZE-used) return "RESPONSE_SIZE";
        used += (size_t)n;
    }
    for (unsigned ec=0; ec<HVPS_ECS; ++ec) {
        const struct gpio_sample *v = &samples[ec/3];
        unsigned bit = 2*(ec%3);
        if (connected & (1U << ec))
            n = snprintf(out+used, RESPONSE_SIZE-used, " ec%u_hvon_pin=%s ec%u_hvok_pin=%s",
                         ec+1, pin_level(v, bit), ec+1, pin_level(v, bit+1));
        else
            n = snprintf(out+used, RESPONSE_SIZE-used, " ec%u=not_connected", ec+1);
        if (n < 0 || (size_t)n >= RESPONSE_SIZE-used) return "RESPONSE_SIZE";
        used += (size_t)n;
    }
    return NULL;
}

const char *diag_hvps_gpio(char *out)
{
#if !ARAGATZ_HVPS_LAB
    if (!connected_ecs) return "HVPS_EC_REQUIRED";
#endif
    struct gpio_sample samples[EXP_CHIPS];
    const char *error = read_gpio(samples);
    if (!error) error = format_gpio(samples, out);
#if !ARAGATZ_HVPS_LAB
    /* Never present partial data or an older successful read after failure. */
    gpio_cache.error = error;
    if (!error) {
        memcpy(gpio_cache.samples, samples, sizeof samples);
        gpio_cache.acquired = now_ticks();
        if (!++gpio_cache.sequence) ++gpio_cache.sequence;
    }
#endif
    return error;
}

/* Recheck before each DAC frame and the cathode write, even in a mixed
 * job. The disconnected lab has no expanders or driven interrupt line.
 * Never read GPIO here: that could acknowledge an interrupt. */
const char *hvps_job_ready(void)
{
#if !ARAGATZ_HVPS_LAB
    if (!boot_exp.attempted || boot_exp.error) return "HVPS_INIT_REQUIRED";
    if (!connected_ecs) return "HVPS_EC_REQUIRED";
    if (!(Xil_In32(HK_BASE + HK_INTR_LEVEL) & 1U)) return "HVPS_INTR_ACTIVE";
#endif
    return hvps_spi_ready();
}

const char *hvps_dac_frame(unsigned row, const uint16_t dac[HVPS_ECS])
{
    /* hv_cath setDacValue_list: DATA1/2/3 carry EC1/4/7, then 2/5/8,
     * then 3/6/9. These are write-and-update commands, NOT the NOP test. */
    if (row >= 3) return "RANGE";
    uint32_t data[3];
    for (unsigned chip=0; chip<3; ++chip) {
        uint32_t code = dac[row + 3*chip];
        if (code > 4095) return "RANGE";
        data[chip] = ((0x30U | (1U << row)) << 16) | (code << 4);
    }
    struct spi_session s;
    const char *error = spi_begin(&s, SPI_DAC);
    if (error) return error;
    error = spi_frame(&s, 0, data, NULL);
    return spi_end(&s, error);
}

/* Manual profile from hv_cath at 200 MHz. HV_v2 has no AXI done bit.
 * The divider runs continuously after the first explicit full load. */
enum { MANUAL_WIDTH = 3, MANUAL_DIVIDER = 9 };

const char *hvps_cathode_ready(const uint32_t *previous)
{
    if (Xil_In32(CATH_BASE + CATH_ADCV) & 1U) return "HVPS_ADCV_ACTIVE";
    if (Xil_In32(CATH_BASE + CATH_CTRL) & 3U) return "HVPS_CATHODE_BUSY";
    unsigned width = Xil_In32(CATH_BASE + CATH_GTU_WIDTH) & 31U;
    unsigned divider = Xil_In32(CATH_BASE + CATH_DIVIDER) & 0xffffU;
    if (previous && (!divider || (Xil_In32(CATH_BASE + CATH_SW) & CATH_MASK) != *previous))
        return "HVPS_CATHODE_CHANGED";
    if (!divider && !width) return NULL;
    if (width != MANUAL_WIDTH || (divider && divider != MANUAL_DIVIDER))
        return "HVPS_CATHODE_TIMING";
    return NULL;
}

static int cathode_set(unsigned offset, uint32_t mask, uint32_t value)
{
    UINTPTR addr = CATH_BASE + offset;
    uint32_t next = (Xil_In32(addr) & ~mask) | value;
    Xil_Out32(addr, next);
    return Xil_In32(addr) == next;
}

const char *hvps_cathode_write(uint32_t word, const uint32_t *previous)
{
    if (word & ~CATH_MASK) return "RANGE";
    const char *error = hvps_job_ready();
    if (!error) error = hvps_cathode_ready(previous);
    if (error) return error;
    int stopped = !(Xil_In32(CATH_BASE + CATH_DIVIDER) & 0xffffU);
    if (stopped && !cathode_set(CATH_GTU_WIDTH, 31U, MANUAL_WIDTH))
        return "HVPS_CATHODE_WIDTH";
    if (!cathode_set(CATH_SW, CATH_MASK, word)) return "HVPS_CATHODE_DATA";

    /* Capture of command_in_1 uses PDM_CLK even when the divider is zero.
     * Clear TRANSMIT even on failed readback. Never pulse ADCV reset. */
    int high = cathode_set(CATH_CTRL, 1U, 1U);
    if (!cathode_set(CATH_CTRL, 1U, 0U)) return "HVPS_CATHODE_RELEASE";
    if (!high) return "HVPS_CATHODE_TRANSMIT";
    if (stopped && !cathode_set(CATH_DIVIDER, 0xffffU, MANUAL_DIVIDER))
        return "HVPS_CATHODE_DIVIDER";
    return NULL;
}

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
    unsigned word = Xil_In32(CATH_BASE + CATH_SW) & CATH_MASK;
    unsigned transmit = Xil_In32(CATH_BASE + CATH_CTRL) & 1U;
    snprintf(out, RESPONSE_SIZE,
             "OK cath_base=0x%08x hk_base=0x%08x ready=%u spi_target=%s intr_level=%u"
             " adcv=%u gtu_width=%u divider=%u hvon=unknown hvok=unknown"
             " cathode_word=0x%05x transmit=%u%s",
             (unsigned)CATH_BASE, (unsigned)HK_BASE, ready, exp ? "exp" : "dac",
             intr, adcv, width, divider, word, transmit, test_axi ? " axi=pass restored=1" : "");
    append_hvps_init(out);
    return NULL;
}
#else
const char *diag_hvps_gpio(char *out)
{
    (void)out;
    return "HVPS_UNAVAILABLE";
}

const char *diag_hvps_expanders(int snapshot, char *out)
{
    (void)snapshot;
    (void)out;
    return "HVPS_UNAVAILABLE";
}

const char *diag_hvps(int test_axi, char *out)
{
    (void)test_axi;
    (void)out;
    return "HVPS_UNAVAILABLE";
}
#endif
