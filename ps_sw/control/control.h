#ifndef ARAGATZ_CONTROL_H
#define ARAGATZ_CONTROL_H
#include "aragatz_hw.h"
#include "board_layout.h"
#include "xtime_l.h"
#include <stddef.h>

#ifndef ARAGATZ_HVPS_LAB
#define ARAGATZ_HVPS_LAB 0
#endif
#ifndef ARAGATZ_BOOT_WDT
#define ARAGATZ_BOOT_WDT 0
#endif
#if ARAGATZ_BOOT_WDT && ARAGATZ_HVPS_LAB
#error "The boot watchdog is for the regular Control image only"
#endif
#if ARAGATZ_HVPS_LAB
#if !AR_HAVE_HVPS
#error "HVPS lab diagnostics require an XSA and BSP with both HVPS windows"
#endif
#define CONTROL_VERSION "3.12-lab"
#elif ARAGATZ_BOOT_WDT
#define CONTROL_VERSION "3.12-wdt"
void boot_wdt_start(void);
void boot_wdt_confirm(void);
void boot_wdt_info(char *out);
#else
#define CONTROL_VERSION "3.12"
#endif

/* Physical wiring for GPIO diagnostics and status. Bit 0 is EC1. */
#define HVPS_ECS 9
#ifndef ARAGATZ_HVPS_EC_MASK
#define ARAGATZ_HVPS_EC_MASK (ARAGATZ_HVPS_LAB ? 0x000U : 0x1c0U)
#endif
#if ARAGATZ_HVPS_EC_MASK < 0 || ARAGATZ_HVPS_EC_MASK >= (1U << HVPS_ECS)
#error "HVPS EC mask must fit EC1..EC9"
#endif
#define POOL_SIZE 0x10000000U
#define MAX_BANK_BYTES (POOL_SIZE / 2U)
/* The smallest legal bank consists of a single two-frame event. */
#define MAX_BANKS (POOL_SIZE / (128U + 2U * 768U))
#define FIRST_POOL 0x10000000U
#define SCI_HEADER 0xc0dec035U
#define CAP_MAX_FRAMES 131072U  /* Capture IP N_FRAMES limit */
#define WORK_BYTES 8192U
#define RESPONSE_SIZE 3072U

enum bank_state { FREE, PREPARE, ARMING, WRITING, HASHING, READY, SENDING, QUARANTINE };
struct config { uint32_t frames, prev, events, triggers; };
struct bank {
    enum bank_state state;
    uint32_t base, events, bytes, cursor, crc;
    unsigned long long seq;
    struct config cfg;
    char run[33];
};
struct channel {
    uint32_t regs, pool, partial, partial_frames, last_complete, bank_stalls, fault, last_clear;
    unsigned long long sequence;
    unsigned number;
    int enabled, stopping, accepted, waiting_free, active;
    char run[33];
    struct config cfg;
    XTime deadline;
    uint32_t accepted_at_arm;
    /* FIFO from head: checked (including in-flight), pending CRC, optional
     * active/faulted tail. Each channel has at most one PL writer. */
    uint32_t slot_bytes, capacity, head, used, checked;
    /* Flushed prefix of the first free slot. ACK moves head and reduces used
     * together, so slot_index(c, c->used) stays fixed until we claim it. */
    uint32_t prepared_bytes;
    struct bank banks[MAX_BANKS];
};
extern struct channel channels[];
extern const size_t channel_count;
extern const char *const bank_names[];
static inline uint32_t rd(const struct channel *c, uint32_t reg) {
    return Xil_In32((UINTPTR)c->regs + reg);
}
static inline void wr(const struct channel *c, uint32_t reg, uint32_t value) {
    Xil_Out32((UINTPTR)c->regs + reg, value);
}
static inline uint32_t stride(struct config cfg) { return 128U + 768U * cfg.frames; }
static inline uint32_t slot_index(const struct channel *c, uint32_t offset) {
    uint32_t index = c->head + offset;
    return index < c->capacity ? index : index - c->capacity;
}
static inline struct bank *tail_bank(struct channel *c) {
    return c->used ? &c->banks[slot_index(c, c->used - 1U)] : NULL;
}
static inline XTime now_ticks(void) { XTime t; XTime_GetTime(&t); return t; }
int layout_init(void);
const char *ps_startup_error(void);
int control_ready(void);
void diag_ps(char *out);
void append_identity(char *out);
const char *reboot_check(void);
void reboot_system(void);
const char *validate_config(struct config cfg);
const char *begin_run(struct channel *c, const char *token);
void set_config(struct channel *c, struct config cfg);
void acknowledge_bank(struct channel *c);
void clear_quarantine(struct channel *c);
void stop_run(struct channel *c);
void service_channels(void);
void command(char *line, char out[RESPONSE_SIZE]);
int parse_u32(const char *text, uint32_t *value);
int diag_busy(void);
void diag_service(void);
const char *diag_start(struct channel *c);
void diag_status(char *out);
const char *diag_hvps(int test_axi, char *out);
const char *diag_hvps_expanders(int snapshot, char *out);
const char *diag_hvps_gpio(char *out);
#if AR_HAVE_HVPS
void hvps_boot_init(void);
void append_hvps_init(char *out);
unsigned hvps_select_ec(const char *selector, unsigned *ec, unsigned *selected);
#endif
#if AR_HAVE_HVPS && !ARAGATZ_HVPS_LAB
const char *hvps_status(const char *selector, char *out);
#endif
#if ARAGATZ_HVPS_LAB
const char *diag_hvps_spi(char *out);
const char *hvps_spi_ready(void);
const char *hvps_dac_frame(unsigned row, const uint16_t dac[HVPS_ECS]);
const char *hvps_cathode_ready(const uint32_t *previous);
const char *hvps_cathode_write(uint32_t word, const uint32_t *previous);
const char *hvps_command(unsigned n, char **args, char *out);
int hvps_busy(void);
void hvps_service(void);
#endif
const char *log_control(unsigned argc, char **args, char *out);
void log_printf(const char *format, ...) __attribute__((format(printf, 1, 2)));
void log_service(void);
#endif
