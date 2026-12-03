#include "control.h"
#include "xil_cache.h"
#include <stdio.h>
#include <string.h>

/* Each distinct HP0 probe survives until the final verification pass. */
enum phase { IDLE, ARM, START_GEN, WAIT_END, NEXT, VERIFY, CLEANUP };
enum { PROBES=19, SIZE=3200 };
static const unsigned hp_ports[]={AR_CAPTURE_HP_PORT};
static enum phase phase;
static unsigned probe;
static XTime deadline;
static uint64_t stamp[PROBES];
static uint32_t saved_gen[GEN_EXT_WIDTH/4+1], saved_cap[CAP_INT_CTRL/4+1], saved_limit;
static char result[180]="never";
static struct channel *target;
static uint32_t address(unsigned p)
{
    static const uint32_t edges[]={0,BANK_SIZE-SIZE,BANK_SIZE,POOL_SIZE-SIZE};
    return target->pool + (p<4 ? edges[p] : 1U<<(p-4+12));
}
static uint32_t tag(void) { return 0x48503000U+probe; }
static uint32_t low(void) { return 0xc3000000U+probe; }
static uint32_t high(void) { return 0x5a000000U+probe; }
static void advance(enum phase stage)
{
    phase=stage; deadline=now_ticks()+2ULL*COUNTS_PER_SECOND;
}
int diag_busy(void) { return phase!=IDLE; }
void diag_status(char *out)
{
    snprintf(out,RESPONSE_SIZE,"OK state=%s probe=%u detail=%s",diag_busy()?"running":
             (!strcmp(result,"pass")?"pass":!strcmp(result,"never")?"idle":"failed"),probe,result);
}
const char *diag_start(struct channel *c)
{
    if (c->number!=1 || hp_ports[0]!=0) return "NO_TEST_SOURCE";
    if (diag_busy() || (gen_rd(GEN_STATUS)&1)) return "BUSY";
    for(unsigned i=0;i<channel_count;i++)
        if(channels[i].enabled || channels[i].active>=0 || channels[i].fault ||
           channels[i].banks[0].state!=FREE || channels[i].banks[1].state!=FREE) return "BUSY";
    unsigned state=rd(c,CAP_STATUS)&15;
    if ((state!=CAP_STATE_IDLE && state!=CAP_STATE_END) || rd(c,CAP_ERRORS)) return "FAULT";
    for(unsigned off=GEN_PAUSE;off<=GEN_EXT_WIDTH;off+=4) saved_gen[off/4]=gen_rd(off);
    for(unsigned off=CAP_TRIGGER_ENABLE;off<=CAP_INT_CTRL;off+=4) saved_cap[off/4]=rd(c,off);
    saved_limit=rd(c,CAP_BUFFER_BYTES);
    target=c; probe=0; strcpy(result,"pending");
    if (state==CAP_STATE_END) wr(c,CAP_COMMAND,CAP_CMD_STOP);
    advance(ARM);
    return NULL;
}
static void restore(void)
{
    for(unsigned off=GEN_PAUSE;off<=GEN_EXT_WIDTH;off+=4) gen_wr(off,saved_gen[off/4]);
    for(unsigned off=CAP_TRIGGER_ENABLE;off<=CAP_INT_CTRL;off+=4) wr(target,off,saved_cap[off/4]);
    wr(target,CAP_BUFFER_BYTES,saved_limit);
    phase=IDLE;
}
static void fail(const char *reason)
{
    snprintf(result,sizeof result,"%s@0x%08x",reason,address(probe));
    unsigned state=rd(target,CAP_STATUS)&15;
    if(state>=CAP_STATE_FILL && state<=CAP_STATE_AFTER) wr(target,CAP_COMMAND,CAP_CMD_STOP);
    advance(CLEANUP);
}
static void setup(void)
{
    uint32_t base=address(probe);
    Xil_DCacheFlushRange((INTPTR)base,SIZE);
    gen_wr(GEN_PAUSE,0); gen_wr(GEN_MODE,1); gen_wr(GEN_FRAME_WORDS,96);
    gen_wr(GEN_RATE_NUM,24); gen_wr(GEN_RATE_DEN,125);
    gen_wr(GEN_CONSTANT_LO,low()); gen_wr(GEN_CONSTANT_HI,high());
    gen_wr(GEN_TRIG_MODE,1); gen_wr(GEN_TRIG_FIRST,128); gen_wr(GEN_TRIG_PERIOD,0);
    gen_wr(GEN_TRIG_WORD,47); gen_wr(GEN_EXT_WIDTH,4);
    wr(target,CAP_TRIGGER_ENABLE,1); wr(target,CAP_N_FRAMES,4); wr(target,CAP_N_PREV,0);
    wr(target,CAP_N_FRAGMENTS,1); wr(target,CAP_HEADER_ID,tag()); wr(target,CAP_INT_CTRL,0);
    for(unsigned i=0;i<8;i++) wr(target,CAP_AUX0+4*i,i);
    wr(target,CAP_MEM_ADDR,base); wr(target,CAP_BUFFER_BYTES,SIZE);
    if(rd(target,CAP_MEM_ADDR)!=base || rd(target,CAP_BUFFER_BYTES)!=SIZE) { fail("readback"); return; }
    wr(target,CAP_COMMAND,CAP_CMD_START); advance(START_GEN);
}
static uint64_t expected(unsigned word)
{
    if(word>=16) return ((uint64_t)high()<<32)|low();
    if(word==0) return tag();
    if(word==1) return stamp[probe];
    if(word==2) return ((uint64_t)ARAGATZ_TRIGGER_MAGIC<<32)|128U;
    if(word<7) { unsigned i=2*(word-3); return ((uint64_t)(i+1)<<32)|i; }
    return UINT64_C(0x1234567812345678);
}
void diag_service(void)
{
    unsigned status=rd(target,CAP_STATUS), state=status&15;
    if(phase==CLEANUP) {
        if(state==CAP_STATE_END) wr(target,CAP_COMMAND,CAP_CMD_STOP);
        if(state==CAP_STATE_IDLE) { gen_wr(GEN_COMMAND,GEN_CMD_STOP); restore(); target->fault=7; }
        else if(now_ticks()>=deadline) { gen_wr(GEN_COMMAND,GEN_CMD_STOP); target->fault=7; phase=IDLE; }
        return;
    }
    if(rd(target,CAP_ERRORS) || state==CAP_STATE_ERROR) { fail("capture_error"); return; }
    if(now_ticks()>deadline) { fail("timeout"); return; }
    switch(phase) {
    case ARM: if(state==CAP_STATE_IDLE) setup(); break;
    case START_GEN:
        if(state==CAP_STATE_FILL || state==CAP_STATE_WAIT) { gen_wr(GEN_COMMAND,GEN_CMD_START); advance(WAIT_END); }
        break;
    case WAIT_END:
        if(state!=CAP_STATE_END) break;
        if((status&0x110) || rd(target,CAP_RUN_FRAGMENTS)!=1 || rd(target,CAP_LAST_STATUS)!=1 ||
           rd(target,CAP_LAST_BYTES)!=SIZE || rd(target,CAP_LAST_FRAMES)!=4 ||
           rd(target,CAP_LAST_ADDR)!=address(probe)) { fail("extent"); break; }
        stamp[probe]=rd(target,CAP_LAST_TIMESTAMP_LO);
        stamp[probe]|=(uint64_t)rd(target,CAP_LAST_TIMESTAMP_HI)<<32;
        gen_wr(GEN_COMMAND,GEN_CMD_STOP); wr(target,CAP_COMMAND,CAP_CMD_STOP); advance(NEXT);
        break;
    case NEXT:
        if(state!=CAP_STATE_IDLE || (gen_rd(GEN_STATUS)&1)) break;
        if(++probe==PROBES) { probe=0; advance(VERIFY); } else advance(ARM);
        break;
    case VERIFY: {
        uint32_t base=address(probe);
        Xil_DCacheInvalidateRange((INTPTR)base,SIZE);
        for(unsigned i=0;i<SIZE/8;i++) {
            uint64_t value=Xil_In32(base+i*8);
            value|=(uint64_t)Xil_In32(base+i*8+4)<<32;
            uint64_t want=expected(i);
            if(value!=want) {
                snprintf(result,sizeof result,"addr=0x%08x,word=%u,want=%016llx,got=%016llx",
                         base,i,(unsigned long long)want,(unsigned long long)value);
                restore(); target->fault=7; return;
            }
        }
        if(++probe==PROBES) { strcpy(result,"pass"); restore(); }
        break;
    }
    default: break;
    }
}
