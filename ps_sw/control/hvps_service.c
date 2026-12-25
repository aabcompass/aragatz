/* Lab-only MAX5135 jobs. The TCP callback and transfer_data run serially.
 * No startup transactions, no power control, no assumptions about MISO. */
#include "control.h"
#if ARAGATZ_HVPS_LAB
#include <stdio.h>
#include <string.h>

static struct {
    unsigned id, mask, frames;
    int pending, valid;
    const char *error;
    uint16_t sent[HVPS_ECS], next[HVPS_ECS];
} job;
static struct {
    unsigned id;
    const char *error;
} last[HVPS_ECS];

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

int hvps_busy(void)
{
    return job.pending;
}

static void snapshot(int config, const unsigned *ec, unsigned count, char *out)
{
    const char *state = job.pending ? "pending" : job.error ? "failed" : job.id ? "sent" : "idle";
    unsigned known = job.valid && !job.pending;
    snprintf(out, RESPONSE_SIZE, "OK id=%u result=%s frames=%u dac_known=%u error=%s",
             job.id, state, job.frames, known, job.error ? job.error : "none");
    for (unsigned i=0; i<count; ++i) {
        unsigned num = ec[i], k = num-1;
        size_t used = strlen(out);
        if (config) {
            if (known)
                snprintf(out+used, RESPONSE_SIZE-used, " ec%u_dac=%u", num, (unsigned)job.sent[k]);
            else
                snprintf(out+used, RESPONSE_SIZE-used, " ec%u_dac=unknown", num);
        } else {
            const char *result = !last[k].id ? "idle" : last[k].error ? "failed" :
                                 job.pending && (job.mask & (1U<<k)) ? "pending" : "sent";
            snprintf(out+used, RESPONSE_SIZE-used,
                     " ec%u_id=%u ec%u_result=%s ec%u_error=%s"
                     " ec%u_hvon=unknown ec%u_hvok=unknown ec%u_age_ms=unknown",
                     num, last[k].id, num, result, num, last[k].error ? last[k].error : "none",
                     num, num, num);
        }
    }
}

const char *hvps_command(unsigned n, char **args, char *out)
{
    if (n < 2) return "SYNTAX";
    unsigned ec[HVPS_ECS], count, mask = 0;
    if (!strcmp(args[0], "all")) {
        count = HVPS_ECS;
        for (unsigned i=0; i<count; ++i) ec[i] = i+1;
    } else {
        count = numbers(args[0], HVPS_ECS, 1, ec);
        if (!count) return "HVPS_EC";
    }
    for (unsigned i=0; i<count; ++i) {
        if (!ec[i] || (mask & (1U<<(ec[i]-1)))) return "HVPS_EC";
        mask |= 1U<<(ec[i]-1);
    }
    int config = !strcmp(args[1], "config");
    if (config || !strcmp(args[1], "status")) {
        if (n != 2) return "SYNTAX";
        snapshot(config, ec, count, out);
        return NULL;
    }
    if (!strcmp(args[1], "on")) return "HVPS_ON_BLOCKED";
    if (!strcmp(args[1], "off")) return "HVPS_OFF_UNCONFIRMED";
    if (n != 4 || strcmp(args[1], "configure") || strcmp(args[2], "dac")) return "SYNTAX";
    unsigned values[HVPS_ECS];
    unsigned size = numbers(args[3], 4095, 4, values);
    if (size != 1 && size != count) return "HVPS_DAC";
    if (job.pending) return "BUSY";
    if (!job.valid && count != HVPS_ECS) return "HVPS_NEED_ALL_DAC";
    const char *error = hvps_lab_ready();
    if (error) return error;

    memcpy(job.next, job.sent, sizeof job.next);
    if (!++job.id) ++job.id;
    job.mask = mask;
    job.frames = 0;
    job.error = NULL;
    for (unsigned i=0; i<count; ++i) {
        unsigned k = ec[i]-1;
        job.next[k] = (uint16_t)values[size == 1 ? 0 : i];
        last[k].id = job.id;
        last[k].error = NULL;
    }
    job.pending = 1;
    snprintf(out, RESPONSE_SIZE, "OK accepted=1 id=%u", job.id);
    return NULL;
}

void hvps_service(void)
{
    if (!job.pending) return;
    /* At most one bounded 72-bit frame per pass. A failure can leave any
     * subset on the wire. Never retry or use a partial image as a baseline. */
    job.error = hvps_dac_frame(job.frames, job.next);
    if (job.error) {
        job.valid = 0;
        for (unsigned k=0; k<HVPS_ECS; ++k)
            if (job.mask & (1U<<k)) last[k].error = job.error;
    } else {
        if (++job.frames < 3) return;
        memcpy(job.sent, job.next, sizeof job.sent);
        job.valid = 1;
    }
    job.pending = 0;
}
#endif
