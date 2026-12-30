#include "hvps_power.h"
#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <strings.h>

#define IS(a,b) (strcmp((a),(b))==0)
#define APPEND(...) do { size_t used=strlen(out); snprintf(out+used, RESPONSE_SIZE-used, __VA_ARGS__); } while (0)
static const uint32_t hp_lo[]={AR_CAPTURE_HP_LOW}, hp_hi[]={AR_CAPTURE_HP_HIGH};
struct reg { const char *name; unsigned offset; char access; };
#define R(c,n,a) {#n,c##_##n,a}
static const struct reg cap_regs[]={
    R(CAP,COMMAND,'C'), R(CAP,STATUS,'R'), R(CAP,ERRORS,'R'), R(CAP,TRIGGER_ENABLE,'W'),
    R(CAP,N_FRAMES,'W'), R(CAP,N_PREV,'W'), R(CAP,N_FRAGMENTS,'W'), R(CAP,MEM_ADDR,'P'),
    R(CAP,HEADER_ID,'P'), R(CAP,AUX0,'P'), {"AUX1",40,'P'}, {"AUX2",44,'P'}, {"AUX3",48,'P'},
    {"AUX4",52,'P'}, {"AUX5",56,'P'}, {"AUX6",60,'P'}, {"AUX7",64,'P'},
    R(CAP,INT_PERIOD,'W'), R(CAP,INT_CTRL,'C'), R(CAP,LAST_ERROR_CODE,'R'),
    R(CAP,LAST_ERROR_ADDR,'R'), R(CAP,FIFO_LEVEL,'R'), R(CAP,FRAMES_CAPTURED,'R'),
    R(CAP,FRAMES_SENT,'R'), R(CAP,FRAMES_COMMITTED,'R'), R(CAP,FRAGMENTS_TOTAL,'R'),
    R(CAP,TRIG_ACCEPTED,'L'), R(CAP,TRIG_MISSED,'L'), R(CAP,FIFO_OVERFLOWS,'R'),
    R(CAP,AXI_ERRORS,'R'), R(CAP,CURRENT_ADDR,'R'), R(CAP,LAST_TIMESTAMP_LO,'R'),
    R(CAP,LAST_TIMESTAMP_HI,'R'), R(CAP,LAST_TRIG_DATA_LO,'R'), R(CAP,LAST_TRIG_DATA_HI,'R'),
    R(CAP,LAST_TRIG_SOURCE,'R'), R(CAP,LAST_ADDR,'R'), R(CAP,LAST_FRAMES,'R'), R(CAP,LAST_BYTES,'R'),
    R(CAP,LAST_STATUS,'R'), R(CAP,RUN_FRAGMENTS,'R'), R(CAP,TRIG_ACCEPTED_HI,'H'),
    R(CAP,TRIG_MISSED_HI,'H'), R(CAP,VERSION,'R'), R(CAP,BUFFER_BYTES,'P'), {0}
};
static const struct reg gen_regs[]={
    R(GEN,COMMAND,'C'), R(GEN,PAUSE,'C'), R(GEN,MODE,'W'), R(GEN,FRAME_WORDS,'W'),
    R(GEN,RATE_NUM,'W'), R(GEN,RATE_DEN,'W'), R(GEN,CONSTANT_LO,'W'), R(GEN,CONSTANT_HI,'W'),
    R(GEN,TRIG_MODE,'W'), R(GEN,TRIG_FIRST,'W'), R(GEN,TRIG_PERIOD,'W'), R(GEN,TRIG_WORD,'W'),
    R(GEN,EXT_WIDTH,'W'), R(GEN,STATUS,'R'), R(GEN,FRAME_INDEX,'R'), R(GEN,WORD_INDEX,'R'),
    R(GEN,WORDS_SENT,'R'), R(GEN,FRAMES_SENT,'R'), R(GEN,ALG_COUNT,'R'), R(GEN,EXT_COUNT,'R'),
    R(GEN,LAST_TRIG_FRAME,'R'), R(GEN,TIMESTAMP_LO,'R'), R(GEN,TIMESTAMP_HI,'R'), R(GEN,VERSION,'R'), {0}
};

int parse_u32(const char *s, uint32_t *value)
{
    if (!s || !isdigit((unsigned char)*s)) return 0;
    char *end;
    errno=0;
    unsigned long v=strtoul(s,&end,(s[0]=='0' && (s[1]=='x'||s[1]=='X')) ? 16 : 10);
    if (*end || errno || v>UINT32_MAX) return 0;
    *value=(uint32_t)v;
    return 1;
}
static struct channel *channel(const char *s)
{
    uint32_t n;
    return parse_u32(s,&n) && n && n<=channel_count ? &channels[n-1] : NULL;
}
static const struct reg *lookup(const struct reg *table,const char *name)
{
    for (;table->name;table++) if (!strcasecmp(name,table->name)) return table;
    return NULL;
}
static int idle(struct channel *c)
{
    unsigned state=rd(c,CAP_STATUS)&15;
    return !c->enabled && c->active<0 && (state==CAP_STATE_IDLE || state==CAP_STATE_END);
}
static const char *configure(struct channel *c, unsigned n, char **args)
{
    if (!n || n%2) return "SYNTAX";
    if (diag_busy() || (c ? !idle(c) : (gen_rd(GEN_STATUS)&1))) return "BUSY";
    struct config next={0};
    uint32_t g[GEN_EXT_WIDTH/4+1]={0}, period=0;
    if (c) { next=c->cfg; period=rd(c,CAP_INT_PERIOD); }
    else for (unsigned off=GEN_MODE;off<=GEN_EXT_WIDTH;off+=4) g[off/4]=gen_rd(off);
    for (unsigned i=0;i<n;i+=2) {
        const struct reg *r=lookup(c ? cap_regs : gen_regs,args[i]);
        uint32_t v;
        if (!r || r->access!='W' || !parse_u32(args[i+1],&v)) return "FIELD";
        if (!c) { g[r->offset/4]=v; continue; }
        switch(r->offset) {
        case CAP_N_FRAMES: next.frames=v; break;
        case CAP_N_PREV: next.prev=v; break;
        case CAP_N_FRAGMENTS: next.events=v; break;
        case CAP_TRIGGER_ENABLE: next.triggers=v; break;
        case CAP_INT_PERIOD: period=v; break;
        default: return "FIELD";
        }
    }
    if (c) {
        const char *error=validate_config(next);
        if (error) return error;
        set_config(c, next);
        wr(c,CAP_N_FRAMES,next.frames); wr(c,CAP_N_PREV,next.prev);
        wr(c,CAP_N_FRAGMENTS,next.events); wr(c,CAP_TRIGGER_ENABLE,next.triggers);
        wr(c,CAP_INT_PERIOD,period);
    } else {
        if (g[GEN_MODE/4]>1 || g[GEN_FRAME_WORDS/4]!=96 || !g[GEN_RATE_NUM/4] ||
            g[GEN_RATE_NUM/4]>g[GEN_RATE_DEN/4] || g[GEN_RATE_DEN/4]>65535 ||
            g[GEN_TRIG_MODE/4]>3 || g[GEN_TRIG_WORD/4]>=96 ||
            !g[GEN_EXT_WIDTH/4] || g[GEN_EXT_WIDTH/4]>255) return "RANGE";
        for (unsigned off=GEN_MODE;off<=GEN_EXT_WIDTH;off+=4) gen_wr(off,g[off/4]);
    }
    return NULL;
}
static const char *capture(struct channel *c,char *op,unsigned n,char **args,char *out)
{
    uint32_t s=rd(c,CAP_STATUS), state=s&15;
    if (IS(op,"configure")) return configure(c,n,args);
    if (IS(op,"start") && n==1) return begin_run(c,args[0]);
    if (n) return "SYNTAX";
    if (IS(op,"status") || IS(op,"stop")) {
        if (IS(op,"stop")) { if (diag_busy()) return "BUSY"; stop_run(c); }
        APPEND(" state=%u enabled=%d accepted=%d stop_pending=%d waiting_free=%d active=%d run=%s fault=%u errors=%u complete=%u partial=%u partial_frames=%u",
               state,c->enabled,c->accepted,!!c->stopping,c->waiting_free,c->active,c->run[0]?c->run:"none",c->fault,
               rd(c,CAP_ERRORS),c->last_complete,c->partial,c->partial_frames);
    } else if (IS(op,"config")) {
        APPEND(" frames=%u prev=%u events=%u triggers=%u",c->cfg.frames,c->cfg.prev,c->cfg.events,c->cfg.triggers);
    } else if (IS(op,"stats")) {
        uint32_t al=rd(c,CAP_TRIG_ACCEPTED), ah=rd(c,CAP_TRIG_ACCEPTED_HI);
        uint32_t ml=rd(c,CAP_TRIG_MISSED), mh=rd(c,CAP_TRIG_MISSED_HI);
        APPEND(" accepted=%llu missed=%llu fragments=%u fifo_overflows=%u axi_errors=%u clear_uptime_s=%u ps_bank_stalls=%u",
               ((unsigned long long)ah<<32)|al,((unsigned long long)mh<<32)|ml,
               rd(c,CAP_FRAGMENTS_TOTAL),rd(c,CAP_FIFO_OVERFLOWS),rd(c,CAP_AXI_ERRORS),c->last_clear,c->bank_stalls);
    } else if (diag_busy()) return "BUSY";
    else if (IS(op,"trigger")) {
        if (state!=CAP_STATE_WAIT || !(c->cfg.triggers&4) || !c->enabled) return "NOT_ARMED";
        wr(c,CAP_INT_CTRL,1U | (rd(c,CAP_INT_CTRL)&2U));
    } else if (IS(op,"clear-stats")) {
        if (!idle(c)) return "BUSY";
        wr(c,CAP_COMMAND,CAP_CMD_CLEAR_STATS);
        c->bank_stalls=0;
        c->last_clear=(uint32_t)(now_ticks()/COUNTS_PER_SECOND);
    } else if (IS(op,"clear-errors")) {
        if (c->enabled || c->active>=0 || (s&0x110) ||
            (state!=CAP_STATE_IDLE && !(state==CAP_STATE_ERROR && (s&512)))) return "BUSY";
        if (rd(c,CAP_ERRORS) || state==CAP_STATE_ERROR) wr(c,CAP_COMMAND,CAP_CMD_CLEAR_ERROR);
        if (rd(c,CAP_ERRORS) || (rd(c,CAP_STATUS)&15)!=CAP_STATE_IDLE) return "FAULT";
        c->fault=0;
        clear_quarantine(c);
    } else return "COMMAND";
    return NULL;
}
static const char *generator(char *op,unsigned n,char **a,char *out)
{
    uint32_t state=gen_rd(GEN_STATUS);
    if (IS(op,"configure")) return configure(NULL,n,a);
    if (n) return "SYNTAX";
    if (IS(op,"config") || IS(op,"stats") || IS(op,"status")) {
        unsigned lo=IS(op,"config") ? GEN_PAUSE : IS(op,"stats") ? GEN_WORDS_SENT : GEN_STATUS;
        unsigned hi=IS(op,"config") ? GEN_EXT_WIDTH : IS(op,"stats") ? GEN_LAST_TRIG_FRAME : GEN_WORD_INDEX;
        for (const struct reg *r=gen_regs;r->name;r++) if (r->offset>=lo && r->offset<=hi)
            APPEND(" %s=%u",r->name,gen_rd(r->offset));
    } else if (diag_busy()) return "BUSY";
    else if (IS(op,"start")) {
        if (state&1) return "BUSY";
        gen_wr(GEN_COMMAND,GEN_CMD_START);
        if (!(gen_rd(GEN_STATUS)&1)) return "START_FAILED";
    } else if (IS(op,"stop")) gen_wr(GEN_COMMAND,GEN_CMD_STOP);
    else if (IS(op,"pause") || IS(op,"resume")) gen_wr(GEN_PAUSE,IS(op,"pause"));
    else if (IS(op,"clear-stats")) gen_wr(GEN_COMMAND,GEN_CMD_CLEAR_STATS);
    else return "COMMAND";
    return NULL;
}
static void ring_summary(struct channel *c, char *out)
{
    unsigned d = c->number;
    struct bank *last = tail_bank(c);
    unsigned faulty = last && last->state == QUARANTINE;
    unsigned sending = c->checked && c->banks[c->head].state == SENDING;
    unsigned hashing = c->used - c->checked - (c->active >= 0) - faulty;
    int head = c->used ? (int)c->head : -1;
    int next = c->used < c->capacity ? (int)slot_index(c, c->used) : -1;
    APPEND(" d%u_total=%u d%u_used=%u d%u_free=%u d%u_bank_bytes=%u",
           d,c->capacity,d,c->used,d,c->capacity-c->used,d,c->slot_bytes);
    APPEND(" d%u_ready=%u d%u_sending=%u d%u_crc=%u d%u_faulted=%u",
           d,c->checked-sending,d,sending,d,hashing,d,faulty);
    APPEND(" d%u_head=%d d%u_active=%d d%u_next=%d d%u_config_bytes=%u",
           d,head,d,c->active,d,next,d,stride(c->cfg)*c->cfg.events);
}

static const char *ddr_command(unsigned n, char **a, char *out)
{
    int map = IS(a[1],"map"), list = IS(a[1],"banks");
    if (!map && !list && !IS(a[1],"status")) return "SYNTAX";
    if (n != 2 && !(n == 3 && !map) && !(n == 5 && list)) return "SYNTAX";
    struct channel *selected = n >= 3 ? channel(a[2]) : NULL;
    if (n >= 3 && !selected) return "NO_DEVICE";

    /* A reply must fit in RESPONSE_SIZE even with 3 channels and 64-bit seq. */
    uint32_t offset = 0, limit = selected ? 20 : 6;
    if (n == 5 && (!parse_u32(a[3], &offset) || !parse_u32(a[4], &limit) ||
                   !limit || limit > 20)) return "RANGE";
    for (unsigned i = 0; i < channel_count; ++i) {
        struct channel *c = &channels[i];
        if (selected && c != selected) continue;
        if (map) {
            APPEND(" d%u=0x%08x..0x%08x d%u_hp=0x%08x..0x%08x",
                   i+1,c->pool,c->pool+POOL_SIZE-1,i+1,hp_lo[i],hp_hi[i]);
            continue;
        }
        ring_summary(c, out);
        if (!list) continue;
        APPEND(" d%u_offset=%u", i+1, offset);
        for (uint32_t j = offset; j < c->used && j-offset < limit; ++j) {
            uint32_t index = slot_index(c, j);
            struct bank *b = &c->banks[index];
            APPEND(" d%u_%u=0x%08x,%u,%s,%s,%llu,%u,%u", i+1,index,b->base,c->slot_bytes,
                   bank_names[b->state],b->run,b->seq,b->events,b->bytes);
        }
    }
    return NULL;
}

static const char *dispatch(unsigned n,char **a,char *out)
{
    if (n==1 && IS(a[0],"info")) {
        APPEND(" board=1 protocol=2 firmware=control-" CONTROL_VERSION " channels=%u",(unsigned)channel_count);
        if (!control_ready()) APPEND(" mode=diagnostic");
        append_identity(out);
#if AR_HAVE_HVPS
        append_hvps_init(out);
#else
        APPEND(" hvps_init=unavailable");
#endif
        return NULL;
    }
    if (n==2 && IS(a[0],"diag") && IS(a[1],"ps")) { diag_ps(out); return NULL; }
    if (!control_ready()) return "PL_UNAVAILABLE";
    if (n==1 && (IS(a[0],"devices") || IS(a[0],"status"))) {
        int devices=IS(a[0],"devices");
        APPEND(" gen0=%u",gen_rd(devices ? GEN_VERSION : GEN_STATUS));
        for(unsigned i=0;i<channel_count;i++) {
            struct channel *c=&channels[i];
            APPEND(" d%u=%u",i+1,rd(c,devices ? CAP_VERSION : CAP_STATUS));
            if (!devices) APPEND(" d%u_banks=%u/%u d%u_error=%u",i+1,c->used,
                                 c->capacity,i+1,rd(c,CAP_ERRORS)|c->fault);
        }
        if (devices) APPEND(" capture_ops=config,configure,start,stop,trigger,status,stats,clear-errors,clear-stats gen_ops=config,configure,start,stop,pause,resume,status,stats,clear-stats");
#if AR_HAVE_HVPS
        if (devices) APPEND(" hvps_diag=read,axi,%sexpanders,snapshot,gpio%s"
                            " hvps_ops=status,config,configure%s hvps_fields=dac,cathode hvps_ec_mask=0x%03x",
                            ARAGATZ_HVPS_LAB ? "spi," : "", ARAGATZ_HVPS_LAB ? "" : ",irq",
                            ARAGATZ_HVPS_LAB ? "" : ",on,off",
                            (unsigned)ARAGATZ_HVPS_EC_MASK);
#endif
        return NULL;
    }
    if (n && IS(a[0],"hvps")) {
#if AR_HAVE_HVPS
        return hvps_command(n-1,a+1,out);
#else
        return "HVPS_UNAVAILABLE";
#endif
    }
#if AR_HAVE_HVPS
#if !ARAGATZ_HVPS_LAB
    if (hvps_power_held() && n>=3 && IS(a[0],"diag")) return "HVPS_ACTIVE";
#endif
    if (hvps_busy() && ((n>=3 && IS(a[0],"capture") && IS(a[2],"start")) ||
                        (n>=2 && IS(a[0],"gen") && IS(a[1],"start")) ||
                        (n>=3 && IS(a[0],"diag")))) return "BUSY";
#endif
    if (n>=3 && IS(a[0],"capture")) {
        struct channel *c=channel(a[1]);
        return c ? capture(c,a[2],n-3,a+3,out) : "NO_DEVICE";
    }
    if (n>=2 && IS(a[0],"gen")) return generator(a[1],n-2,a+2,out);
    if (n>=3 && IS(a[0],"reg")) {
        struct channel *c=a[2][0]=='d' ? channel(a[2]+1) : NULL;
        if (!c && !IS(a[2],"gen0")) return "NO_DEVICE";
        const struct reg *table=c ? cap_regs : gen_regs;
        if (n==3 && IS(a[1],"list")) {
            for (;table->name;table++) APPEND(" %s=0x%x,%c",table->name,table->offset,table->access);
            return NULL;
        }
        const struct reg *r=n>=4 ? lookup(table,a[3]) : NULL;
        if (!r) return "REGISTER";
        if (n==5 && IS(a[1],"write")) return configure(c,2,a+3);
        if (n!=4 || !IS(a[1],"read")) return "SYNTAX";
        if (c && r->access=='H') (void)rd(c,r->offset==CAP_TRIG_ACCEPTED_HI ? CAP_TRIG_ACCEPTED : CAP_TRIG_MISSED);
        APPEND(" value=0x%08x",c ? rd(c,r->offset) : gen_rd(r->offset));
        return NULL;
    }
    if (n >= 2 && IS(a[0],"ddr")) return ddr_command(n,a,out);
    if (n==2 && IS(a[0],"time") && IS(a[1],"status")) {
        APPEND(" clock=%s gtu_ns=%u sync=unknown",AR_CLOCK,AR_GTU_NS);
        if (!AR_GTU_NS) {
            uint32_t hi,lo;
            do {
                hi=gen_rd(GEN_TIMESTAMP_HI);
                lo=gen_rd(GEN_TIMESTAMP_LO);
            } while (hi!=gen_rd(GEN_TIMESTAMP_HI));
            APPEND(" generator_ticks=%llu",((unsigned long long)hi<<32)|lo);
        } else {
            for(unsigned i=0;i<channel_count;i++) {
                struct channel *c=&channels[i];
                uint32_t sec,gtu;
                do {
                    sec=rd(c,CAP_LAST_TIMESTAMP_HI); gtu=rd(c,CAP_LAST_TIMESTAMP_LO);
                } while (sec!=rd(c,CAP_LAST_TIMESTAMP_HI));
                APPEND(" d%u_last_seconds=%u d%u_last_gtu=%u",i+1,sec,i+1,gtu);
            }
        }
        return NULL;
    }
    if (n>=3 && IS(a[0],"debug") && IS(a[1],"udp")) return log_control(n-2,a+2,out);
    if (n>=2 && IS(a[0],"diag") && IS(a[1],"hvps")) {
        if (n==2) return diag_hvps(0,out);
        if (n==3 && IS(a[2],"axi")) return diag_hvps(1,out);
        if (n==3 && IS(a[2],"expanders")) return diag_hvps_expanders(0,out);
        if (n==3 && IS(a[2],"snapshot")) return diag_hvps_expanders(1,out);
#if AR_HAVE_HVPS && !ARAGATZ_HVPS_LAB
        if (n==3 && IS(a[2],"irq")) return diag_hvps_irq(out);
#endif
        if (n==3 && IS(a[2],"gpio")) return diag_hvps_gpio(out);
        if (n==3 && IS(a[2],"spi")) {
#if ARAGATZ_HVPS_LAB
            return diag_hvps_spi(out);
#else
            return "HVPS_LAB_ONLY";
#endif
        }
        return "SYNTAX";
    }
    if (n==3 && IS(a[0],"diag") && IS(a[1],"hp0")) {
        struct channel *c=channel(a[2]); return c ? diag_start(c) : "NO_DEVICE";
    }
    if (n==2 && IS(a[0],"diag") && IS(a[1],"status")) { diag_status(out); return NULL; }
    return "COMMAND";
}
void command(char *line,char out[RESPONSE_SIZE])
{
    char *a[40],*ctx=NULL;
    unsigned n=0;
    for(char *t=strtok_r(line," ",&ctx);t;t=strtok_r(NULL," ",&ctx)) {
        if(n==40) { strcpy(out,"ERR SYNTAX"); return; }
        a[n++]=t;
    }
    strcpy(out,"OK");
    const char *error=dispatch(n,a,out);
    if(error) snprintf(out,RESPONSE_SIZE,"ERR %s",error);
    else if(n==2 && IS(a[0],"gen") && (IS(a[1],"start") || IS(a[1],"stop") ||
                                        IS(a[1],"pause") || IS(a[1],"resume")))
        log_printf("gen0 %s OK\r\n",a[1]);
    else if(n>=3 && IS(a[0],"capture") && (IS(a[2],"start") || IS(a[2],"stop")))
        log_printf("d%u %s requested\r\n",channel(a[1])->number,a[2]);
}
