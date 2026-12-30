/* DAC jobs share one nine-code image. Manual cathode output is lab-only. */
#include "control.h"
#if AR_HAVE_HVPS
#include <stdio.h>
#include <string.h>

/* Decimal, comma-separated, no empty tokens, no truncation on overflow. */
static unsigned numbers(const char *s, unsigned limit, unsigned digits, unsigned *out)
{
    unsigned count = 0;
    for (;;) {
        unsigned value = 0, length = 0;
        while (*s >= '0' && *s <= '9') {
            if (++length > digits) return 0;
            value = value * 10U + (unsigned)(*s++ - '0');
        }
        if (!length || value > limit || count == HVPS_ECS) return 0;
        out[count++] = value;
        if (!*s) return count;
        if (*s++ != ',') return 0;
    }
}

static unsigned hvps_select_ec(const char *selector, unsigned *ec, unsigned *selected)
{
    unsigned count, mask = 0;
    if (!strcmp(selector, "all")) {
        count = HVPS_ECS;
        for (unsigned i=0; i<count; ++i) ec[i] = i+1;
    } else {
        count = numbers(selector, HVPS_ECS, 1, ec);
        if (!count) return 0;
    }
    for (unsigned i=0; i<count; ++i) {
        if (!ec[i] || (mask & (1U<<(ec[i]-1)))) return 0;
        mask |= 1U<<(ec[i]-1);
    }
    *selected = mask;
    return count;
}

enum { DAC = 1U, CATHODE = 2U, ALL_ECS = (1U<<HVPS_ECS)-1U };
enum phase {
    IDLE, SEND_DAC,
#if ARAGATZ_HVPS_LAB
    WRITE_CATHODE, CHECK_CATHODE,
#endif
};

struct image {
    uint16_t dac[HVPS_ECS];
    uint32_t cathode;
};
struct result {
    unsigned id;
    const char *state, *error;
};
static struct image saved;
static unsigned valid;
#if ARAGATZ_HVPS_LAB
static struct result last[HVPS_ECS];
#endif
static struct {
    struct result result;
    unsigned mask, fields, frames;
    enum phase phase;
    struct image next;
    XTime written_at;
} job;

int hvps_busy(void)
{
    return job.phase != IDLE;
}

static void snapshot(int config, const unsigned *ec, unsigned count, char *out)
{
    const struct result *r = &job.result;
    unsigned dac_known = !!(valid & DAC);
#if ARAGATZ_HVPS_LAB
    unsigned cathode_known = !!(valid & CATHODE);
    snprintf(out, RESPONSE_SIZE, "OK id=%u result=%s frames=%u dac_known=%u cathode_known=%u error=%s",
             r->id, r->state ? r->state : "idle", job.frames, dac_known, cathode_known,
             r->error ? r->error : "none");
#else
    snprintf(out, RESPONSE_SIZE, "OK id=%u result=%s frames=%u dac_known=%u error=%s",
             r->id, r->state ? r->state : "idle", job.frames, dac_known,
             r->error ? r->error : "none");
#endif
    for (unsigned i=0; i<count; ++i) {
        unsigned num = ec[i], k = num-1;
        size_t used = strlen(out);
        if (config) {
            if (dac_known)
                snprintf(out+used, RESPONSE_SIZE-used, " ec%u_dac=%u", num, (unsigned)saved.dac[k]);
            else
                snprintf(out+used, RESPONSE_SIZE-used, " ec%u_dac=unknown", num);
        }
#if ARAGATZ_HVPS_LAB
        else {
            const struct result *entry = &last[k];
            snprintf(out+used, RESPONSE_SIZE-used,
                     " ec%u_id=%u ec%u_result=%s ec%u_error=%s"
                     " ec%u_hvon=unknown ec%u_hvok=unknown ec%u_age_ms=unknown",
                     num, entry->id, num, entry->state ? entry->state : "idle",
                     num, entry->error ? entry->error : "none", num, num, num);
        }
#endif
    }
#if ARAGATZ_HVPS_LAB
    if (config) for (unsigned i=0; i<count; ++i) {
        unsigned num = ec[i], shift = 2U*(num-1);
        size_t used = strlen(out);
        if (cathode_known)
            snprintf(out+used, RESPONSE_SIZE-used, " ec%u_cathode=%u", num,
                     (unsigned)((saved.cathode >> shift) & 3U));
        else
            snprintf(out+used, RESPONSE_SIZE-used, " ec%u_cathode=unknown", num);
    }
#endif
}

static void record(const char *state, const char *error)
{
    job.result.state = state;
    job.result.error = error;
#if ARAGATZ_HVPS_LAB
    for (unsigned k=0; k<HVPS_ECS; ++k)
        if (job.mask & (1U<<k)) last[k] = job.result;
#endif
}

static const char *prepare(struct image *next, unsigned *fields, const unsigned *ec,
                           unsigned count, unsigned n, char **args)
{
    for (unsigned f=0; f<n; f+=2) {
        int dac = !strcmp(args[f], "dac");
        if (!dac && strcmp(args[f], "cathode")) return "SYNTAX";
        if (!dac && !ARAGATZ_HVPS_LAB) return "HVPS_LAB_ONLY";
        unsigned field = dac ? DAC : CATHODE;
        if (*fields & field) return "SYNTAX";
        *fields |= field;
        unsigned values[HVPS_ECS];
        unsigned size = numbers(args[f+1], dac ? 4095 : 3, dac ? 4 : 1, values);
        if (size != 1 && size != count) return dac ? "HVPS_DAC" : "HVPS_CATHODE";
        for (unsigned i=0; i<count; ++i) {
            unsigned k = ec[i]-1, shift = 2U*k;
            unsigned value = values[size == 1 ? 0 : i];
            if (dac) next->dac[k] = (uint16_t)value;
            else next->cathode = (next->cathode & ~(3U<<shift)) | (value<<shift);
        }
    }
    return NULL;
}

const char *hvps_command(unsigned n, char **args, char *out)
{
    if (n < 2) return "SYNTAX";
    unsigned ec[HVPS_ECS], mask;
    unsigned count = hvps_select_ec(args[0], ec, &mask);
    if (!count) return "HVPS_EC";
    int config = !strcmp(args[1], "config");
    if (config || !strcmp(args[1], "status")) {
        if (n != 2) return "SYNTAX";
#if !ARAGATZ_HVPS_LAB
        if (!config) return hvps_gpio_status(ec, count, out);
#endif
        snapshot(config, ec, count, out);
        return NULL;
    }
#if ARAGATZ_HVPS_LAB
    if (!strcmp(args[1], "on")) return "HVPS_ON_BLOCKED";
    if (!strcmp(args[1], "off")) return "HVPS_OFF_UNCONFIRMED";
#else
    if (!strcmp(args[1], "on") || !strcmp(args[1], "off")) return "HVPS_LAB_ONLY";
#endif
    if ((n != 4 && n != 6) || strcmp(args[1], "configure")) return "SYNTAX";

    struct image next = saved;
    unsigned fields = 0;
    const char *error = prepare(&next, &fields, ec, count, n-2, args+2);
    if (error) return error;
    if (hvps_busy()) return "BUSY";
    if (mask != ALL_ECS) {
        if (fields & ~valid & DAC) return "HVPS_NEED_ALL_DAC";
        if (fields & ~valid & CATHODE) return "HVPS_NEED_ALL_CATHODE";
    }
    error = hvps_job_ready();
    if (error) return error;
#if ARAGATZ_HVPS_LAB
    if (fields & CATHODE) {
        error = hvps_cathode_ready(mask == ALL_ECS ? NULL : &saved.cathode);
        if (error) {
            valid &= ~CATHODE;
            return error;
        }
    }

    job.phase = fields & DAC ? SEND_DAC : WRITE_CATHODE;
#else
    job.phase = SEND_DAC;
#endif
    job.next = next;
    if (!++job.result.id) ++job.result.id;
    job.mask = mask;
    job.fields = fields;
    job.frames = 0;
    valid &= ~fields;
    record("pending", NULL);
    snprintf(out, RESPONSE_SIZE, "OK accepted=1 id=%u", job.result.id);
    return NULL;
}

void hvps_service(void)
{
    /* A combined job validates both fields first, then finishes the DAC
     * frames before touching TRANSMIT. No retry or simulated rollback. */
    const char *error = NULL;
    switch (job.phase) {
    case IDLE:
        return;
    case SEND_DAC:
        error = hvps_dac_frame(job.frames, job.next.dac);
        if (error) break;
        if (++job.frames < 3) return;
        memcpy(saved.dac, job.next.dac, sizeof saved.dac);
        valid |= DAC;
#if ARAGATZ_HVPS_LAB
        if (job.fields & CATHODE) {
            job.phase = WRITE_CATHODE;
            return;
        }
        break;
    case WRITE_CATHODE:
        error = hvps_cathode_write(job.next.cathode, job.mask == ALL_ECS ? NULL : &saved.cathode);
        if (error) break;
        job.written_at = now_ticks();
        job.phase = CHECK_CATHODE;
        return;
    case CHECK_CATHODE:
        /* Leave four nominal 2.5 us GTUs before rechecking the AXI image.
         * This spacing is not an acknowledgement from the serial output. */
        if (now_ticks()-job.written_at < (COUNTS_PER_SECOND+99999ULL)/100000ULL) return;
        error = hvps_cathode_ready(&job.next.cathode);
        if (error) break;
        saved.cathode = job.next.cathode;
        valid |= CATHODE;
#endif
        break;
    }
    record(error ? "failed" : (job.fields & CATHODE) ? "written" : "sent", error);
    job.phase = IDLE;
}
#endif
