#ifndef ARAGATZ_UENV_H
#define ARAGATZ_UENV_H
#include <stdint.h>

/* SD0 and FAT reader adapted from aabcompass/aragatz ps_diag 6478e39. */
enum sd_result {
    FROM_SD, CLOCK_OFF, INIT_ERROR, IO_ERROR, NO_FAT,
    NO_FILE, BAD_IP, TOO_LARGE, BROKEN_CHAIN
};
int uenv_read(uint8_t *host, int (*read_sector)(uint32_t, uint8_t *));
int uenv_sd_config(uint8_t *host, uint32_t *err);
#endif
