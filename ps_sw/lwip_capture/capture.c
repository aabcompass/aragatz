#include "capture.h"
#include "aragatz_hw.h"
#include "xil_cache.h"
#include "xil_printf.h"
#include "xtime_l.h"

/* Absolute symbols from the network application's generated linker script. */
extern char __aragatz_capture_base[], __aragatz_capture_limit[];
struct capture_info capture;
const uint8_t *const capture_data = (const uint8_t *)(UINTPTR)ARAGATZ_TEST_DDR_BASE;

enum stage { WAIT_IDLE, WAIT_FILL, WAIT_END, WAIT_GEN_STOP, CHECKSUM, DRAIN_FAULT };
static enum stage stage;
static XTime deadline;
static uint32_t crc_offset;
static const uint32_t crc_nibble[16] = {
    0x00000000, 0x1db71064, 0x3b6e20c8, 0x26d930ac,
    0x76dc4190, 0x6b6b51f4, 0x4db26158, 0x5005713c,
    0xedb88320, 0xf00f9344, 0xd6d6a3e8, 0xcb61b38c,
    0x9b64c2b0, 0x86d3d2d4, 0xa00ae278, 0xbdbdf21c
};

static int window_ok(void)
{
    uint64_t base = ARAGATZ_TEST_DDR_BASE;
    uint64_t limit = base + ARAGATZ_TEST_DDR_SIZE;
    return base == (UINTPTR)__aragatz_capture_base &&
           limit == (UINTPTR)__aragatz_capture_limit &&
           base >= XPAR_PS7_DDR_0_S_AXI_BASEADDR &&
           limit - 1 <= XPAR_PS7_DDR_0_S_AXI_HIGHADDR &&
           limit - 1 <= ARAGATZ_HP0_HIGHADDR &&
           (base % 128) == 0 && (PAYLOAD_BYTES % 128) == 0 &&
           PAYLOAD_BYTES + ARAGATZ_GUARD_BYTES <= ARAGATZ_TEST_DDR_SIZE;
}

static void wait_for(enum stage next)
{
    XTime_GetTime(&deadline);
    deadline += 2ULL * COUNTS_PER_SECOND;
    stage = next;
}

static void fail(const char *reason, uint32_t status, int stop_hardware)
{
    xil_printf("Capture fault %s: STATUS=%x ERRORS=%x GEN=%x LAST_ADDR=%x LAST_BYTES=%x\r\n",
               reason, status, cap_rd(CAP_ERRORS), gen_rd(GEN_STATUS),
               cap_rd(CAP_LAST_ADDR), cap_rd(CAP_LAST_BYTES));
    capture.state = FAULT;
    if (!stop_hardware) {
        stage = WAIT_IDLE;
        return;
    }
    unsigned state = status & 15U;
    if (state >= CAP_STATE_FILL && state <= CAP_STATE_AFTER) {
        cap_wr(CAP_COMMAND, CAP_CMD_STOP); /* Allow a final TLAST before GEN STOP. */
        wait_for(DRAIN_FAULT);
    } else {
        gen_wr(GEN_COMMAND, GEN_CMD_STOP);
        stage = WAIT_IDLE;
    }
}

void capture_start(void)
{
    if (capture.state != AVAILABLE)
        return;
    if (++capture.id == 0)
        ++capture.id;
    capture.state = ACQUIRING;
    capture.bytes = 0;
    uint32_t status = cap_rd(CAP_STATUS);
    uint32_t state = status & 15U;
    if (!window_ok() || cap_rd(CAP_VERSION) != ARAGATZ_IP_VERSION ||
        gen_rd(GEN_VERSION) != ARAGATZ_IP_VERSION || gen_rd(GEN_STATUS) != 0 ||
        cap_rd(CAP_ERRORS) || (status & 0x110U) ||
        (state != CAP_STATE_IDLE && state != CAP_STATE_END)) {
        fail("initial registers/window", status, 0);
        return;
    }
    if (state == CAP_STATE_END)
        cap_wr(CAP_COMMAND, CAP_CMD_STOP);
    wait_for(WAIT_IDLE);
}

static void arm(void)
{
    cap_wr(CAP_COMMAND, CAP_CMD_CLEAR_STATS);
    gen_wr(GEN_COMMAND, GEN_CMD_CLEAR_STATS);
    gen_wr(GEN_PAUSE, 0);
    gen_wr(GEN_MODE, 0);
    gen_wr(GEN_FRAME_WORDS, ARAGATZ_FRAME_WORDS);
    gen_wr(GEN_RATE_NUM, 24);
    gen_wr(GEN_RATE_DEN, 125);
    gen_wr(GEN_TRIG_MODE, 1);
    gen_wr(GEN_TRIG_FIRST, PROFILE_FIRST);
    gen_wr(GEN_TRIG_PERIOD, PROFILE_PERIOD);
    gen_wr(GEN_TRIG_WORD, PROFILE_WORD);
    gen_wr(GEN_EXT_WIDTH, 4);
    cap_wr(CAP_TRIGGER_ENABLE, 1);
    cap_wr(CAP_N_FRAMES, PROFILE_FRAMES);
    cap_wr(CAP_N_PREV, PROFILE_PREV);
    cap_wr(CAP_N_FRAGMENTS, PROFILE_FRAGMENTS);
    cap_wr(CAP_HEADER_ID, ARAGATZ_HEADER_ID);
    cap_wr(CAP_AUX0, ARAGATZ_AUX0);
    cap_wr(CAP_AUX0 + 4, ARAGATZ_AUX1);
    for (unsigned i = 2; i < 8; ++i)
        cap_wr(CAP_AUX0 + 4 * i, 0);
    cap_wr(CAP_INT_PERIOD, 0);
    cap_wr(CAP_INT_CTRL, 0);
    cap_wr(CAP_MEM_ADDR, ARAGATZ_TEST_DDR_BASE);
    cap_wr(CAP_BUFFER_BYTES, PAYLOAD_BYTES);
    if (cap_rd(CAP_MEM_ADDR) != ARAGATZ_TEST_DDR_BASE ||
        cap_rd(CAP_BUFFER_BYTES) != PAYLOAD_BYTES) {
        fail("DDR configuration readback", cap_rd(CAP_STATUS), 1);
        return;
    }
    Xil_DCacheFlushRange((INTPTR)capture_data, PAYLOAD_BYTES);
    cap_wr(CAP_COMMAND, CAP_CMD_START);
    wait_for(WAIT_FILL);
}

static int complete(uint32_t status)
{
    uint32_t last = cap_rd(CAP_LAST_ADDR);
    uint32_t bytes = cap_rd(CAP_LAST_BYTES);
    uint64_t end = (uint64_t)last + bytes;
    if ((status & 0x110U) || cap_rd(CAP_ERRORS) ||
        cap_rd(CAP_FIFO_OVERFLOWS) || cap_rd(CAP_AXI_ERRORS) ||
        cap_rd(CAP_RUN_FRAGMENTS) != PROFILE_FRAGMENTS ||
        cap_rd(CAP_TRIG_ACCEPTED) != PROFILE_FRAGMENTS || cap_rd(CAP_TRIG_ACCEPTED_HI) ||
        cap_rd(CAP_TRIG_MISSED) || cap_rd(CAP_TRIG_MISSED_HI) ||
        cap_rd(CAP_LAST_TRIG_SOURCE) != 1 ||
        cap_rd(CAP_LAST_STATUS) != 1 || cap_rd(CAP_LAST_FRAMES) != PROFILE_FRAMES ||
        last != ARAGATZ_TEST_DDR_BASE + (PROFILE_FRAGMENTS - 1) * FRAGMENT_BYTES ||
        bytes != FRAGMENT_BYTES || end != (uint64_t)ARAGATZ_TEST_DDR_BASE + PAYLOAD_BYTES)
        return 0;
    capture.bytes = (uint32_t)(end - ARAGATZ_TEST_DDR_BASE);
    capture.status = status;
    capture.timestamp_lo = cap_rd(CAP_LAST_TIMESTAMP_LO);
    capture.timestamp_hi = cap_rd(CAP_LAST_TIMESTAMP_HI);
    return 1;
}

static void checksum_step(void)
{
    uint32_t end = crc_offset + 4096;
    if (end > capture.bytes)
        end = capture.bytes;
    uint32_t crc = capture.crc;
    while (crc_offset < end) {
        crc ^= capture_data[crc_offset++];
        crc = (crc >> 4) ^ crc_nibble[crc & 15U];
        crc = (crc >> 4) ^ crc_nibble[crc & 15U];
    }
    capture.crc = crc;
    if (end == capture.bytes) {
        capture.crc = ~crc;
        capture.state = FROZEN;
    }
}

void capture_service(void)
{
    if (capture.state == FAULT && stage == DRAIN_FAULT) {
        XTime now;
        XTime_GetTime(&now);
        unsigned state = cap_rd(CAP_STATUS) & 15U;
        if (state == CAP_STATE_IDLE || state >= CAP_STATE_ERROR || now >= deadline) {
            gen_wr(GEN_COMMAND, GEN_CMD_STOP);
            stage = WAIT_IDLE;
        }
    }
    if (capture.state != ACQUIRING)
        return;
    if (stage == CHECKSUM) {
        checksum_step();
        return;
    }
    uint32_t status = cap_rd(CAP_STATUS);
    unsigned state = status & 15U;
    XTime now;
    XTime_GetTime(&now);
    if (state == CAP_STATE_ERROR || cap_rd(CAP_ERRORS) ||
        (gen_rd(GEN_STATUS) & 12U) || now >= deadline) {
        fail("register error or timeout", status, 1);
        return;
    }
    switch (stage) {
    case WAIT_IDLE:
        if (state == CAP_STATE_IDLE)
            arm();
        break;
    case WAIT_FILL:
        if (state == CAP_STATE_FILL) {
            gen_wr(GEN_COMMAND, GEN_CMD_START);
            wait_for(WAIT_END);
        }
        break;
    case WAIT_END:
        if (state == CAP_STATE_END) {
            if (!complete(status)) {
                fail("incomplete DDR extent", status, 1);
                break;
            }
            gen_wr(GEN_COMMAND, GEN_CMD_STOP);
            wait_for(WAIT_GEN_STOP);
        }
        break;
    case WAIT_GEN_STOP:
        if (!(gen_rd(GEN_STATUS) & 1U)) {
            Xil_DCacheInvalidateRange((INTPTR)capture_data, capture.bytes);
            capture.crc = UINT32_MAX;
            crc_offset = 0;
            stage = CHECKSUM;
        }
        break;
    default:
        break;
    }
}

void capture_release(void)
{
    if (capture.state == FROZEN)
        capture.state = AVAILABLE;
}
