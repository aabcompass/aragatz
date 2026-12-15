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
        c->cfg = (struct config){4,0,100,1};
        for (unsigned j = 0; j < 2; ++j) c->banks[j].base = c->pool + j * BANK_SIZE;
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
    if (cfg.frames < 2 || cfg.frames > MAX_PAYLOAD / 768U ||
        cfg.prev > 64 || cfg.prev >= cfg.frames || !cfg.events ||
        !cfg.triggers || cfg.triggers > 7 ||
        (uint64_t)stride(cfg) * cfg.events > BANK_SIZE) return "RANGE";
    return NULL;
}

const char *begin_run(struct channel *c, const char *token)
{
    if (diag_busy() || c->enabled || c->active >= 0) return "BUSY";
    if (strlen(token)!=32 || strspn(token,"0123456789abcdef")!=32 ||
        strcmp(token,c->run)==0) return "RUN_ID";
    uint32_t s=rd(c,CAP_STATUS)&15;
    if (c->fault || rd(c,CAP_ERRORS) || (s!=CAP_STATE_IDLE && s!=CAP_STATE_END)) return "FAULT";
    if (c->banks[0].state!=FREE && c->banks[1].state!=FREE) return "BUSY";
    memcpy(c->run,token,33);
    c->enabled=1; c->accepted=0; c->stopping=0;
    c->partial=0; c->partial_frames=0; c->last_complete=0;
    return NULL;
}

void release_bank(struct bank *b)
{
    uint32_t base=b->base;
    memset(b,0,sizeof *b);
    b->base=base;
}

void stop_run(struct channel *c)
{
    c->enabled=0; c->waiting_free=0;
    if (c->active>=0) c->stopping=1;
}

static void fault(struct channel *c, struct bank *b, uint32_t reason)
{
    log_printf("d%u fault=%x status=%x errors=%x\r\n",c->number,(unsigned)reason,
               (unsigned)rd(c,CAP_STATUS),(unsigned)rd(c,CAP_ERRORS));
    b->state=QUARANTINE; c->fault=reason; c->enabled=0; c->stopping=0; c->active=-1;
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
    b->accepted_at_arm=rd(c,CAP_TRIG_ACCEPTED);
    wr(c,CAP_COMMAND,CAP_CMD_START);
    b->state=ARMING; b->deadline=now_ticks()+COUNTS_PER_SECOND;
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
    if (state==CAP_STATE_IDLE && last==2 && rd(c,CAP_TRIG_ACCEPTED)-b->accepted_at_arm>count && addr==b->base+count*one && count<b->cfg.events) {
        if (frames>b->cfg.frames || (len && len!=128U+768U*frames)) { fault(c,b,4); return; }
        c->partial_frames=frames; c->partial=1;
    } else if (count && (last!=1 || addr!=b->base+(count-1)*one ||
                          frames!=b->cfg.frames || len!=one)) {
        fault(c,b,5); return;
    }
    b->events=count; b->bytes=count*one; b->cursor=0; b->crc=UINT32_MAX;
    if (count) b->state=HASHING; else release_bank(b);
    c->active=-1; c->stopping=0;
}

static void step(struct channel *c)
{
    uint32_t status=rd(c,CAP_STATUS), state=status&15U;
    if (c->enabled && c->active<0) {
        if (state==CAP_STATE_END) { wr(c,CAP_COMMAND,CAP_CMD_STOP); return; }
        if (state!=CAP_STATE_IDLE || rd(c,CAP_ERRORS)) { c->fault=1; c->enabled=0; return; }
        for (int j=0;j<2;j++) {
            struct bank *b=&c->banks[j];
            if (b->state!=FREE) continue;
            c->waiting_free=0;
            c->active=j; b->state=PREPARE; b->cfg=c->cfg; b->cursor=0;
            b->seq=++c->sequence; memcpy(b->run,c->run,33);
            b->bytes=stride(b->cfg)*b->cfg.events; b->events=0;
            break;
        }
        if (c->active<0 && !c->waiting_free) { c->waiting_free=1; ++c->bank_stalls; }
    }
    if (c->active<0) return;
    struct bank *b=&c->banks[c->active];
    if (rd(c,CAP_ERRORS) || state==CAP_STATE_ERROR) { fault(c,b,1); return; }
    if (b->state==PREPARE) {
        if (c->stopping) { release_bank(b); c->active=-1; c->stopping=0; return; }
        uint32_t n=b->bytes-b->cursor;
        if (n>WORK_BYTES) n=WORK_BYTES;
        Xil_DCacheFlushRange((INTPTR)(b->base+b->cursor),n);
        b->cursor+=n;
        if (b->cursor==b->bytes) arm(c,b);
        return;
    }
    if (b->state==ARMING) {
        if (state==CAP_STATE_IDLE) {
            if (now_ticks()>b->deadline) fault(c,b,6);
            return;
        }
        b->state=WRITING; c->accepted=1;
    }
    if ((state==CAP_STATE_END || (c->stopping && state==CAP_STATE_IDLE)) && !(status&0x110U)) {
        finish(c,b,state); return;
    }
    if (c->stopping==1 && state>=CAP_STATE_FILL && state<=CAP_STATE_AFTER) {
        wr(c,CAP_COMMAND,CAP_CMD_STOP); c->stopping=2;
    }
}

void service_channels(void)
{
    if (diag_busy()) { diag_service(); return; }
    for (unsigned i=0;i<channel_count;i++) {
        struct channel *c=&channels[i];
        step(c);
        for (unsigned j=0;j<2;j++) {
            struct bank *b=&c->banks[j];
            if (b->state!=HASHING) continue;
            uint32_t n=b->bytes-b->cursor;
            if (n>WORK_BYTES) n=WORK_BYTES;
            const uint8_t *p=(const uint8_t *)(UINTPTR)(b->base+b->cursor);
            Xil_DCacheInvalidateRange((INTPTR)p,n);
            for (unsigned k=0;k<n;k++) b->crc=crc_table[(b->crc^p[k])&255U]^(b->crc>>8);
            b->cursor+=n;
            if (b->cursor==b->bytes) { b->crc=~b->crc; b->state=READY; }
        }
    }
}
