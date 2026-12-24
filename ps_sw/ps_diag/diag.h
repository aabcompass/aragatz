#ifndef PS_DIAG_H
#define PS_DIAG_H

#include <stdint.h>
#include <stddef.h>

#define REG32(addr) (*(volatile uint32_t *)(uintptr_t)(addr))
#define SLCR(off) REG32(0xf8000000u + (off))
#define GEM(off) REG32(0xe000b000u + (off))
#define FRAME 1536
#define PORT 5004
#define MAX_WORDS 340

enum sd_result {
    FROM_SD,
    CLOCK_OFF,
    INIT_ERROR,
    IO_ERROR,
    NO_FAT,
    NO_FILE,
    BAD_IP,
    TOO_LARGE,
    BROKEN_CHAIN
};

/* On the wire: PS01, opaque 4-byte request ID, followed by little-endian words. */
struct snapshot {
    uint32_t host, raw_host, sd_result, sctlr, gem_ctrl, gem_cfg, sd_error;
    uint32_t count, words[MAX_WORDS];
};

/* One outstanding request. No timer or clock reconfiguration for expiry. */
struct reboot_gate {
    uint32_t poll, remaining;
    unsigned port;
    uint8_t peer[6], ticket[12];
};

void capture(struct snapshot *s, uint32_t sctlr);
int read_config(uint8_t *host, int (*read_sector)(uint32_t, uint8_t *));
int sd_config(uint8_t *host, uint32_t *err);
void identity(struct snapshot *s, uint8_t mac[6]);
unsigned respond(const struct snapshot *s, const uint8_t mac[6], const uint8_t *rx, unsigned n,
                 uint8_t *tx, struct reboot_gate *gate, int *reboot);
unsigned announce(const struct snapshot *s, const uint8_t mac[6], uint8_t *tx);
#endif
