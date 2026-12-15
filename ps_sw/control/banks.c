#include "control.h"
#include "xil_cache.h"
#include <string.h>

extern char __aragatz_capture_base[], __aragatz_capture_limit[];
static const uint32_t bases[] = { AR_CAPTURE_BASES };
struct channel channels[sizeof bases / sizeof bases[0]];
const size_t channel_count = sizeof bases / sizeof bases[0];
const char *const bank_names[] = {"free","preparing","arming","writing","crc","ready","sending","fault"};
static uint32_t crc_table[256];

int layout_init(void)
{
    uint64_t end = FIRST_POOL + (uint64_t)channel_count * POOL_SIZE;
    if ((UINTPTR)__aragatz_capture_base != FIRST_POOL || (UINTPTR)__aragatz_capture_limit != end ||
        FIRST_POOL < XPAR_PS7_DDR_0_S_AXI_BASEADDR || end-1 > XPAR_PS7_DDR_0_S_AXI_HIGHADDR)
        return 0;
    for (unsigned i = 0; i < channel_count; ++i) {
        struct channel *c = &channels[i];
        c->regs = bases[i]; c->number = i+1; c->active = -1;
        c->pool = FIRST_POOL + i * POOL_SIZE;
        set_config(c, (struct config){4,0,100,1});
        uint32_t status=rd(c,CAP_STATUS);
        if (rd(c,CAP_VERSION) != ARAGATZ_IP_VERSION || (status&0x110) ||
            ((status&15)!=CAP_STATE_IDLE && (status&15)!=CAP_STATE_END)) return 0;
    }
    for (unsigned i = 0; i < 256; ++i) {
        uint32_t v = i;
        for (unsigned bit = 0; bit < 8; ++bit) v = (v >> 1) ^ ((v & 1U) ? 0xedb88320U : 0U);
        crc_table[i] = v;
    }
    return gen_rd(GEN_VERSION) == ARAGATZ_IP_VERSION;
}

const char *validate_config(struct config cfg)
{
    if (cfg.frames < 2 || cfg.frames > CAP_MAX_FRAMES ||
        cfg.prev > 64 || cfg.prev >= cfg.frames || !cfg.events ||
        !cfg.triggers || cfg.triggers > 7 ||
        (uint64_t)stride(cfg) * cfg.events > MAX_BANK_BYTES) return "RANGE";
    return NULL;
}

/* A stopped channel may stage a new configuration before the last ACK
 * (e.g. check_max_event restores the user's settings). Never move live data. */
void set_config(struct channel *c, struct config cfg)
{
    uint32_t bytes = stride(cfg) * cfg.events;
    c->cfg = cfg;
    if (!c->used && c->slot_bytes != bytes) {
        c->slot_bytes = bytes;
        c->capacity = POOL_SIZE / bytes;
        c->head = 0;
    }
}

const char *begin_run(struct channel *c, const char *token)
{
    if (diag_busy() || c->enabled || c->active >= 0) return "BUSY";
    if (strlen(token)!=32 || strspn(token,"0123456789abcdef")!=32 ||
        strcmp(token,c->run)==0) return "RUN_ID";
    uint32_t s=rd(c,CAP_STATUS)&15;
    if (c->fault || rd(c,CAP_ERRORS) || (s!=CAP_STATE_IDLE && s!=CAP_STATE_END)) return "FAULT";
    if (stride(c->cfg) * c->cfg.events != c->slot_bytes) return "DRAIN_REQUIRED";
    if (c->used == c->capacity) return "BUSY";
    memcpy(c->run,token,33);
    c->enabled=1; c->accepted=0; c->stopping=0;
    c->partial=0; c->partial_frames=0; c->last_complete=0;
    return NULL;
}

void acknowledge_bank(struct channel *c)
{
    c->banks[c->head].state = FREE;
    c->head = slot_index(c, 1U);
    --c->checked;
    --c->used;
    if (!c->used) set_config(c, c->cfg);
}

/* An empty or failed capture only owns the newest reservation. */
static void discard_tail(struct channel *c)
{
    tail_bank(c)->state = FREE;
    --c->used;
    if (!c->used) set_config(c, c->cfg);
}

void clear_quarantine(struct channel *c)
{
    struct bank *b = tail_bank(c);
    if (b && b->state == QUARANTINE) discard_tail(c);
}

void stop_run(struct channel *c)
{
    c->enabled=0; c->waiting_free=0;
    c->prepared_bytes=0;
    if (c->active>=0) c->stopping=1;
}

static void fault(struct channel *c, struct bank *b, uint32_t reason)
{
    log_printf("d%u fault=%x status=%x errors=%x\r\n",c->number,(unsigned)reason,
               (unsigned)rd(c,CAP_STATUS),(unsigned)rd(c,CAP_ERRORS));
    b->state=QUARANTINE; c->fault=reason; c->enabled=0; c->stopping=0; c->active=-1;
    c->prepared_bytes=0;
}

static void arm(struct channel *c, struct bank *b)
{
    wr(c,CAP_N_FRAMES,b->cfg.frames); wr(c,CAP_N_PREV,b->cfg.prev);
    wr(c,CAP_N_FRAGMENTS,b->cfg.events); wr(c,CAP_TRIGGER_ENABLE,b->cfg.triggers);
    wr(c,CAP_MEM_ADDR,b->base); wr(c,CAP_BUFFER_BYTES,b->bytes);
    wr(c,CAP_HEADER_ID,SCI_HEADER);
    wr(c,CAP_AUX0,ARAGATZ_AUX0); wr(c,CAP_AUX0+4,ARAGATZ_AUX1);
    for (unsigned i=2;i<8;i++) wr(c,CAP_AUX0+4*i,0);
    if (rd(c,CAP_MEM_ADDR)!=b->base || rd(c,CAP_BUFFER_BYTES)!=b->bytes) {
        fault(c,b,2); return;
    }
    c->accepted_at_arm=rd(c,CAP_TRIG_ACCEPTED);
    wr(c,CAP_COMMAND,CAP_CMD_START);
    b->state=ARMING; c->deadline=now_ticks()+COUNTS_PER_SECOND;
}

static void finish(struct channel *c, struct bank *b, unsigned state)
{
    uint32_t count=rd(c,CAP_RUN_FRAGMENTS), one=stride(b->cfg);
    uint32_t addr=rd(c,CAP_LAST_ADDR), last=rd(c,CAP_LAST_STATUS);
    uint32_t frames=rd(c,CAP_LAST_FRAMES), len=rd(c,CAP_LAST_BYTES);
    if (count>b->cfg.events || (state==CAP_STATE_END && count!=b->cfg.events)) {
        fault(c,b,3); return;
    }
    /* LAST_* may still describe a previous run if STOP preceded the first trigger.
       Use the run count as the authoritative extent of complete events. */
    c->partial_frames=0; c->partial=0; c->last_complete=count;
    if (state==CAP_STATE_IDLE && last==2 && rd(c,CAP_TRIG_ACCEPTED)-c->accepted_at_arm>count && addr==b->base+count*one && count<b->cfg.events) {
        if (frames>b->cfg.frames || (len && len!=128U+768U*frames)) { fault(c,b,4); return; }
        c->partial_frames=frames; c->partial=1;
    } else if (count && (last!=1 || addr!=b->base+(count-1)*one ||
                          frames!=b->cfg.frames || len!=one)) {
        fault(c,b,5); return;
    }
    b->events=count; b->bytes=count*one; b->cursor=0; b->crc=UINT32_MAX;
    if (count) b->state=HASHING; else discard_tail(c);
    c->active=-1; c->stopping=0;
}

static uint32_t flush_chunk(uint32_t base, uint32_t cursor, uint32_t size)
{
    uint32_t n = size - cursor;
    if (n > WORK_BYTES) n = WORK_BYTES;
    if (n) Xil_DCacheFlushRange((INTPTR)(base + cursor), n);
    return cursor + n;
}

static void prepare_active(struct channel *c, struct bank *b)
{
    b->cursor = flush_chunk(b->base, b->cursor, b->bytes);
    if (b->cursor == b->bytes) arm(c, b);
}

static void start_next(struct channel *c, uint32_t status)
{
    if ((status & 15U) == CAP_STATE_END) {
        wr(c, CAP_COMMAND, CAP_CMD_STOP);
        status = rd(c, CAP_STATUS);
        if ((status & 15U) == CAP_STATE_END) return;
    }
    if ((status & 15U) != CAP_STATE_IDLE || rd(c, CAP_ERRORS)) {
        c->fault = 1;
        stop_run(c);
        return;
    }
    if (status & 0x110U) return;
    if (c->used == c->capacity) {
        if (!c->waiting_free) ++c->bank_stalls;
        c->waiting_free = 1;
        return;
    }
    c->waiting_free = 0;
    c->active = slot_index(c, c->used);
    ++c->used;
    struct bank *next = &c->banks[c->active];
    *next = (struct bank){
        .state = PREPARE, .base = c->pool + c->active * c->slot_bytes,
        .cfg = c->cfg, .bytes = c->slot_bytes, .seq = ++c->sequence,
        .cursor = c->prepared_bytes
    };
    c->prepared_bytes = 0;
    memcpy(next->run, c->run, sizeof next->run);
    prepare_active(c, next);
}

static void step(struct channel *c)
{
    uint32_t status=rd(c,CAP_STATUS), state=status&15U;
    if (c->active<0) {
        if (c->enabled) start_next(c, status);
        return;
    }
    struct bank *b=&c->banks[c->active];
    if (rd(c,CAP_ERRORS) || state==CAP_STATE_ERROR) { fault(c,b,1); return; }
    if (b->state==PREPARE) {
        if (c->stopping) { discard_tail(c); c->active=-1; c->stopping=0; return; }
        prepare_active(c, b);
        return;
    }
    if (b->state==ARMING) {
        if (state==CAP_STATE_IDLE) {
            if (now_ticks()>c->deadline) fault(c,b,6);
            return;
        }
        b->state=WRITING; c->accepted=1;
    }
    if ((state==CAP_STATE_END || (c->stopping && state==CAP_STATE_IDLE)) && !(status&0x110U)) {
        finish(c,b,state);
        if (c->enabled) start_next(c, status);
        return;
    }
    /* AFTER does not latch STOP. Retry at the next receptive state if a
     * transition raced the register write; bit 5 means STOP is pending. */
    if (c->stopping && !(status & (1U << 5)) && state>=CAP_STATE_FILL && state<=CAP_STATE_XFER) {
        wr(c,CAP_COMMAND,CAP_CMD_STOP);
    }
}

void service_channels(void)
{
    if (diag_busy()) { diag_service(); return; }
    /* Give all writers the opportunity to restart before processing any CRC. */
    for (unsigned i=0;i<channel_count;i++) step(&channels[i]);
    for (unsigned i=0;i<channel_count;i++) {
        struct channel *c=&channels[i];
        /* Prepare only unowned DDR. Keep the slot out of the FIFO until START
         * needs it, even when the current writer is waiting for a trigger. */
        if (c->enabled && c->active >= 0 && c->banks[c->active].state == WRITING &&
            c->used < c->capacity && c->prepared_bytes < c->slot_bytes) {
            uint32_t base = c->pool + slot_index(c, c->used) * c->slot_bytes;
            c->prepared_bytes = flush_chunk(base, c->prepared_bytes, c->slot_bytes);
        }
        /* Bound work per main-loop iteration independently of queue depth. */
        if (c->checked == c->used) continue;
        struct bank *b = &c->banks[slot_index(c, c->checked)];
        if (b->state != HASHING) continue;
        uint32_t n=b->bytes-b->cursor;
        if (n>WORK_BYTES) n=WORK_BYTES;
        const uint8_t *p=(const uint8_t *)(UINTPTR)(b->base+b->cursor);
        Xil_DCacheInvalidateRange((INTPTR)p,n);
        for (unsigned k=0;k<n;k++) b->crc=crc_table[(b->crc^p[k])&255U]^(b->crc>>8);
        b->cursor+=n;
        if (b->cursor == b->bytes) {
            b->crc = ~b->crc;
            b->state = READY;
            ++c->checked;
        }
    }
}
