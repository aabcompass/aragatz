#ifndef ARAGATZ_CAPTURE_H
#define ARAGATZ_CAPTURE_H

#include <stdint.h>

enum {
    PROFILE_FRAGMENTS = 16, PROFILE_FRAMES = 80, PROFILE_PREV = 4,
    PROFILE_FIRST = 128, PROFILE_PERIOD = 128, PROFILE_WORD = 47,
    PROFILE_PREAMBLE = 128, PROFILE_FRAME_BYTES = 768,
    FRAGMENT_BYTES = PROFILE_PREAMBLE + PROFILE_FRAMES * PROFILE_FRAME_BYTES,
    PAYLOAD_BYTES = PROFILE_FRAGMENTS * FRAGMENT_BYTES
};

enum capture_state { AVAILABLE, ACQUIRING, FROZEN, FAULT };
struct capture_info {
    enum capture_state state;
    uint32_t id, bytes, status, crc, timestamp_hi, timestamp_lo;
};

extern struct capture_info capture;
extern const uint8_t *const capture_data;

void capture_start(void);
void capture_service(void);
void capture_release(void);

#endif
