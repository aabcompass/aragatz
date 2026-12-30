/* Linux register model for the HP0, independent queues and ownership regressions. */
#include <assert.h>
#include <sys/mman.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "hvps_power.h"
#include "lwip/tcp.h"

extern int start_application(void);
extern int transfer_data(void);

static const uint32_t capture_bases[] = {AR_CAPTURE_BASES};
static uint32_t registers[3][64],genr[64];
static int alias, queued, closed, throttle, flushes, invalidates;
static int hold_end;
static unsigned char tx[3200000 + RESPONSE_SIZE];
static struct tcp_pcb ports[2];
static struct udp_pcb logger;
static struct pbuf packet;
static unsigned char udp_payload[241];
static unsigned packets, uart_bytes;
static err_t send_result;

void __real_outbyte(char c) { (void)c; ++uart_bytes; }
int ipaddr_aton(const char *s,ip_addr_t *ip) {
    *ip=2;
    return !strcmp(s,"192.168.7.2");
}
const char *ipaddr_ntoa(const ip_addr_t *ip) {
    assert(*ip==2);
    return "192.168.7.2";
}
struct udp_pcb *udp_new(void) { return &logger; }
struct pbuf *pbuf_alloc(int layer,u16_t n,int type) {
    assert(layer==PBUF_TRANSPORT && type==PBUF_RAM && n<sizeof udp_payload);
    packet=(struct pbuf){n,udp_payload};
    return &packet;
}
err_t pbuf_take(struct pbuf *p,const void *data,u16_t n) {
    assert(p==&packet && n==p->tot_len);
    memcpy(udp_payload,data,n);
    udp_payload[n]=0;
    return ERR_OK;
}
err_t udp_sendto(struct udp_pcb *pcb,struct pbuf *p,const ip_addr_t *ip,u16_t port) {
    assert(pcb==&logger && p==&packet && *ip==2 && port==5004);
    ++packets;
    return send_result;
}
static XTime ticks;
void XTime_GetTime(XTime *t){*t=++ticks;}
void Xil_DCacheFlushRange(INTPTR addr, uint32_t n)
{
    assert(addr >= FIRST_POOL && n && n <= WORK_BYTES && n % 128 == 0);
    ++flushes;
    if (diag_busy()) return;
    unsigned number = (addr - FIRST_POOL) / POOL_SIZE;
    assert(number < channel_count);
    struct channel *c = &channels[number];
    assert(c->enabled && c->active >= 0);
    unsigned slot = (addr - c->pool) / c->slot_bytes;
    assert(slot < c->capacity && addr + n <= c->pool + (slot + 1) * c->slot_bytes);
    /* No maintenance on a PL writer or on an unacknowledged bank. */
    for (unsigned i = 0; i < c->used; ++i) {
        if (slot == slot_index(c, i)) assert(c->banks[slot].state == PREPARE);
    }
}
void Xil_DCacheInvalidateRange(INTPTR addr,uint32_t n){assert(addr>=FIRST_POOL&&n%128==0);invalidates++;}
#if AR_HAVE_HVPS
static uint32_t cath_scratch, hk_scratch;
static uint32_t cath[13] = {
    [0]=0xfffc0000U, [1]=0xfffffffeU, [2]=0xfffffffcU, [6]=0xffffffe3U, [12]=0xffff0123U
};
static unsigned hv_reads, hv_writes, fail_write;
/* Hardware starts on the falling edge. The first READY sample still reads 1.
 * The two engines take different numbers of simulated microseconds. */
static uint32_t hk[8] = {0, 0, 0xfffffffeU, 0, 0x1234, 0, 0x56, 0x78};
static unsigned started, remaining, skip_frame, stuck_frame, bad_setup, bad_restore;
static uint32_t frames[39][4];
static unsigned live_frames;
static uint32_t live_dac[12][3];
static unsigned gpio_model, intr_after, power_model;
static uint8_t power_data;
static void power_frame(void);
static uint8_t mcp[3][11];
static unsigned cath_writes, cath_offset[8], cath_fail;
static uint32_t cath_value[8];
#if !ARAGATZ_HVPS_LAB
static int dac_model;
#endif
/* Model the shared CS. While HAEN is clear a chip listens at address 0.
 * A read must have exactly one responder. */
static unsigned at_boot, missing_exp, wrong_olat;
static void init_frame(void)
{
    static const unsigned legacy[]={
        0x400534,0x420534,0x440534,0x400100,0x400200,0x400300,0x400400,
        0x400900,0x400a00,0x40002a,0x400600,0x40053c,0x4100ff
    };
    static const unsigned regs[]={0,5,1,2,3,4,6,7,10};
    unsigned word=hk[4], addr=(word>>8)&255;
    assert(hk[2]&1);
    if (started<=13) assert(word==legacy[started-1]);
    if (started<=12) {
        for (unsigned chip=0; chip<3; ++chip) {
            unsigned opcode=(mcp[chip][5]&8) ? 0x40+2*chip : 0x40;
            if ((word>>16)!=opcode || missing_exp==chip+1) continue;
            if (!addr) assert(mcp[chip][10]==0 && mcp[chip][2]==0);
            mcp[chip][addr]=word&255;
            if (addr==9) mcp[chip][10]=word&255;
        }
    } else {
        unsigned index=started-13;
        assert(addr==regs[index%9] && (word>>16)==0x41+2*(index/9));
        assert((word&255)==255 && addr!=8 && addr!=9);
        for (unsigned chip=0; chip<3; ++chip)
            assert(chip+1==missing_exp || (mcp[chip][5]&8));
    }
}

static uint32_t spi_read(unsigned offset) {
#if !ARAGATZ_HVPS_LAB
    assert(dac_model || (offset!=24 && offset!=28));
#endif
    if (offset==12 && intr_after && started>=intr_after) return 0xfffffffeU;
    if (offset==20) {
        assert(!remaining && (hk[2]&1) && started);
        if (power_model) return power_data;
        if (gpio_model) {
            unsigned opcode=hk[4]>>16, addr=(hk[4]>>8)&255;
            assert((opcode==0x41 || opcode==0x43 || opcode==0x45) && (hk[4]&255)==255);
            assert(addr<=10 && addr!=8);
            if (at_boot && missing_exp==1+(opcode-0x41)/2) return 0xffffff00U;
            if (at_boot && wrong_olat && opcode==0x45 && addr==10) return 0xffffff01U;
            return 0xffffff00U | mcp[(opcode-0x41)/2][addr];
        }
        return 0xffffffa0U + started;
    }
    if (offset==4) {
        unsigned delay = (hk[2]&1) ? 8 : 24;
        if (remaining && started==stuck_frame) return 0xfffffffeU;
        if (remaining) return 0xfffffffeU | (remaining-- == delay);
        return 0xffffffffU;
    }
    return hk[offset/4];
}
static void spi_write(unsigned offset, uint32_t value) {
    assert(!remaining);
    assert(offset==0 || offset==8 || offset==16 || offset==24 || offset==28);
#if !ARAGATZ_HVPS_LAB
    assert(dac_model || (offset!=24 && offset!=28));
    if (offset==0 && (value&1) && !(power_model && dac_model))
        assert((hk[2]&1)==!dac_model);
    if (bad_restore && offset==16 && value==0x1234) return;
#endif
    if (offset==0 && (value&1)) {
        assert(!hk[0]);
        if (power_model) started=0;
        assert(started<sizeof frames / sizeof frames[0]);
        frames[started][0]=hk[2]&1;
        frames[started][1]=hk[4];
        frames[started][2]=hk[6];
        frames[started][3]=hk[7];
    } else if (offset==0) {
        assert(hk[0]==1 && !value);
        ++started;
        if (at_boot) init_frame();
        if (power_model && (hk[2]&1)) power_frame();
        else if (power_model) {
            assert(live_frames < 12);
            live_dac[live_frames][0]=hk[4];
            live_dac[live_frames][1]=hk[6];
            live_dac[live_frames++][2]=hk[7];
        }
        if (started!=skip_frame) remaining = (hk[2]&1) ? 8 : 24;
    }
    if (bad_restore && offset==24 && value==0x56) return;
    if (bad_setup && offset==16 && (value==0x410000U || value==0x4100ffU)) return;
    hk[offset/4]=value;
}
#endif
/* The linked main wrapper must take the snapshot before echo main.
 * Make any late PS read, early PL access or unexpected offset fatal. */
static unsigned slcr_reads, afi_reads, pl_accesses;
static int in_main;
static const char *scenario(void) {
    const char *name = getenv("AR_MODEL_CASE");
    return name ? name : "normal";
}
#if ARAGATZ_BOOT_WDT
/* CPU0 private watchdog. Its clock runs without any lwIP callback or
 * transfer_data(). Enforce ownership and the two-write disable sequence. */
static uint32_t wd_control, wd_count;
static unsigned wd_writes, wd_key, wd_resets;
static void wd_write(UINTPTR a, uint32_t v)
{
    assert(strcmp(scenario(),"wdt_busy") && strcmp(scenario(),"wdt_route"));
    ++wd_writes;
    if (wd_key) {
        assert(a==0xf8f00634 && v==0x87654321);
        wd_key=0;
        if (strcmp(scenario(),"wdt_stop_error")) wd_control &= ~8U;
    } else if (a==0xf8f00634) {
        assert(in_main && v==0x12345678);
        wd_key=1;
    } else if (a==0xf8f00620) {
        assert(!in_main && !slcr_reads && !afi_reads && wd_writes==1 && v==1500000000U);
        wd_count=v;
    } else {
        assert(a==0xf8f00628);
        if (!in_main) assert(v==0xf09 && wd_writes==2);
        else assert(!v && wd_writes==5);
        if (strcmp(scenario(),"wdt_arm_error")) wd_control=v | (wd_control & 8U);
    }
}
static void wd_seconds(unsigned seconds)
{
    ticks+=(XTime)seconds*COUNTS_PER_SECOND;
    if (!(wd_control & 1U)) return;
    uint64_t ticks=400000000ULL*seconds/(((wd_control>>8)&255)+1U);
    if (ticks>=wd_count) {
        if (wd_control & 8U) ++wd_resets;
        wd_count=wd_control=0;
    } else wd_count-=(uint32_t)ticks;
}
#endif
static uint32_t ps_read(UINTPTR a) {
    assert(!in_main);
    const char *fault = scenario();
    if (a>=0xf8008000U) {
        ++afi_reads;
        unsigned port = (a-0xf8008000U)/4096;
        assert(port < channel_count);
        if ((a&4095)==0) return port==2 && !strcmp(fault,"width2");
        assert((a&4095)==0x14);
        return 0xf00U | (!port && !strcmp(fault,"width"));
    }
    ++slcr_reads;
    switch (a) {
    case 0xf8000100: return 0x30008;
    case 0xf8000104: return 0x20008;
    case 0xf8000108: return 0x1e008;
    case 0xf800010c: return !strcmp(fault,"pll") ? 0x3b : 0x3f;
    case 0xf8000120: return 0x1f000200;
    case 0xf8000124: return 0x0c200003;
    case 0xf8000140: return 0x00800101;
    case 0xf8000170: return !strcmp(fault,"divisor") ? 0x100a00 :
                            !strcmp(fault,"source") ? 0x100520 : 0x100500;
    case 0xf8000178: return !strcmp(fault,"throttle");
    case 0xf8000240: return !strcmp(fault,"reset");
    case 0xf800025c: return !strcmp(fault,"strap") ? 0x15 : 0x05;
    case 0xf8000900: return !strcmp(fault,"shifters") ? 10 : 15;
    default: abort();
    }
}
static unsigned resets, reset_locked, slcr_locked=1, gem=0x1c;
uint32_t Xil_In32(UINTPTR a) {
#if ARAGATZ_BOOT_WDT
    if (a==0xf8000258) {
        assert(!in_main && !slcr_reads && !wd_writes);
        return !strcmp(scenario(),"wdt_repeat") ? 0x20000 : 0x480000;
    }
    if (a==0xf800024c) { assert(!in_main); return !strcmp(scenario(),"wdt_route"); }
    if (a==0xf8f00628) return !strcmp(scenario(),"wdt_busy") ? 1U : wd_control;
    if (a==0xf8f00624) return wd_count;
#endif
    if (in_main) {
        if (a==0xf8000000) return reset_locked;
        if (a==0xf800000c) return slcr_locked;
        if (a==XPAR_XEMACPS_0_BASEADDR) return gem;
        if (a==0xf800012c || a==0xf8000150 || a==0xf8000218 ||
            (a>=0xe0100000 && a<0xe0100100)) return sd_read32(a);
    }
    if (a>=0xf8000000U) return ps_read(a);
    assert(in_main);
    ++pl_accesses;
#if AR_HAVE_HVPS
    /* Reject every undeclared offset and exercise the masks on status bits. */
    if (a >= 0x43c00000 && a < 0x43c30000) {
        ++hv_reads;
        if (a>=0x43c20000 && a<0x43c20020) return spi_read(a-0x43c20000);
        switch (a) {
        case 0x43c00000: case 0x43c00004: case 0x43c00008:
        case 0x43c00018: case 0x43c00030: return cath[(a-0x43c00000)/4];
        case 0x43c0003c: return cath_scratch;
        case 0x43c2007c: return hk_scratch;
        default: abort();
        }
    }
#endif
    for (unsigned i=0; i<channel_count; i++)
        if (a>=capture_bases[i] && a<capture_bases[i]+256)
            return registers[i][(a-capture_bases[i])/4];
    if(a>=GEN_BASE && a<GEN_BASE+256) return genr[(a-GEN_BASE)/4];
    assert(a>=FIRST_POOL && a<FIRST_POOL+channel_count*POOL_SIZE);
    return *(uint32_t*)a;
}
#define CREG(x) registers[0][(x)/4]
#define GREG(x) genr[(x)/4]
static void capture_event(unsigned channel, unsigned index) {
    uint32_t *r = registers[channel];
    unsigned size=128+768*r[CAP_N_FRAMES/4],addr=r[CAP_MEM_ADDR/4]+index*size;
    assert(addr >= channels[channel].pool && addr+size<=channels[channel].pool+POOL_SIZE);
    assert((index+1)*size <= r[CAP_BUFFER_BYTES/4]);
    uint64_t *p=(uint64_t*)(UINTPTR)(alias ? addr&~(POOL_SIZE/2U) : addr);
    p[0]=((uint64_t)index<<32)|r[CAP_HEADER_ID/4];
    p[1]=++r[CAP_LAST_TIMESTAMP_LO/4];
    p[2]=(uint64_t)ARAGATZ_TRIGGER_MAGIC<<32 | GREG(GEN_TRIG_FIRST);
    for(unsigned i=0;i<4;i++) p[i+3]=(uint64_t)r[CAP_AUX0/4+2*i+1]<<32|r[CAP_AUX0/4+2*i];
    for(unsigned i=7;i<16;i++) p[i]=0x1234567812345678ULL;
    for(unsigned i=16;i<size/8;i++) p[i]=(uint64_t)GREG(GEN_CONSTANT_HI)<<32|GREG(GEN_CONSTANT_LO);
    r[CAP_LAST_STATUS/4]=1; r[CAP_LAST_ADDR/4]=addr; r[CAP_LAST_FRAMES/4]=r[CAP_N_FRAMES/4];
    r[CAP_LAST_BYTES/4]=size; r[CAP_RUN_FRAGMENTS/4]=index+1; r[CAP_TRIG_ACCEPTED/4]++;
    if(r[CAP_RUN_FRAGMENTS/4]==r[CAP_N_FRAGMENTS/4]) r[CAP_STATUS/4]=CAP_STATE_END;
}
static void event(unsigned index) { capture_event(0, index); }
void Xil_Out32(UINTPTR a,uint32_t value) {
#if ARAGATZ_BOOT_WDT
    if (a>=0xf8f00620 && a<=0xf8f00634) { wd_write(a,value); return; }
#endif
    assert(in_main);
    switch (a) {
    case 0xf8000008: assert(value==0xdf0d && slcr_locked); slcr_locked=0; return;
    case 0xf8000004: assert(value==0x767b && !slcr_locked); slcr_locked=1; return;
    case 0xf8000200: assert(!gem && !slcr_locked && !reset_locked && value==1); ++resets; return;
    case XPAR_XEMACPS_0_BASEADDR: gem=value; return;
    }
    if (a>=0xe0100000 && a<0xe0100100) { sd_write32(a,value); return; }
    assert(a<0xf8000000U);
    ++pl_accesses;
#if AR_HAVE_HVPS
    if (a >= 0x43c00000 && a < 0x43c30000) {
        if (a<0x43c00034) {
            assert(!at_boot && hvps_busy());
            unsigned off = a-0x43c00000;
            assert(off==0 || off==8 || off==24 || off==48);
            assert(!(cath[1]&1) && cath_writes<8);
            if (off==8) assert(!(value&2));
            ++hv_writes;
            cath_offset[cath_writes]=off;
            cath_value[cath_writes++]=value;
            if (cath_writes!=cath_fail) cath[off/4]=value;
            return;
        }
        if (a>=0x43c20000 && a<0x43c20020) {
            ++hv_writes;
            spi_write(a-0x43c20000,value);
            return;
        }
        assert(a == 0x43c0003c || a == 0x43c2007c);
        ++hv_writes;
        if (hv_writes == fail_write) return;
        if (a == 0x43c0003c) cath_scratch = value;
        else hk_scratch = value;
        return;
    }
#endif
    if (a>=GEN_BASE && a<GEN_BASE+256) {
        if(a!=GEN_BASE) genr[(a-GEN_BASE)/4]=value;
        else if(value==GEN_CMD_START) { GREG(GEN_STATUS)=1; if(diag_busy()) event(0); }
        else if(value==GEN_CMD_STOP) GREG(GEN_STATUS)=0;
    } else {
        unsigned i=0;
        while (i<channel_count && !(a>=capture_bases[i] && a<capture_bases[i]+256)) i++;
        assert(i<channel_count);
        uint32_t *r=registers[i];
        if (a!=capture_bases[i]) r[(a-capture_bases[i])/4]=value;
        else if(value==CAP_CMD_START){
            assert((r[CAP_STATUS/4] & 0x11fU) == CAP_STATE_IDLE);
            r[CAP_STATUS/4]=CAP_STATE_FILL;
            r[CAP_RUN_FRAGMENTS/4]=0;
        }
        else if(value==CAP_CMD_STOP && r[CAP_STATUS/4]!=CAP_STATE_AFTER) {
            if (hold_end && r[CAP_STATUS/4] == CAP_STATE_END) return;
            r[CAP_STATUS/4]=CAP_STATE_IDLE;
        }
        else if(value==CAP_CMD_CLEAR_ERROR) r[CAP_ERRORS/4]=0;
    }
}
void tcp_abort(struct tcp_pcb *p){if(p->err) p->err(p->arg,ERR_ABRT); closed=1;}
err_t tcp_close(struct tcp_pcb *p){(void)p;closed=1;return 0;}
struct tcp_pcb* tcp_new(void){static unsigned i; assert(i<2); return &ports[i++];}
err_t tcp_bind(struct tcp_pcb*p,void*a,u16_t port){(void)p;(void)a;assert(port==5002||port==5003);return 0;}
struct tcp_pcb* tcp_listen(struct tcp_pcb*p){return p;}
void tcp_recved(struct tcp_pcb*p,u16_t n){(void)p;(void)n;}
u16_t pbuf_copy_partial(struct pbuf*p,void*out,u16_t n,u16_t off){memcpy(out,p->data+off,n);return n;}
void pbuf_free(struct pbuf*p){(void)p;}
err_t tcp_write(struct tcp_pcb*p,const void*buf,u16_t n,int flags){
    (void)p;(void)flags;
    if(throttle){throttle=0;return ERR_MEM;}
    assert(queued+n<(int)sizeof tx);memcpy(tx+queued,buf,n);queued+=n;return 0;
}
err_t tcp_output(struct tcp_pcb*p){(void)p;return 0;}
u16_t tcp_sndbuf(struct tcp_pcb*p){(void)p;return 2048;}
static void cmd(const char *s,const char *prefix){
    char input[512],out[RESPONSE_SIZE];strcpy(input,s);command(input,out);
    if(strncmp(out,prefix,strlen(prefix))){fprintf(stderr,"%s => %s\n",s,out);abort();}
}
static void check_hvps(void) {
    char query[]="devices", devices[RESPONSE_SIZE];
    command(query,devices);
#if !ARAGATZ_HVPS_LAB
    cmd("diag hvps spi","ERR HVPS_LAB_ONLY");
#if AR_HAVE_HVPS
    cmd("hvps all on extra","ERR SYNTAX");
    cmd("hvps all off extra","ERR SYNTAX");
#else
    cmd("hvps all configure cathode 0","ERR HVPS_UNAVAILABLE");
    cmd("hvps all config","ERR HVPS_UNAVAILABLE");
    cmd("hvps all configure dac 0","ERR HVPS_UNAVAILABLE");
#endif
#endif
#if AR_HAVE_HVPS
#if ARAGATZ_HVPS_LAB
    assert(strstr(devices," hvps_diag=read,axi,spi,expanders,snapshot,gpio hvps_ops="));
#else
    assert(strstr(devices," hvps_diag=read,axi,expanders,snapshot,gpio,irq hvps_ops=status,config,configure,on,off,init hvps_fields=dac,cathode hvps_ec_mask="));
#endif
    char mask[40];
    snprintf(mask,sizeof mask," hvps_ec_mask=0x%03x",hvps_ec_mask());
    assert(strstr(devices,mask));
    cmd("diag hvps gpio 0x09","ERR SYNTAX");
    cmd("diag hvps gpio snapshot","ERR SYNTAX");
    cmd("diag hvps expanders 0x400000","ERR SYNTAX");
    cmd("diag hvps snapshot 0x09","ERR SYNTAX");
    cmd("diag hvps snapshot gpio","ERR SYNTAX");
    cmd("diag hvps spi extra","ERR SYNTAX");
    cmd("diag hvps axi extra","ERR SYNTAX");
    cmd("reg write hvps START 1","ERR NO_DEVICE");
    assert(!hv_reads && !hv_writes);
    cmd("diag hvps","OK cath_base=0x43c00000 hk_base=0x43c20000 ready=1 spi_target=dac"
        " intr_level=0 adcv=0 gtu_width=3 divider=291 hvon=unknown hvok=unknown cathode_word=0x00000 transmit=0");
    assert(hv_reads==8 && !hv_writes);
    cath_scratch = 0x12345678;
    hk_scratch = 0xdeadbeef;
    char line[]="diag hvps axi", out[RESPONSE_SIZE];
    command(line,out);
    assert(strstr(out," axi=pass restored=1") && hv_writes==6);
    assert(cath_scratch==0x12345678 && hk_scratch==0xdeadbeef);
    for (fail_write=1;fail_write<=6;fail_write++) {
        hv_reads=hv_writes=0;
        cmd("diag hvps axi",fail_write<=4 ? "ERR HVPS_AXIL_READBACK" : "ERR HVPS_RESTORE");
        assert(hv_writes==(fail_write<=2 ? 4U : 6U) && hv_reads==hv_writes+2);
        if (fail_write!=5) assert(cath_scratch==0x12345678);
        if (fail_write!=6) assert(hk_scratch==0xdeadbeef);
        cath_scratch=0x12345678;
        hk_scratch=0xdeadbeef;
    }
    fail_write=0;
    puts("PASS: HVPS read masks, scratch test, readback and restore failures");
#else
    assert(!strstr(devices,"hvps_diag=") && !strstr(devices,"hvps_ec_mask="));
    cmd("hvps all status","ERR HVPS_UNAVAILABLE");
    cmd("diag hvps","ERR HVPS_UNAVAILABLE");
    cmd("diag hvps axi","ERR HVPS_UNAVAILABLE");
    cmd("diag hvps expanders","ERR HVPS_UNAVAILABLE");
    cmd("diag hvps snapshot","ERR HVPS_UNAVAILABLE");
    cmd("diag hvps gpio","ERR HVPS_UNAVAILABLE");
#endif
}
#if AR_HAVE_HVPS
static void gpio_fixture(void) {
    gpio_model=1;
    hk[3]=0xffffffffU;
    for (unsigned chip=0; chip<3; ++chip) {
        mcp[chip][0]=0x2a;
        mcp[chip][5]=0x3c;
    }
    mcp[0][9]=0x2a;
    mcp[1][9]=0x00;
    mcp[2][9]=0x22;
}

/* Validate all STARTs, including those for which READY was never confirmed. */
static void gpio_run(const char *expected, unsigned count) {
    uint32_t original[8];
    memcpy(original,hk,sizeof hk);
    char line[]="diag hvps gpio", out[RESPONSE_SIZE];
    started=0;
    command(line,out);
    assert(started==count && !memcmp(original,hk,sizeof hk));
    const unsigned addr[]={5,0,1,2,7};
    for (unsigned i=0; i<count; ++i) {
        unsigned chip=i<15 ? i/5 : i-15, reg=i<15 ? addr[i%5] : 9;
        assert(frames[i][0]==1 && frames[i][1]==(0x4100ffU+chip*0x20000U+reg*256U));
        assert(frames[i][2]==(ARAGATZ_HVPS_LAB ? 0 : original[6]));
        assert(frames[i][3]==(ARAGATZ_HVPS_LAB ? 0 : original[7]));
    }
    if (expected) {
        assert(!strcmp(out,expected));
        return;
    }
    char header[100];
    snprintf(header,sizeof header,"OK frames=18 restored=1 hvps_ec_mask=0x%03x ",
             hvps_ec_mask());
    assert(!strncmp(out,header,strlen(header)));
    assert(strstr(out," exp1_gpio=0x2a exp1_iodir=0x2a exp1_ipol=0x00"
                      " exp2_gpio=0x00 exp2_iodir=0x2a exp2_ipol=0x00"));
    int mixed=mcp[2][1]!=0;
    assert(strstr(out,mixed ? " exp3_gpio=0x3c exp3_iodir=0x27 exp3_ipol=0x2d" :
                              " exp3_gpio=0x22 exp3_iodir=0x2a exp3_ipol=0x00"));
    const char *on[]={"out0","out0","out0","out0","out0","out0","out0","out0","out0"};
    const char *ok[]={"in1","in1","in1","in0","in0","in0","in1","in0","in1"};
    if (mixed) {
        on[6]="in1"; ok[6]="in0";
        on[7]="in0"; ok[7]="out1";
        on[8]="out1"; ok[8]="in0";
    }
    for (unsigned k=0; k<9; ++k) {
        char pair[80], absent[32], prefix[32];
        snprintf(pair,sizeof pair," ec%u_hvon_pin=%s ec%u_hvok_pin=%s",k+1,on[k],k+1,ok[k]);
        snprintf(absent,sizeof absent," ec%u=not_connected",k+1);
        snprintf(prefix,sizeof prefix," ec%u_",k+1);
        if (hvps_ec_mask() & (1U<<k)) assert(strstr(out,pair) && !strstr(out,absent));
        else assert(strstr(out,absent) && !strstr(out,prefix));
    }
}

#if !ARAGATZ_HVPS_LAB
/* Every status request, including an invalid one, must leave PL alone. */
static void cached_status(const char *query, char *out) {
    char input[80];
    unsigned before=pl_accesses, frames_before=started;
    strcpy(input,query);
    command(input,out);
    assert(pl_accesses==before && started==frames_before);
}

/* Only explicit DAC jobs may use DATA2/3 or select the DAC engine. */
static void check_dac_job(void) {
    char out[RESPONSE_SIZE];
    const char *zero="hvps all configure dac 0";
    unsigned before=pl_accesses;
    cmd("hvps 9,7 config","OK id=0 result=idle frames=0 dac_known=0 cathode_known=0 error=none ec9_dac=unknown ec7_dac=unknown");
    cmd("hvps 7,9 configure dac 0","ERR HVPS_NEED_ALL_DAC");
    cmd("hvps all configure dac 0,1,2,3,4,5,6,7,4096","ERR HVPS_DAC");
    cmd("hvps all configure dac 1 dac 2","ERR SYNTAX");
    cmd("hvps 7,7 configure dac 1","ERR HVPS_EC");
    assert(pl_accesses==before);
    cmd(zero,"ERR HVPS_INTR_ACTIVE");
    gpio_fixture();
    mcp[2][9]=0;
    cmd("diag hvps gpio","OK frames=18 restored=1");
    assert(started==18);
    started=0;
    GREG(GEN_STATUS)=1; cmd(zero,"ERR BUSY"); GREG(GEN_STATUS)=0;
    channels[0].used=1; cmd(zero,"ERR BUSY"); channels[0].used=0;
    hk[0]=1; cmd(zero,"ERR HVPS_SPI_BUSY"); hk[0]=0;
    uint32_t original[8];
    hk[2]|=1; /* Exercise a real mux change and restore on every row. */
    memcpy(original,hk,sizeof hk);
    unsigned writes=hv_writes;
    cmd(zero,"OK accepted=1 id=1");
    assert(hvps_busy() && !started && writes==hv_writes);
    assert(!strcmp(reboot_check(),"BUSY"));
    cmd(zero,"ERR BUSY");
    cmd("diag hvps snapshot","ERR BUSY");
    cmd("diag hvps gpio","ERR BUSY");
    cmd("diag hvps axi","ERR BUSY");
    cmd("diag hp0 1","ERR BUSY");
    cmd("gen start","ERR BUSY");
    cmd("capture 1 start 11111111111111111111111111111111","ERR BUSY");
    dac_model=1;
    for (unsigned row=0; row<3; ++row) {
        transfer_data();
        assert(started==row+1 && hvps_busy()==(row<2));
        assert(!memcmp(hk,original,sizeof hk) && !frames[row][0]);
        for (unsigned col=1; col<=3; ++col)
            assert(frames[row][col]==((0x30U | (1U<<row))<<16));
        if (!row) {
            cached_status("hvps 7 config",out);
            assert(!strcmp(out,"OK id=1 result=pending frames=1 dac_known=0 cathode_known=0 error=none ec7_dac=unknown ec7_cathode=unknown"));
        }
    }
    cached_status("hvps all config",out);
    assert(!strcmp(out,"OK id=1 result=sent frames=3 dac_known=1 cathode_known=0 error=none"
                " ec1_dac=0 ec2_dac=0 ec3_dac=0 ec4_dac=0 ec5_dac=0 ec6_dac=0 ec7_dac=0 ec8_dac=0 ec9_dac=0"
                " ec1_cathode=unknown ec2_cathode=unknown ec3_cathode=unknown ec4_cathode=unknown"
                " ec5_cathode=unknown ec6_cathode=unknown ec7_cathode=unknown ec8_cathode=unknown ec9_cathode=unknown"));
    cached_status("hvps 9,7 status",out);
    assert(strstr(out,"source=gpio_cache valid=1 sample_id=1 ") && strstr(out,"ec9=off") && strstr(out,"ec7=off"));
    started=0;
    cmd("hvps 9,7,1 configure dac 4095,123,1","OK accepted=1 id=2");
    for (int i=0; i<4; ++i) transfer_data();
    const uint32_t expected[3][4]={{0,0x310010,0x310000,0x3107b0},
                                   {0,0x320000,0x320000,0x320000},
                                   {0,0x340000,0x340000,0x34fff0}};
    assert(started==3 && !memcmp(frames,expected,sizeof expected));
    cmd("hvps 9,7 configure dac 0,1,2","ERR HVPS_DAC");
    cmd("hvps 9,8,7 config","OK id=2 result=sent frames=3 dac_known=1 cathode_known=0 error=none ec9_dac=4095 ec8_dac=0 ec7_dac=123");

    started=0;
    if (!strcmp(scenario(),"dac_timeout")) stuck_frame=2;
    else if (!strcmp(scenario(),"dac_restore")) bad_restore=1;
    else if (!strcmp(scenario(),"dac_intr")) intr_after=1;
    else skip_frame=2;
    cmd("hvps 8 configure dac 2","OK accepted=1 id=3");
    for (int i=0; i<5; ++i) transfer_data();
    assert(!hvps_busy() && started==(intr_after || bad_restore ? 1U : 2U));
    cached_status("hvps 7 config",out);
    assert(strstr(out,"id=3 result=failed ") && strstr(out,"dac_known=0") && strstr(out,"ec7_dac=unknown"));
    assert(strstr(out,bad_restore ? "frames=0 dac_known=0 cathode_known=0 error=HVPS_SPI_RESTORE" :
                      intr_after ? "frames=1 dac_known=0 cathode_known=0 error=HVPS_INTR_ACTIVE" :
                      stuck_frame ? "frames=1 dac_known=0 cathode_known=0 error=HVPS_DAC_TIMEOUT" :
                                    "frames=1 dac_known=0 cathode_known=0 error=HVPS_DAC_UNCONFIRMED"));
    cmd("hvps 7 configure dac 0","ERR HVPS_NEED_ALL_DAC");
    if (stuck_frame || bad_restore) {
        cmd(zero,"ERR HVPS_SPI_LOCKED");
        cmd("diag hvps snapshot","ERR HVPS_SPI_LOCKED");
    } else {
        skip_frame=started=intr_after=0;
        cmd(zero,"OK accepted=1 id=4");
        for (int i=0; i<4; ++i) transfer_data();
        assert(started==3 && !memcmp(hk,original,sizeof hk));
        cmd("hvps 7 config","OK id=4 result=sent frames=3 dac_known=1 cathode_known=0 error=none ec7_dac=0");
    }
    printf("PASS: %s DAC job, GPIO cache and failure handling\n",scenario());
}

static void check_ec_status(void) {
    char out[RESPONSE_SIZE];
    const unsigned mask=hvps_ec_mask();
    gpio_fixture();
    cached_status("hvps all status",out);
    assert(strstr(out,"OK source=gpio_cache valid=0 sample_id=0 age_ms=unknown error=none "));
    assert(strstr(out," ec7=unknown ec8=unknown ec9=unknown"));
    assert(strstr(out,mask==0x1ff ? " ec1=unknown " : " ec1=not_connected "));
    const char *invalid[]={"0","10","7,7","7,","all,9","-1","1,,2","01"};
    for (unsigned i=0; i<sizeof invalid/sizeof *invalid; ++i) {
        char query[80];
        snprintf(query,sizeof query,"hvps %s status",invalid[i]);
        cached_status(query,out);
        assert(!strcmp(out,"ERR HVPS_EC"));
    }
    cached_status("hvps all status extra",out);
    assert(!strcmp(out,"ERR SYNTAX"));

    /* Reproduce the mountain board, with random levels on unused ECs. */
    mcp[0][9]=0xff; mcp[1][9]=0x19; mcp[2][9]=0;
    cmd("diag hvps gpio","OK frames=18 restored=1");
    assert(started==18);
    GREG(GEN_STATUS)=1;
    mcp[2][9]=0x3f;
    ticks+=60ULL*COUNTS_PER_SECOND;
    cached_status("hvps 9,1,7 status",out);
    assert(strstr(out,"OK source=gpio_cache valid=1 sample_id=1 age_ms=60000 error=none "));
    const char *nine=strstr(out," ec9=off ec9_code=0 ec9_hvon_pin=out0 ec9_hvok_pin=in0");
    const char *one=strstr(out,mask==0x1ff ? " ec1=on_ok ec1_code=3 " : " ec1=not_connected ");
    const char *seven=strstr(out," ec7=off ec7_code=0 ec7_hvon_pin=out0 ec7_hvok_pin=in0");
    assert(nine && one && seven && nine<one && one<seven && !strstr(out," ec8"));
    GREG(GEN_STATUS)=0;

    /* GPINTEN on an unused chip must also block the entire GPIO read. */
    mcp[0][2]=1;
    gpio_run("ERR HVPS_GPIO_IRQ_ENABLED",4);
    cached_status("hvps all status",out);
    assert(strstr(out,"valid=0 sample_id=1 age_ms=unknown error=HVPS_GPIO_IRQ_ENABLED "));
    assert(strstr(out," ec7=unknown") && !strstr(out,"_code="));
    mcp[0][2]=0;
    mcp[2][7]=1;
    gpio_run("ERR HVPS_GPIO_PENDING",15);
    cached_status("hvps 7 status",out);
    assert(strstr(out,"error=HVPS_GPIO_PENDING ") && strstr(out," ec7=unknown"));
    mcp[2][7]=0;

    /* Both HVON and HVOK can be inputs. IPOL affects inputs only. */
    mcp[2][0]=0x3f; mcp[2][1]=0x3f; mcp[2][9]=0x18;
    mcp[1][1]=0xff; mcp[1][9]=0x2a;
    started=0;
    cmd("diag hvps gpio","OK frames=18 restored=1");
    cached_status("hvps all status",out);
    assert(strstr(out,"valid=1 sample_id=2 age_ms=0 error=none "));
    assert(strstr(out," ec7=on_ok ec7_code=3 ec7_hvon_pin=in1 ec7_hvok_pin=in1"
                      " ec8=on_not_ok ec8_code=1 ec8_hvon_pin=in1 ec8_hvok_pin=in0"
                      " ec9=unexpected ec9_code=2 ec9_hvon_pin=in0 ec9_hvok_pin=in1"));
    if (mask==0x1ff) assert(strstr(out," ec4=off ec4_code=0 ec4_hvon_pin=out0 ec4_hvok_pin=in0"));
    else assert(strstr(out," ec1=not_connected ec2=not_connected ec3=not_connected"
                          " ec4=not_connected ec5=not_connected ec6=not_connected "));
    started=0;
    cmd("diag hvps snapshot","OK frames=27 restored=1");
    cached_status("hvps 8 status",out);
    assert(strstr(out,"sample_id=2 ") && strstr(out," ec8=on_not_ok ") && !strstr(out," ec7"));
    puts("PASS: cached HVPS status, EC order, age, errors, wiring, pin direction and codes");
}
#endif

static void check_gpio(void) {
    gpio_fixture();
    unsigned writes=hv_writes;
    hk[3]=0xfffffffeU; gpio_run("ERR HVPS_INTR_ACTIVE",0); hk[3]=0xffffffffU;
    GREG(GEN_STATUS)=1; gpio_run("ERR BUSY",0); GREG(GEN_STATUS)=0;
    channels[0].used=1; gpio_run("ERR BUSY",0); channels[0].used=0;
    hk[0]=1; gpio_run("ERR HVPS_SPI_BUSY",0); hk[0]=0;
    assert(hv_writes==writes);
    for (unsigned chip=0; chip<3; ++chip) {
        const unsigned invalid[]={0x00,0xff,0x34,0x38};
        for (unsigned j=0; j<sizeof invalid/sizeof invalid[0]; ++j) {
            mcp[chip][5]=invalid[j];
            gpio_run("ERR HVPS_GPIO_IOCON",chip*5+1);
        }
        mcp[chip][5]=0x3c;
        mcp[chip][2]=0x80; gpio_run("ERR HVPS_GPIO_IRQ_ENABLED",chip*5+4); mcp[chip][2]=0;
        mcp[chip][7]=0x01; gpio_run("ERR HVPS_GPIO_PENDING",chip*5+5); mcp[chip][7]=0;
    }
    for (intr_after=15; intr_after<=18; ++intr_after)
        gpio_run("ERR HVPS_INTR_ACTIVE",intr_after);
    intr_after=0;
    for (skip_frame=1; skip_frame<=18; ++skip_frame)
        gpio_run("ERR HVPS_EXP_UNCONFIRMED",skip_frame);
    skip_frame=0;
    gpio_run(NULL,18);
    mcp[2][0]=0x27; mcp[2][1]=0x2d; mcp[2][9]=0x3c;
    gpio_run(NULL,18);
    puts("PASS: GPIO preflight on all chips, INTR, 18 reads, EC wiring, pin direction and inversion");
}

static void check_snapshot(void) {
    const char *test="diag hvps snapshot";
    uint32_t original[8];
    memcpy(original,hk,sizeof hk);
    unsigned before=hv_writes;
    GREG(GEN_STATUS)=1; cmd(test,"ERR BUSY"); GREG(GEN_STATUS)=0;
    channels[0].used=1; cmd(test,"ERR BUSY"); channels[0].used=0;
    hk[0]=1; cmd(test,"ERR HVPS_SPI_BUSY"); hk[0]=0;
    assert(!started && hv_writes==before);
    bad_setup=1; cmd(test,"ERR HVPS_SPI_SETUP"); bad_setup=0;
    assert(!started && !memcmp(original,hk,sizeof hk));

    /* DATAOUT returns 0xffffffa1..0xffffffbb in frame order. */
    char line[]="diag hvps snapshot", out[RESPONSE_SIZE];
    command(line,out);
    assert(!strcmp(out,"OK frames=27 restored=1"
        " exp1_iodir=0xa1 exp1_iocon=0xa2 exp1_ipol=0xa3 exp1_gpinten=0xa4 exp1_defval=0xa5"
        " exp1_intcon=0xa6 exp1_gppu=0xa7 exp1_intf=0xa8 exp1_olat=0xa9"
        " exp2_iodir=0xaa exp2_iocon=0xab exp2_ipol=0xac exp2_gpinten=0xad exp2_defval=0xae"
        " exp2_intcon=0xaf exp2_gppu=0xb0 exp2_intf=0xb1 exp2_olat=0xb2"
        " exp3_iodir=0xb3 exp3_iocon=0xb4 exp3_ipol=0xb5 exp3_gpinten=0xb6 exp3_defval=0xb7"
        " exp3_intcon=0xb8 exp3_gppu=0xb9 exp3_intf=0xba exp3_olat=0xbb"
        " hvon=unknown hvok=unknown"));
    assert(started==27 && !memcmp(original,hk,sizeof hk));
    const unsigned opcodes[]={0x41,0x43,0x45}, addresses[]={0,5,1,2,3,4,6,7,10};
    for (unsigned i=0; i<27; ++i) {
        uint32_t word=(opcodes[i/9]<<16) | (addresses[i%9]<<8) | 0xffU;
        assert(frames[i][0]==1 && frames[i][1]==word);
        assert(frames[i][2]==(ARAGATZ_HVPS_LAB ? 0 : original[6]));
        assert(frames[i][3]==(ARAGATZ_HVPS_LAB ? 0 : original[7]));
    }
    /* Stop at the first missing READY edge, even on the last read.
     * Never send partial data or retry a frame. */
    for (skip_frame=1; skip_frame<=27; ++skip_frame) {
        started=0;
        strcpy(line,test);
        command(line,out);
        assert(!strcmp(out,"ERR HVPS_EXP_UNCONFIRMED"));
        assert(started==skip_frame && !memcmp(original,hk,sizeof hk));
    }
    started=skip_frame=0;
    puts("PASS: 27 fixed MCP23S08 reads, exact reply, restore and stop on every missed READY edge");
}
static void check_expanders(void) {
    const char *test="diag hvps expanders";
    uint32_t original[8];
    memcpy(original,hk,sizeof hk);
    unsigned before=hv_writes;
    GREG(GEN_STATUS)=1; cmd(test,"ERR BUSY"); GREG(GEN_STATUS)=0;
    channels[0].used=1; cmd(test,"ERR BUSY"); channels[0].used=0;
    channels[0].stopping=1; cmd(test,"ERR BUSY"); channels[0].stopping=0;
    hk[0]=1; cmd(test,"ERR HVPS_SPI_BUSY"); hk[0]=0;
    remaining=3; cmd(test,"ERR HVPS_SPI_BUSY"); remaining=0;
    assert(hv_writes==before && !started);
    bad_setup=1; cmd(test,"ERR HVPS_SPI_SETUP"); bad_setup=0;
    assert(!started && !memcmp(original,hk,sizeof hk));
    const uint32_t expected[]={0x4100ff,0x4105ff,0x4300ff,0x4305ff,0x4500ff,0x4505ff};
    cmd("diag hvps expanders","OK frames=6 restored=1 exp1_iodir=0xa1 exp1_iocon=0xa2"
        " exp2_iodir=0xa3 exp2_iocon=0xa4 exp3_iodir=0xa5 exp3_iocon=0xa6 hvon=unknown hvok=unknown");
    assert(started==6 && !memcmp(original,hk,sizeof hk));
    for (unsigned i=0; i<6; ++i)
        assert(frames[i][0] && frames[i][1]==expected[i] &&
               frames[i][2]==(ARAGATZ_HVPS_LAB ? 0 : original[6]) &&
               frames[i][3]==(ARAGATZ_HVPS_LAB ? 0 : original[7]));
    started=0; skip_frame=4;
    cmd("diag hvps expanders","ERR HVPS_EXP_UNCONFIRMED");
    assert(started==4 && !memcmp(original,hk,sizeof hk));
    started=skip_frame=0;
    puts("PASS: six IODIR/IOCON read frames, no DAC select at START, restore, busy and missing READY edge");
}
#endif

#if ARAGATZ_HVPS_LAB
static void check_dac(void) {
    unsigned reads=hv_reads, writes=hv_writes;
    cmd("hvps 4,1 config","OK id=0 result=idle frames=0 dac_known=0 cathode_known=0 error=none ec4_dac=unknown ec1_dac=unknown");
    cmd("hvps 1 status","OK id=0 result=idle frames=0 dac_known=0 cathode_known=0 error=none ec1_id=0 ec1_result=idle"
        " ec1_error=none ec1_hvon=unknown ec1_hvok=unknown ec1_age_ms=unknown");
    cmd("hvps all on","ERR HVPS_ON_BLOCKED");
    cmd("hvps 2 off","ERR HVPS_OFF_UNCONFIRMED");
    cmd("hvps all configure cathode 0 cathode 2","ERR SYNTAX");
    cmd("hvps all configure dac 1 dac 2","ERR SYNTAX");
    cmd("hvps 1,1 configure dac 1","ERR HVPS_EC");
    cmd("hvps 0 configure dac 1","ERR HVPS_EC");
    cmd("hvps 10 configure dac 1","ERR HVPS_EC");
    cmd("hvps 1,,2 configure dac 1","ERR HVPS_EC");
    cmd("hvps 1, configure dac 1","ERR HVPS_EC");
    cmd("hvps 1,2 configure dac 1,2,3","ERR HVPS_DAC");
    cmd("hvps all configure dac 0,1,2,3,4,5,6,7,4096","ERR HVPS_DAC");
    cmd("hvps all configure dac 1,2,3,4,5,6,7,8,9,0","ERR HVPS_DAC");
    cmd("hvps all configure dac 1,","ERR HVPS_DAC");
    cmd("hvps all configure dac -1","ERR HVPS_DAC");
    cmd("hvps all configure dac 0x100","ERR HVPS_DAC");
    cmd("hvps all configure dac 4294967296","ERR HVPS_DAC");
    cmd("hvps 1 configure dac 1","ERR HVPS_NEED_ALL_DAC");
    assert(reads==hv_reads && writes==hv_writes);
    GREG(GEN_STATUS)=1; cmd("hvps all configure dac 0","ERR BUSY"); GREG(GEN_STATUS)=0;
    channels[0].used=1; cmd("hvps all configure dac 0","ERR BUSY"); channels[0].used=0;
    cmd("hvps 9,8,7,6,5,4,3,2,1 configure dac 9,8,7,6,5,4,3,2,1","OK accepted=1 id=1");
    assert(hvps_busy() && !started && writes==hv_writes);
    assert(!strcmp(reboot_check(),"BUSY"));
    cmd("hvps all configure dac 0","ERR BUSY");
    cmd("diag hvps spi","ERR BUSY");
    cmd("diag hvps axi","ERR BUSY");
    cmd("diag hvps expanders","ERR BUSY");
    cmd("diag hvps snapshot","ERR BUSY");
    cmd("diag hvps gpio","ERR BUSY");
    cmd("diag hp0 1","ERR BUSY");
    cmd("gen start","ERR BUSY");
    cmd("capture 1 start 11111111111111111111111111111111","ERR BUSY");
    transfer_data();
    assert(started==1 && hvps_busy());
    reads=hv_reads; writes=hv_writes;
    cmd("hvps 4 status","OK id=1 result=pending frames=1 dac_known=0 cathode_known=0 error=none ec4_id=1 ec4_result=pending");
    assert(hv_reads==reads && hv_writes==writes);
    transfer_data(); assert(started==2 && hvps_busy());
    transfer_data(); assert(started==3 && !hvps_busy());
    const uint32_t full[3][4]={{0,0x310010,0x310040,0x310070},
                               {0,0x320020,0x320050,0x320080},
                               {0,0x340030,0x340060,0x340090}};
    assert(!memcmp(frames,full,sizeof full));
    cmd("hvps all config","OK id=1 result=sent frames=3 dac_known=1 cathode_known=0 error=none"
        " ec1_dac=1 ec2_dac=2 ec3_dac=3 ec4_dac=4 ec5_dac=5 ec6_dac=6 ec7_dac=7 ec8_dac=8 ec9_dac=9");
    started=0;
    cmd("hvps 4,1 configure dac 4095,0","OK accepted=1 id=2");
    for (int i=0; i<3; ++i) transfer_data();
    assert(started==3 && !frames[0][0] && frames[0][1]==0x310000 &&
           frames[0][2]==0x31fff0 && frames[0][3]==0x310070);
    assert(!memcmp(frames+1,full+1,2*sizeof full[0]));
    cmd("hvps 1,4,7 config","OK id=2 result=sent frames=3 dac_known=1 cathode_known=0 error=none ec1_dac=0 ec4_dac=4095 ec7_dac=7");
    cmd("hvps 7 status","OK id=2 result=sent frames=3 dac_known=1 cathode_known=0 error=none ec7_id=1 ec7_result=sent");
    started=0; skip_frame=2;
    cmd("hvps 2,8 configure dac 3","OK accepted=1 id=3");
    for (int i=0; i<4; ++i) transfer_data();
    assert(!hvps_busy() && started==2 && frames[1][1]==0x320030 && frames[1][3]==0x320030);
    cmd("hvps 2 status","OK id=3 result=failed frames=1 dac_known=0 cathode_known=0 error=HVPS_DAC_UNCONFIRMED"
        " ec2_id=3 ec2_result=failed ec2_error=HVPS_DAC_UNCONFIRMED");
    cmd("hvps 7 config","OK id=3 result=failed frames=1 dac_known=0 cathode_known=0 error=HVPS_DAC_UNCONFIRMED ec7_dac=unknown");
    cmd("hvps 7 configure dac 7","ERR HVPS_NEED_ALL_DAC");
    started=skip_frame=0;
    cmd("hvps all configure dac 0","OK accepted=1 id=4");
    for (int i=0; i<3; ++i) transfer_data();
    cmd("hvps 9 config","OK id=4 result=sent frames=3 dac_known=1 cathode_known=0 error=none ec9_dac=0");
    assert(started==3);
    started=0;
    puts("PASS: expander reads, DAC validation, grouping, snapshots, exclusion and recovery");
}

#endif

#if AR_HAVE_HVPS
static void finish_hvps(void) {
    for (unsigned i=0; i<24 && hvps_busy(); ++i) transfer_data();
    assert(!hvps_busy());
}

#if !ARAGATZ_HVPS_LAB
#include "power.h"
#else
static void power_frame(void) { abort(); }
#endif

#if ARAGATZ_HVPS_LAB
static void check_cathode(void) {
    unsigned reads=hv_reads, writes=hv_writes;
    cmd("hvps 1 configure cathode 1","ERR HVPS_NEED_ALL_CATHODE");
    cmd("hvps 1 configure dac 50 cathode 2","ERR HVPS_NEED_ALL_CATHODE");
    cmd("hvps all configure dac 50 cathode 0,1,2,3,2,3,2,1,4","ERR HVPS_CATHODE");
    cmd("hvps all configure cathode 3 dac 4096","ERR HVPS_DAC");
    cmd("hvps all configure cathode 1,2","ERR HVPS_CATHODE");
    cmd("hvps all configure cathode 00","ERR HVPS_CATHODE");
    cmd("hvps all configure cathode -1","ERR HVPS_CATHODE");
    cmd("hvps all configure cathode 1 dac","ERR SYNTAX");
    assert(hv_reads==reads && hv_writes==writes);
    cmd("hvps all configure cathode 1","ERR HVPS_CATHODE_TIMING");
    cath[6]=0xffffffe0U; cath[12]=0xffff0000U;
    cath[1]|=1; cmd("hvps all configure dac 1 cathode 0","ERR HVPS_ADCV_ACTIVE"); cath[1]&=~1U;
    cath[2]|=2; cmd("hvps all configure cathode 2","ERR HVPS_CATHODE_BUSY"); cath[2]&=~2U;
    cath[2]|=1; cmd("hvps all configure cathode 2","ERR HVPS_CATHODE_BUSY"); cath[2]&=~1U;
    GREG(GEN_STATUS)=1; cmd("hvps all configure cathode 2","ERR BUSY"); GREG(GEN_STATUS)=0;
    cmd("hvps all configure cathode 0,1,2,3,0,1,2,3,1","OK accepted=1 id=5");
    assert(hv_writes==writes && !started);
    transfer_data();
    assert(hvps_busy() && !started && cath_writes==5);
    const unsigned offsets[]={24,0,8,8,48};
    const uint32_t expected[]={0xffffffe3U,0xfffde4e4U,0xfffffffdU,0xfffffffcU,0xffff0009U};
    assert(!memcmp(cath_offset,offsets,sizeof offsets) && !memcmp(cath_value,expected,sizeof expected));
    cmd("hvps all configure dac 0","ERR BUSY");
    cmd("hvps 1 status","OK id=5 result=pending frames=0 dac_known=1 cathode_known=0");
    for (unsigned i=0; i<9; ++i) transfer_data();
    assert(hvps_busy());
    finish_hvps();
    reads=hv_reads; writes=hv_writes;
    cmd("hvps 9,4,1 config","OK id=5 result=written frames=0 dac_known=1 cathode_known=1 error=none"
        " ec9_dac=0 ec4_dac=0 ec1_dac=0 ec9_cathode=1 ec4_cathode=3 ec1_cathode=0");
    assert(hv_reads==reads && hv_writes==writes);
    cmd("diag hvps","OK cath_base=0x43c00000 hk_base=0x43c20000 ready=1 spi_target=dac"
        " intr_level=0 adcv=0 gtu_width=3 divider=9 hvon=unknown hvok=unknown cathode_word=0x1e4e4 transmit=0");
    cath_writes=0;
    cmd("hvps 9,4,1 configure cathode 2,0,3","OK accepted=1 id=6");
    finish_hvps();
    assert(!started && cath_writes==3 && cath_offset[0]==0 && cath[0]==0xfffee427U);
    cmd("hvps 4 status","OK id=6 result=written frames=0 dac_known=1 cathode_known=1 error=none"
        " ec4_id=6 ec4_result=written");
    cath_writes=0;
    cmd("hvps 4,1 configure cathode 3,0 dac 100,200","OK accepted=1 id=7");
    for (int i=0; i<3; ++i) transfer_data();
    assert(started==3 && !cath_writes && hvps_busy());
    finish_hvps();
    assert(cath[0]==0xfffee4e4U && cath_writes==3);
    cmd("hvps 1,4 config","OK id=7 result=written frames=3 dac_known=1 cathode_known=1 error=none"
        " ec1_dac=200 ec4_dac=100 ec1_cathode=0 ec4_cathode=3");
    started=cath_writes=0;
    cath[0]^=1;
    cmd("hvps 7 configure dac 1 cathode 1","ERR HVPS_CATHODE_CHANGED");
    cmd("hvps 7 configure cathode 1","ERR HVPS_NEED_ALL_CATHODE");
    assert(!started && !cath_writes);

    /* A DAC failure must never trigger the cathode write. */
    skip_frame=2;
    cmd("hvps all configure dac 0 cathode 0","OK accepted=1 id=8");
    finish_hvps();
    assert(started==2 && !cath_writes);
    started=skip_frame=0;
    /* If the cathode readback fails after the DAC transfer, retain the
     * known DAC values and withhold the unverified cathode image. */
    cath_fail=2;
    cmd("hvps all configure dac 1 cathode 0","OK accepted=1 id=9");
    finish_hvps();
    assert(started==3 && cath_writes==3 && !(cath[2]&1));
    cmd("hvps 1 config","OK id=9 result=failed frames=3 dac_known=1 cathode_known=0"
        " error=HVPS_CATHODE_TRANSMIT ec1_dac=1 ec1_cathode=unknown");
    started=cath_writes=cath_fail=0;
    cmd("hvps all configure cathode 3","OK accepted=1 id=10");
    transfer_data();
    assert(cath[0]==0xffffffffU);
    cath[0]^=1; finish_hvps();
    cmd("hvps 1 status","OK id=10 result=failed frames=0 dac_known=1 cathode_known=0 error=HVPS_CATHODE_CHANGED");
    cath_writes=0;
    cmd("hvps all configure cathode 0","OK accepted=1 id=11");
    finish_hvps();
    assert(cath[0]==0xfffc0000U && cath[12]==0xffff0009U && !started);
    cmd("hvps 1 config","OK id=11 result=written frames=0 dac_known=1 cathode_known=1 error=none"
        " ec1_dac=1 ec1_cathode=0");
    puts("PASS: manual cathode words, guarded GTU start, transport failures and combined jobs");
}

#endif

static void check_cathode_start(void) {
    hk[3]=1;
    cath[6]=0; cath[12]=0;
    cmd("hvps 1 configure cathode 1","ERR HVPS_NEED_ALL_CATHODE");
    cmd("hvps all configure cathode 0,1,2,3,0,1,2,3,1","OK accepted=1 id=1");
    finish_hvps();
    cmd("hvps 1 config","OK id=1 result=written frames=0 dac_known=0 cathode_known=1 error=none");
    cmd("hvps 9,4,1 configure cathode 2,0,3","OK accepted=1 id=2");
    finish_hvps();
    assert(!started && cath_writes==8 && cath[6]==3 && cath[12]==9 && (cath[0]&0x3ffff)==0x2e427);
    cmd("hvps 1 configure dac 1","ERR HVPS_NEED_ALL_DAC");

    /* Drop one AXI write at a time in the stopped profile. */
    const char *errors[]={"", "WIDTH", "DATA", "TRANSMIT", "RELEASE", "DIVIDER"};
    for (cath_fail=1; cath_fail<=5; ++cath_fail) {
        cath_writes=0;
        cath[0]=cath[2]=cath[6]=cath[12]=0;
        cmd("hvps all configure cathode 1","OK accepted=1");
        finish_hvps();
        char line[]="hvps 1 config", out[RESPONSE_SIZE], expected[80];
        command(line,out);
        snprintf(expected,sizeof expected,"cathode_known=0 error=HVPS_CATHODE_%s",errors[cath_fail]);
        assert(strstr(out,"result=failed") && strstr(out,expected));
        assert(!started && !cath[12]);
        if (cath_fail==4) {
            assert(cath[2]==1);
            cmd("hvps all configure cathode 1","ERR HVPS_CATHODE_BUSY");
        } else assert(!cath[2]);
    }
    puts("PASS: cathode-only startup and failure of each of the five AXI writes");
}

#if !ARAGATZ_HVPS_LAB
static void check_manual_job(void) {
    char out[RESPONSE_SIZE];
    const char *all3="hvps all configure cathode 3";
    const char *both="hvps all configure dac 0 cathode 3";
    unsigned before=pl_accesses;
    cmd("hvps 7 configure cathode 3","ERR HVPS_NEED_ALL_CATHODE");
    cmd("hvps all configure dac 0 cathode 4","ERR HVPS_CATHODE");
    cmd("hvps all configure cathode 3 dac 4096","ERR HVPS_DAC");
    cmd("hvps all configure cathode 3 cathode 2","ERR SYNTAX");
    assert(pl_accesses==before);
    cmd(all3,"ERR HVPS_INTR_ACTIVE");
    gpio_fixture();
    mcp[2][9]=0;
    cmd("diag hvps gpio","OK frames=18 restored=1");
    started=0;
    cmd(both,"ERR HVPS_CATHODE_TIMING");
    cath[6]&=~31U; cath[12]&=~0xffffU;
    cath[1]|=1; cmd(both,"ERR HVPS_ADCV_ACTIVE"); cath[1]&=~1U;
    cath[2]|=2; cmd(all3,"ERR HVPS_CATHODE_BUSY"); cath[2]&=~2U;
    GREG(GEN_STATUS)=1; cmd(all3,"ERR BUSY"); GREG(GEN_STATUS)=0;
    channels[0].used=1; cmd(all3,"ERR BUSY"); channels[0].used=0;
    assert(!started && !cath_writes && !hvps_busy());

    /* First remote test: the same nine codes as HV_setCathodeVoltageAll3. */
    cmd(all3,"OK accepted=1 id=1");
    assert(!cath_writes && hvps_busy() && !strcmp(reboot_check(),"BUSY"));
    cmd("gen start","ERR BUSY");
    cmd("diag hvps gpio","ERR BUSY");
    cmd("hvps all configure dac 0","ERR BUSY");
    transfer_data();
    const unsigned offsets[]={24,0,8,8,48};
    const uint32_t values[]={0xffffffe3U,0xffffffffU,0xfffffffdU,0xfffffffcU,0xffff0009U};
    assert(!started && cath_writes==5 && !memcmp(cath_offset,offsets,sizeof offsets));
    assert(!memcmp(cath_value,values,sizeof values));
    cached_status("hvps 7 config",out);
    assert(strstr(out,"id=1 result=pending frames=0 dac_known=0 cathode_known=0"));
    finish_hvps();
    cached_status("hvps 9,7 config",out);
    assert(!strcmp(out,"OK id=1 result=written frames=0 dac_known=0 cathode_known=1 error=none"
                       " ec9_dac=unknown ec7_dac=unknown ec9_cathode=3 ec7_cathode=3"));
    cached_status("hvps 9,7 status",out);
    assert(strstr(out,"source=gpio_cache valid=1 sample_id=1 ") && strstr(out,"ec9=off") && strstr(out,"ec7=off"));
    cmd("hvps 7 configure cathode 0 dac 2","ERR HVPS_NEED_ALL_DAC");
    cath_writes=0;
    cmd("hvps 9,7 configure cathode 1,2","OK accepted=1 id=2");
    finish_hvps();
    assert(!started && cath_writes==3 && (cath[0]&0x3ffff)==0x1efff);
    cmd("hvps 7,8,9 config","OK id=2 result=written frames=0 dac_known=0 cathode_known=1 error=none"
        " ec7_dac=unknown ec8_dac=unknown ec9_dac=unknown ec7_cathode=2 ec8_cathode=3 ec9_cathode=1");

    /* Check conditions again after admission and after DAC completion. */
    cath_writes=0;
    cmd(all3,"OK accepted=1 id=3");
    hk[3]=0; finish_hvps(); hk[3]=1;
    assert(!started && !cath_writes && (cath[0]&0x3ffff)==0x1efff);
    cmd("hvps 7 config","OK id=3 result=failed frames=0 dac_known=0 cathode_known=0 error=HVPS_INTR_ACTIVE");
    cmd("hvps 7 configure cathode 3","ERR HVPS_NEED_ALL_CATHODE");
    dac_model=1; intr_after=3;
    cmd(both,"OK accepted=1 id=4");
    finish_hvps();
    assert(started==3 && !cath_writes);
    cmd("hvps 9 config","OK id=4 result=failed frames=3 dac_known=1 cathode_known=0 error=HVPS_INTR_ACTIVE");
    started=intr_after=0; skip_frame=2;
    cmd(both,"OK accepted=1 id=5");
    finish_hvps();
    assert(started==2 && !cath_writes);
    cmd("hvps 9 config","OK id=5 result=failed frames=1 dac_known=0 cathode_known=0 error=HVPS_DAC_UNCONFIRMED");
    started=skip_frame=0;
    cmd(both,"OK accepted=1 id=6");
    for (unsigned i=0; i<3; ++i) transfer_data();
    assert(started==3 && !cath_writes);
    finish_hvps();
    assert(started==3 && cath_writes==3 && (cath[0]&0x3ffff)==0x3ffff);
    cmd("hvps 7 config","OK id=6 result=written frames=3 dac_known=1 cathode_known=1 error=none ec7_dac=0 ec7_cathode=3");
    started=cath_writes=0;
    cath[0]^=1;
    cmd("hvps 7 configure dac 1 cathode 1","ERR HVPS_CATHODE_CHANGED");
    cmd("hvps 7 configure cathode 0","ERR HVPS_NEED_ALL_CATHODE");
    cmd(all3,"OK accepted=1 id=7");
    transfer_data();
    cath[0]^=1;
    finish_hvps();
    cmd("hvps 7 config","OK id=7 result=failed frames=0 dac_known=1 cathode_known=0 error=HVPS_CATHODE_CHANGED");
    assert(!started && cath_writes==3);
    puts("PASS: production manual cathode and mixed jobs, interrupt and AXI guards");
}
#endif

#endif

#if ARAGATZ_HVPS_LAB
static void check_spi(const char *fault) {
    const char *test="diag hvps spi";
    uint32_t original[8];
    memcpy(original,hk,sizeof hk);
    hv_writes=0;
    GREG(GEN_STATUS)=1; cmd(test,"ERR BUSY"); GREG(GEN_STATUS)=0;
    channels[0].used=1; cmd(test,"ERR BUSY"); channels[0].used=0;
    channels[0].enabled=1; cmd(test,"ERR BUSY"); channels[0].enabled=0;
    hk[0]=1; cmd(test,"ERR HVPS_SPI_BUSY"); hk[0]=0;
    remaining=3; cmd(test,"ERR HVPS_SPI_BUSY"); remaining=0;
    assert(!hv_writes && !started);
    bad_setup=1; cmd(test,"ERR HVPS_SPI_SETUP"); bad_setup=0;
    assert(!started && !memcmp(original,hk,sizeof hk));
    cmd(test,"OK spi=pass exp_ready=1-0-1 exp_us=9 dac_ready=1-0-1 dac_us=25 restored=1");
    assert(started==2 && !memcmp(original,hk,sizeof hk));
    const uint32_t expected[2][4]={{1,0x410000,0,0},{0,0,0,0}};
    assert(!memcmp(frames,expected,sizeof expected));
    for (skip_frame=1; skip_frame<=2; skip_frame++) {
        started=0;
        cmd(test,skip_frame==1 ? "ERR HVPS_EXP_UNCONFIRMED" : "ERR HVPS_DAC_UNCONFIRMED");
        assert(started==skip_frame && !memcmp(original,hk,sizeof hk));
    }
    skip_frame=started=0;
    check_expanders();
    check_snapshot();
    check_dac();
    check_cathode();
    assert(!memcmp(original,hk,sizeof hk));
    if (!strcmp(fault,"restore")) {
        bad_restore=1;
        cmd(test,"ERR HVPS_SPI_RESTORE");
        assert(started==2 && hk[6]!=original[6]);
    } else {
        stuck_frame=!strcmp(fault,"exp") ? 1 : 2;
        cmd(test,stuck_frame==1 ? "ERR HVPS_EXP_TIMEOUT" : "ERR HVPS_DAC_TIMEOUT");
        assert(remaining && started==stuck_frame && !hk[0]);
    }
    unsigned writes=hv_writes;
    cmd(test,"ERR HVPS_SPI_LOCKED");
    cmd("hvps all configure dac 0","ERR HVPS_SPI_LOCKED");
    cmd("diag hvps expanders","ERR HVPS_SPI_LOCKED");
    cmd("diag hvps snapshot","ERR HVPS_SPI_LOCKED");
    cmd("diag hvps gpio","ERR HVPS_SPI_LOCKED");
    assert(hv_writes==writes);
    printf("PASS: SPI both frames, READY, unconfirmed, %s fault and lockout\n",fault);
}
#endif
static void check_udp(void) {
    cmd("debug udp on","ERR NO_DESTINATION");
    cmd("debug udp test","ERR UDP_DISABLED");
    cmd("debug udp set 192.168.7.2 5004","OK enabled=0");
    cmd("debug udp on","OK enabled=1");
    assert(!packets);
    transfer_data();
    assert(packets==1 && !strcmp((char *)udp_payload,"Aragatz UDP on\r\n"));
    cmd("debug udp test","OK enabled=1");
    transfer_data();
    assert(packets==2 && !strcmp((char *)udp_payload,"Aragatz UDP test\r\n"));
    assert(uart_bytes==strlen("Aragatz UDP on\r\nAragatz UDP test\r\n"));
    cmd("gen start","OK");
    cmd("gen stop","OK");
    transfer_data();
    assert(packets==3 && !strcmp((char *)udp_payload,"gen0 start OK\r\ngen0 stop OK\r\n"));
    cmd("debug udp status","OK enabled=1 host=192.168.7.2 port=5004 dropped_bytes=0 queued_bytes=0 tx_packets=3");
    send_result=ERR_MEM;
    cmd("debug udp test","OK enabled=1");
    transfer_data();
    cmd("debug udp status","OK enabled=1 host=192.168.7.2 port=5004 dropped_bytes=18 queued_bytes=0 tx_packets=3 tx_bytes=63 send_errors=1 last_err=-1");
    send_result=ERR_OK;
    cmd("debug udp off","OK enabled=0");
    cmd("gen stop","OK");
    transfer_data();
    assert(packets==4);
}
static void open_data(struct tcp_pcb *peer){memset(peer,0,sizeof *peer);queued=closed=0;assert(ports[1].accept(ports[1].arg,peer,0)==0);}
static void feed(struct tcp_pcb*p,const char*s){struct pbuf buf={strlen(s),(const unsigned char*)s};assert(p->recv(p->arg,p,&buf,0)==0);}
static const char *prepare="reboot prepare 0123456789abcdef\n";
static void open_ctl(struct tcp_pcb *p,unsigned peer)
{
    memset(p,0,sizeof *p);
    IP4_ADDR(&p->remote_ip,192,168,7,peer);
    queued=closed=0;
    assert(ports[0].accept(ports[0].arg,p,ERR_OK)==ERR_OK);
}
static void reject_reboot(unsigned peer,const char *line,const char *expected)
{
    struct tcp_pcb p;
    open_ctl(&p,peer);
    feed(&p,line);
    transfer_data();
    tx[queued]=0;
    assert(closed && !resets && !strcmp((char *)tx,expected));
}
#if ARAGATZ_BOOT_WDT
static void check_watchdog(void)
{
    const char *test=scenario();
    struct tcp_pcb p;
    if (!strcmp(test,"wdt_timeout") || !strcmp(test,"wdt_repeat")) {
        assert(wd_control==0xf09 && wd_writes==2);
        open_data(&p);
        feed(&p,"NEXT ALL\n");
        transfer_data();
        assert(closed && !memcmp(tx,"EMPTY\n",6));
        reject_reboot(3,prepare,"ERR REBOOT_PEER\n");
        reject_reboot(2,"info extra\n","ERR COMMAND\n");
        reject_reboot(2,"\n","ERR COMMAND\n");
        open_ctl(&p,2);
        feed(&p,"inf");
        wd_seconds(59);
        assert(wd_count==25000000U && !wd_resets && wd_writes==2);
        wd_seconds(1);
        assert(wd_resets==1 && !resets);
        return;
    }
    int skipped=!strcmp(test,"wdt_route") || !strcmp(test,"wdt_busy");
    assert(wd_writes==(skipped ? 0U : 2U));
    wd_seconds(59);
    if (!strcmp(test,"wdt_other")) {
        open_ctl(&p,2);
        feed(&p,"devices\n");
        assert(wd_writes==5 && !wd_control);
        transfer_data();
        assert(closed && !memcmp(tx,"OK ",3));
    }
#if AR_HAVE_HVPS
    if (!strcmp(test,"wdt_gpio")) {
        /* A rejected GPIO request must not confirm boot. On success
         * keep the normal EC7..9 wiring and SPI restoration. */
        gpio_fixture();
        mcp[0][2]=1;
        open_ctl(&p,2);
        feed(&p,"diag hvps gpio\n");
        transfer_data();
        tx[queued]=0;
        assert(closed && !strcmp((char *)tx,"ERR HVPS_GPIO_IRQ_ENABLED\n"));
        assert(wd_writes==2 && wd_control==0xf09 && started==4);
        mcp[0][2]=0;
        started=0;
        open_ctl(&p,2);
        feed(&p,"diag hvps gpio\n");
        transfer_data();
        tx[queued]=0;
        assert(closed && started==18 && wd_writes==5 && !wd_control);
        assert(strstr((char *)tx,"OK frames=18 restored=1 hvps_ec_mask=0x1c0 "));
        assert(strstr((char *)tx," ec6=not_connected ") && strstr((char *)tx," ec7_hvon_pin=out0"));
    }
#endif
    const char *expect=!strcmp(test,"wdt_route") ? "boot_wdt=cpu_only" :
                       !strcmp(test,"wdt_busy") ? "boot_wdt=in_use" :
                       !strcmp(test,"wdt_arm_error") ? "boot_wdt=arm_error" :
                       !strcmp(test,"wdt_stop_error") ? "boot_wdt=stop_error" :
                       "boot_wdt=confirmed";
    for (unsigned i=0; i<2; ++i) {
        open_ctl(&p,2);
        feed(&p,"  inf");
        feed(&p,"o  \n");
        assert(wd_writes==(skipped ? 0U : 5U) && !wd_key);
        transfer_data();
        tx[queued]=0;
        assert(closed && strstr((char*)tx,"firmware=control-3.16-wdt "));
        assert(strstr((char*)tx,expect));
        assert(strstr((char*)tx," wdt_timeout_s=60 reboot_status=0x00480000"));
        if (!strcmp(expect,"boot_wdt=confirmed"))
            assert(strstr((char*)tx,i ? " wdt_confirmed_s=180\n" : " wdt_confirmed_s=0\n"));
        else assert(!strstr((char*)tx," wdt_confirmed_s="));
        wd_seconds(180);
        assert(!wd_resets && !resets);
    }
}
#endif

static void challenge(struct tcp_pcb *p,char *confirm)
{
    open_ctl(p,2);
    feed(p,prepare);
    transfer_data();
    assert(!closed && queued==38 && !memcmp(tx,"OK challenge=0123456789abcdef",29));
#if ARAGATZ_BOOT_WDT
    assert(!wd_control && wd_writes==5);
#endif
    snprintf(confirm,64,"reboot confirm %.24s\n",tx+13);
    p->sent(p->arg,p,queued);
    queued=0;
}
static void check_reboot(void)
{
    struct tcp_pcb p, reader={0};
    char confirm[64];
    reject_reboot(3,prepare,"ERR REBOOT_PEER\n");
    reject_reboot(2,"reboot\n","ERR REBOOT_CONFIRM\n");
    reject_reboot(2,"reboot confirm whatever\n","ERR REBOOT_CONFIRM\n");
    reset_locked=1;
    reject_reboot(2,prepare,"ERR REBOOT_LOCKED\n");
    reset_locked=0;
    if (control_ready()) {
        GREG(GEN_STATUS)=1;
        reject_reboot(2,prepare,"ERR BUSY\n");
        GREG(GEN_STATUS)=0;
        channels[0].used=1;
        assert(!strcmp(reboot_check(),"BUSY"));
        channels[0].used=0;
        open_data(&reader);
        reject_reboot(2,prepare,"ERR BUSY\n");
        reader.err(reader.arg,ERR_ABRT);
    }
    challenge(&p,confirm);
    confirm[15]='f';
    feed(&p,confirm);
    transfer_data();
    tx[queued]=0;
    assert(!strcmp((char *)tx,"ERR REBOOT_CONFIRM\n") && closed && !resets);
    challenge(&p,confirm);
    ticks+=5ULL*COUNTS_PER_SECOND;
    transfer_data();
    assert(closed && !resets);
    challenge(&p,confirm);
    reset_locked=1;
    feed(&p,confirm);
    transfer_data();
    tx[queued]=0;
    assert(!strcmp((char *)tx,"ERR REBOOT_LOCKED\n") && closed && !resets);
    reset_locked=0;
    challenge(&p,confirm);
    feed(&p,confirm);
    transfer_data();
    assert(queued && !closed && !resets);
    p.err(p.arg,ERR_ABRT);
    transfer_data();
    assert(!resets);
    challenge(&p,confirm);
    feed(&p,confirm);
    transfer_data();
    ticks+=5ULL*COUNTS_PER_SECOND;
    transfer_data();
    assert(closed && !resets);
    challenge(&p,confirm);
    if (control_ready()) {
        memset(&reader,0,sizeof reader);
        assert(ports[1].accept(ports[1].arg,&reader,ERR_OK)==ERR_ABRT);
        closed=0;
    }
    feed(&p,confirm);
    throttle=1;
    transfer_data();
    assert(!queued && !closed && !resets);
    transfer_data();
    tx[queued]=0;
    char expected[80];
    snprintf(expected,sizeof expected,"OK accepted=1 reboot=1 ticket=%.25s",confirm+15);
    assert(!strcmp((char *)tx,expected) && !resets && !closed);
    p.sent(p.arg,&p,queued-1);
    transfer_data();
    assert(!resets && !closed);
    p.sent(p.arg,&p,1);
    assert(!resets && !closed);
    assert(p.recv(p.arg,&p,NULL,ERR_OK)==ERR_OK);
    transfer_data();
    transfer_data();
    assert(resets==1 && closed && slcr_locked && gem==0x1c);
    puts("PASS: reboot gate, connection, timeout, full TCP ACK and reset fallback");
}
static void wait_write(void)
{
    struct channel *c = &channels[0];
    for (unsigned i=0; i<c->slot_bytes / WORK_BYTES + 5; i++) {
        transfer_data();
        if (c->active >= 0 && c->banks[c->active].state == WRITING) return;
    }
    assert(0 && "Capture did not reach WRITING");
}
static void check_event_size_limits(void)
{
    cmd("capture 1 configure N_FRAMES 5209 N_FRAGMENTS 1", "OK");
    /* Largest frame count for two events including both preambles. */
    cmd("capture 1 configure N_FRAMES 87381 N_FRAGMENTS 2", "OK");
    cmd("capture 1 configure N_FRAMES 87382", "ERR RANGE");
    cmd("capture 1 configure N_FRAGMENTS 1", "OK");
    cmd("reg write d1 N_FRAMES 131072", "OK");
    assert(CREG(CAP_N_FRAMES)==131072 && stride(channels[0].cfg)==100663424);
    assert(channels[0].capacity == 2);
    cmd("capture 1 configure N_FRAMES 131073", "ERR RANGE");
    cmd("capture 1 configure N_FRAGMENTS 2", "ERR RANGE");
    /* With a 32-bit product this bank size would wrap to zero. */
    cmd("capture 1 configure N_FRAGMENTS 33554432", "ERR RANGE");
    cmd("capture 1 configure N_PREV 65", "ERR RANGE");
    assert(CREG(CAP_N_FRAMES)==131072 && CREG(CAP_N_FRAGMENTS)==1);
    assert(channels[0].cfg.frames==131072 && channels[0].cfg.events==1);
}
static void consume(unsigned number, unsigned expected_events)
{
    struct channel *c = &channels[number-1];
    struct bank *b = &c->banks[c->head];
    assert(c->used && b->state==READY && b->events==expected_events);
    struct tcp_pcb peer;
    open_data(&peer);
    feed(&peer,"NEXT ALL\n");
    assert(b->state==SENDING);
    for (unsigned i=0; i<sizeof tx / tcp_mss(&peer) + 2; ++i) {
        int before=queued;
        transfer_data();
        if (queued==before) break;
        peer.sent(peer.arg,&peer,queued-before);
    }
    unsigned char *body=memchr(tx,'\n',queued);
    assert(body && tx+queued-(body+1)==b->bytes);
    assert(!memcmp(body+1,(void *)(UINTPTR)b->base,b->bytes));
    char ack[96];
    snprintf(ack,sizeof ack,"ACK %s %llu %u\n",b->run,b->seq,b->crc);
    feed(&peer,ack);
    transfer_data();
    assert(closed && b->state==FREE && !memcmp(tx+queued-3,"OK\n",3));
}

static void check_ring(void)
{
    struct channel *c = &channels[0];
    /* A short STOP bank still belongs to the previous run. */
    assert(c->used==1 && c->head==1);
    cmd("capture 1 configure N_FRAGMENTS 100", "OK");
    cmd("capture 1 start 11111111111111111111111111111111", "ERR DRAIN_REQUIRED");
    assert(c->slot_bytes==6400);
    consume(1,1);
    cmd("ddr status 1","OK d1_total=838 d1_used=0 d1_free=838 d1_bank_bytes=320000");

    /* Start at the last slot to exercise the real pool boundary. */
    c->head=c->capacity-1;
    cmd("capture 1 start 11111111111111111111111111111111","OK");
    wait_write();
    assert(CREG(CAP_MEM_ADDR)==FIRST_POOL+837*320000U);
    for (unsigned i=0; i<99; ++i) event(i);
    struct tcp_pcb peer;
    open_data(&peer);
    feed(&peer,"NEXT 1\n");
    transfer_data();
    assert(queued==6 && !memcmp(tx,"EMPTY\n",6));
    assert(c->prepared_bytes == 2 * WORK_BYTES);
    event(99);
    hold_end = 1;
    transfer_data();
    assert(c->active < 0 && c->used == 1 && c->prepared_bytes == 2 * WORK_BYTES);
    hold_end = 0;
    transfer_data();
    assert(c->banks[837].state==HASHING && c->checked==0);
    assert(c->active==0 && c->banks[0].state==PREPARE);
    assert(c->banks[0].cursor==3 * WORK_BYTES);
    wait_write();
    assert(c->active==0 && CREG(CAP_MEM_ADDR)==FIRST_POOL);
    transfer_data();
    assert(c->banks[837].state==READY);
    for (unsigned i=0; i<12; ++i) event(i);
    CREG(CAP_TRIG_ACCEPTED)++;
    CREG(CAP_LAST_STATUS)=2;
    CREG(CAP_LAST_ADDR)=FIRST_POOL+12*3200U;
    CREG(CAP_LAST_FRAMES)=1;
    CREG(CAP_LAST_BYTES)=896;
    CREG(CAP_STATUS)=CAP_STATE_AFTER;
    cmd("capture 1 stop","OK");
    transfer_data();
    assert(c->stopping);
    CREG(CAP_STATUS)=CAP_STATE_FILL;
    for (int i=0; i<8; i++) transfer_data();
    assert(!c->stopping && !c->enabled && c->active<0 && c->partial_frames==1);
    assert(!c->prepared_bytes);
    assert(c->used==2 && c->checked==2 && c->banks[0].bytes==38400);
    char request[]="ddr banks 1 1 1", response[RESPONSE_SIZE];
    command(request,response);
    assert(strstr(response," d1_0=0x10000000,320000,ready,") && !strstr(response," d1_837="));
    cmd("ddr banks 1 0 21","ERR RANGE");
    consume(1,100);
    consume(1,12);
    assert(!c->used && !c->checked && c->head==1);

    /* Keep a three-slot fixture small enough for routine host regressions. */
    cmd("capture 1 configure N_FRAMES 2 N_FRAGMENTS 1","OK");
    assert(c->capacity==POOL_SIZE/1664U && c->capacity>65535U);
    c->capacity=3;
    cmd("capture 1 start 22222222222222222222222222222222","OK");
    for (unsigned j=0; j<3; j++) {
        wait_write();
        assert(c->active==(int)j);
        event(0);
        transfer_data();
    }
    for (int i=0; i<12; i++) transfer_data();
    assert(c->waiting_free && c->bank_stalls==1 && c->used==3 && c->active<0);
    unsigned long long seq=c->sequence;
    consume(1,1);
    wait_write();
    assert(!c->waiting_free && c->active==0 && c->head==1 && c->sequence==seq+1);
    cmd("capture 1 stop","OK");
    transfer_data();
    transfer_data();
    assert(c->used==2 && c->banks[0].state==FREE);
    consume(1,1);
    cmd("diag hp0 1","ERR BUSY");  /* only slot 2 remains */
    cmd("capture 1 start 33333333333333333333333333333333","OK");
    wait_write();
    CREG(CAP_ERRORS)=1;
    CREG(CAP_STATUS)=CAP_STATE_IDLE;
    transfer_data();
    assert(tail_bank(c)->state==QUARANTINE && !c->prepared_bytes);
    cmd("capture 1 clear-errors","OK");
    assert(c->used==1 && c->banks[2].state==READY);
    consume(1,1);
    assert(!c->used && !c->checked);
}

static void check_prepared_wrap(void)
{
    struct channel *c = &channels[0];
    cmd("capture 1 configure N_FRAMES 4 N_PREV 2 N_FRAGMENTS 1000", "OK");
    assert(c->capacity == 83 && c->slot_bytes == 3200000);
    c->head = 82;
    const unsigned chunks = (c->slot_bytes + WORK_BYTES - 1) / WORK_BYTES;
    int before = flushes;
    cmd("capture 1 start 44444444444444444444444444444444", "OK");
    wait_write();
    unsigned long long seq = c->sequence;
    for (unsigned i = 0; i < 1000; ++i) {
        transfer_data();
        event(i);
    }
    assert(c->used == 1 && c->active == 82 && c->sequence == seq);
    assert(c->prepared_bytes == c->slot_bytes && flushes - before == (int)(2 * chunks));
    assert(CREG(CAP_MEM_ADDR) == FIRST_POOL + 82 * c->slot_bytes);
    CREG(CAP_STATUS) |= 0x100U;  /* END with an outstanding AXI write */
    transfer_data();
    assert(c->active == 82 && !c->checked);
    CREG(CAP_STATUS) = CAP_STATE_END;
    transfer_data();
    assert(c->active == 0 && c->sequence == seq + 1 && c->used == 2);
    assert(CREG(CAP_MEM_ADDR) == FIRST_POOL && CREG(CAP_STATUS) == CAP_STATE_FILL);
    assert(flushes - before == (int)(2 * chunks) && c->banks[82].state == HASHING);
    struct tcp_pcb peer;
    open_data(&peer);
    feed(&peer, "NEXT 1\n");
    transfer_data();
    assert(queued == 6 && !memcmp(tx, "EMPTY\n", 6));
    for (unsigned i = 0; i < chunks; ++i) transfer_data();
    assert(c->active == 0 && c->used == 2 && c->checked == 1);
    consume(1, 1000);
    assert(c->prepared_bytes == c->slot_bytes && c->head == 0 && c->used == 1);
    cmd("capture 1 stop", "OK");
    transfer_data();
    transfer_data();
    assert(c->active < 0 && !c->prepared_bytes);
    assert(!c->used && c->head == 0);
    puts("PASS: prepared slot 82 to 0, START before CRC, STOP, verified transfer and ACK");
}

static void check_three_channels(void)
{
    cmd("capture 1 configure N_FRAGMENTS 1","OK");
    cmd("capture 2 configure N_FRAGMENTS 2","OK");
    cmd("capture 3 configure N_FRAGMENTS 3","OK");
    cmd("capture 1 start 11111111111111111111111111111111","OK");
    cmd("capture 2 start 22222222222222222222222222222222","OK");
    cmd("capture 3 start 33333333333333333333333333333333","OK");
    for (unsigned i=0; i<5; ++i) transfer_data();
    for (unsigned i=0; i<3; ++i) {
        assert(channels[i].active==0);
        assert(registers[i][CAP_MEM_ADDR/4]==FIRST_POOL+i*POOL_SIZE);
        capture_event(i,0);
    }
    cmd("capture 2 stop","OK");
    capture_event(2,1);
    capture_event(2,2);
    for (unsigned i=0; i<8; ++i) transfer_data();
    assert(channels[0].enabled && !channels[1].enabled && channels[2].enabled);
    assert(channels[0].active==1 && channels[1].active<0 && channels[2].active==1);
    capture_event(0,0);
    transfer_data();
    cmd("capture 1 stop","OK");
    cmd("capture 3 stop","OK");
    for (unsigned i=0; i<5; ++i) transfer_data();
    consume(1,1);
    consume(2,1);
    consume(3,3);
    consume(1,1);
    for (unsigned i=0; i<3; ++i) assert(!channels[i].used && channels[i].active<0);
    puts("PASS: three Capture queues, independent STOP and round-robin ACK");
}

static void check_diagnostic_mode(void) {
    int layout = !strcmp(scenario(),"layout");
    assert(ports[0].accept && !ports[1].accept && !control_ready());
    assert(layout ? pl_accesses>0 : !pl_accesses);
    unsigned accesses = pl_accesses;
    struct tcp_pcb peer={0};
    assert(ports[0].accept(ports[0].arg,&peer,0)==ERR_OK);
    feed(&peer,"diag ps\n");
    transfer_data();
    assert(closed && queued>0);
    tx[queued]=0;
#if ARAGATZ_BOOT_WDT
    assert(!wd_control && wd_writes==5);
#endif
    const char *reply=(const char *)tx;
    const char *why=layout ? "reason=LAYOUT" :
                    !strcmp(scenario(),"reset") ? "reason=FPGA_RESET" :
                    !strcmp(scenario(),"shifters") ? "reason=LEVEL_SHIFTERS" :
                    !strcmp(scenario(),"throttle") ? "reason=FCLK0_THROTTLE" :
                    !strncmp(scenario(),"width",5) ? "reason=HP_WIDTH" : "reason=FCLK0 ";
    assert(strstr(reply,why) && strstr(reply,"stage=pre_main ps_writes=0"));
    assert(strstr(reply,layout ? "ps=ok pl=failed" : "ps=mismatch pl=skipped"));
    if (!strcmp(scenario(),"width")) assert(strstr(reply,"hp0_rd=64 hp0_wr=32"));
    if (!strcmp(scenario(),"width2")) assert(strstr(reply,"hp2_rd=32 hp2_wr=64"));
    if (!layout && strncmp(scenario(),"width",5)) assert(!afi_reads);
    cmd("info","OK board=1 protocol=2");
    cmd("devices","ERR PL_UNAVAILABLE");
    cmd("capture 1 status","ERR PL_UNAVAILABLE");
    cmd("gen start","ERR PL_UNAVAILABLE");
    cmd("reg read d1 VERSION","ERR PL_UNAVAILABLE");
    cmd("hvps all status","ERR PL_UNAVAILABLE");
    cmd("diag hvps","ERR PL_UNAVAILABLE");
    cmd("diag hvps expanders","ERR PL_UNAVAILABLE");
    cmd("diag hvps snapshot","ERR PL_UNAVAILABLE");
    cmd("diag hvps gpio","ERR PL_UNAVAILABLE");
    cmd("diag hp0 1","ERR PL_UNAVAILABLE");
    cmd("hvps all configure dac 0","ERR PL_UNAVAILABLE");
    cmd("hvps all configure cathode 3","ERR PL_UNAVAILABLE");
    for (int i=0; i<10; ++i) transfer_data();
    check_reboot();
    assert(pl_accesses==accesses);
    printf("PASS: cached PS diagnostic, %s, no further PL access\n",why);
}

#if AR_HAVE_HVPS
static void before_boot(void)
{
    const char *test=scenario();
    at_boot=gpio_model=1;
    if (!strncmp(test,"power_",6)) hk[3]=1;
    for (unsigned chip=0; chip<3; ++chip) {
        /* Warm boot with retained settings or a fresh power-up. */
        int fresh=!strcmp(test,"init_cold") || (!strcmp(test,"init_mixed") && chip==1);
        mcp[chip][0]=0xff;
        if (!fresh) {
            mcp[chip][1]=mcp[chip][2]=mcp[chip][3]=mcp[chip][4]=0x3f;
            mcp[chip][5]=0x3c;
            mcp[chip][6]=mcp[chip][10]=0xff;
        }
    }
    if (!strcmp(test,"init_missing")) missing_exp=1;
    if (!strcmp(test,"init_missing3")) missing_exp=3;
    if (!strcmp(test,"init_olat")) wrong_olat=1;
    if (!strcmp(test,"init_stuck")) stuck_frame=4;
    if (!strcmp(test,"init_skipped")) skip_frame=8;
    if (!strcmp(test,"init_busy")) hk[0]=1;
    if (!strcmp(test,"init_restore")) bad_restore=1;
}

static int check_init(void)
{
    char input[]="info", out[RESPONSE_SIZE];
    unsigned reads=hv_reads, writes=hv_writes;
    command(input,out);
    hvps_boot_init(); /* idempotent even on failure */
    assert(hv_reads==reads && hv_writes==writes);
    if (!control_ready()) {
        assert(!started && !hv_reads && !hv_writes && strstr(out," hvps_init=skipped "));
        return 0;
    }
    assert(!cath_writes);
    const char *expected="hvps_init=ok hvps_init_frames=39 hvps_init_error=none";
    unsigned count=39;
    if (missing_exp) {
        count=missing_exp==1 ? 13 : 31;
        expected=missing_exp==1 ?
            "hvps_init=failed hvps_init_frames=13 hvps_init_error=READBACK hvps_init_exp=1" :
            "hvps_init=failed hvps_init_frames=31 hvps_init_error=READBACK hvps_init_exp=3";
        assert(strstr(out,"hvps_init_reg=iodir hvps_init_read=0x00 hvps_init_expected=0x2a"));
    } else if (wrong_olat) {
        expected="hvps_init=failed hvps_init_frames=39 hvps_init_error=READBACK hvps_init_exp=3";
        assert(strstr(out,"hvps_init_reg=olat hvps_init_read=0x01 hvps_init_expected=0x00"));
    } else if (stuck_frame) {
        count=4;
        expected="hvps_init=failed hvps_init_frames=3 hvps_init_error=HVPS_EXP_TIMEOUT";
    } else if (skip_frame) {
        count=8;
        expected="hvps_init=failed hvps_init_frames=7 hvps_init_error=HVPS_EXP_UNCONFIRMED";
    } else if (bad_restore) {
        expected="hvps_init=failed hvps_init_frames=39 hvps_init_error=HVPS_SPI_RESTORE";
    } else if (hk[0]) {
        count=0;
        expected="hvps_init=failed hvps_init_frames=0 hvps_init_error=HVPS_SPI_BUSY";
    } else {
        for (unsigned chip=0; chip<3; ++chip)
            for (unsigned reg=0; reg<=10; ++reg)
                assert(mcp[chip][reg]==(reg==0 ? 0x2a : reg==5 ? 0x3c : 0));
    }
    assert(started==count && strstr(out,expected));
    if (!stuck_frame && !bad_restore)
        assert(hk[2]==0xfffffffeU && hk[4]==0x1234 && hk[6]==0x56 && hk[7]==0x78);
    if (!strncmp(scenario(),"init_",5)) {
        struct tcp_pcb peer;
        open_ctl(&peer,2);
        feed(&peer,"info\n");
        transfer_data();
        tx[queued]=0;
        assert(closed && strstr((char*)tx,expected));
#if ARAGATZ_BOOT_WDT
        assert(strstr((char*)tx,"boot_wdt=confirmed") && !wd_control);
#endif
        char diag[]="diag hvps";
        command(diag,out);
        assert(strstr(out,expected));
#if !ARAGATZ_HVPS_LAB
        if (strstr(expected,"hvps_init=failed")) {
            cmd("hvps 7,8,9 init","ERR HVPS_INIT_REQUIRED");
            cmd("hvps all configure dac 0","ERR HVPS_INIT_REQUIRED");
            cmd("diag hvps irq","ERR HVPS_INIT_REQUIRED");
            cmd("hvps all on","ERR HVPS_INIT_REQUIRED");
            cmd("hvps all off","ERR HVPS_INIT_REQUIRED");
            cmd("hvps all configure cathode 3","ERR HVPS_INIT_REQUIRED");
            cmd("hvps all configure cathode 3 dac 0","ERR HVPS_INIT_REQUIRED");
            assert(!hvps_busy());
            cmd("hvps 9 config","OK id=0 result=idle frames=0 dac_known=0 cathode_known=0 error=none ec9_dac=unknown");
        }
        cached_status("hvps all status",out);
        assert(strstr(out,"valid=0 sample_id=0 age_ms=unknown") && strstr(out," ec7=unknown"));
#endif
        if (stuck_frame || bad_restore) cmd("diag hvps snapshot","ERR HVPS_SPI_LOCKED");
        assert(started==count && hv_writes==writes);
        printf("PASS: %s %s\n",scenario(),expected);
        return 1;
    }
    /* The remaining tests count frames and MMIO per diagnostic. */
    started=hv_reads=hv_writes=at_boot=gpio_model=0;
    memset(mcp,0,sizeof mcp);
    return 0;
}
#endif

int main(void){
    assert(slcr_reads==12 && !pl_accesses);
    in_main=1;
#if ARAGATZ_BOOT_WDT
    if (!strcmp(scenario(),"wdt_early")) {
        /* No GEM, no listener, no software pump. */
        assert(wd_control==0xf09 && wd_count==1500000000U);
        wd_seconds(60);
        assert(wd_resets==1 && !resets);
        return 0;
    }
#endif
    struct netif netif;
    ip_addr_t ip=0, mask=0, gateway=0;
    unsigned char mac[6]={0};
    assert(xemac_add(&netif,&ip,&mask,&gateway,mac,PLATFORM_EMAC_BASEADDR)==&netif);
#if LWIP_DHCP
    /* Same order as the Vitis echo main. Only GEM0 bypasses DHCP. */
    assert(dhcp_start(&netif)==ERR_OK);
    struct netif other={.ip_addr=ip};
    assert(dhcp_start(&other)==ERR_OK && !other.ip_addr);
#endif
    assert(ip && netif.ip_addr==ip);
    void *start=mmap((void*)(UINTPTR)FIRST_POOL,channel_count*POOL_SIZE,PROT_READ|PROT_WRITE,MAP_PRIVATE|MAP_ANONYMOUS|MAP_FIXED_NOREPLACE,-1,0);
    assert(start==(void*)(UINTPTR)FIRST_POOL);
    GREG(GEN_VERSION)=ARAGATZ_IP_VERSION;
    for (unsigned i=0; i<channel_count; i++) registers[i][CAP_VERSION/4]=ARAGATZ_IP_VERSION;
    if (!strcmp(scenario(),"layout")) GREG(GEN_VERSION)=0;
#if AR_HAVE_HVPS
    before_boot();
#endif
    assert(!start_application());
#if AR_HAVE_HVPS
    if (check_init()) return 0;
#else
    char info[]="info", cached[RESPONSE_SIZE];
    command(info,cached);
    assert(strstr(cached," hvps_init=unavailable"));
#endif
#if AR_HAVE_HVPS && !ARAGATZ_HVPS_LAB
    if (control_ready()) {
        assert(!hvps_ec_mask());
        if (!strcmp(scenario(),"power_wiring")) { check_wiring(); return 0; }
        if (getenv("AR_MODEL_ECS") && !strcmp(getenv("AR_MODEL_ECS"),"all"))
            cmd("hvps all init","OK hvps_ec_mask=0x1ff");
        else cmd("hvps 7,8,9 init","OK hvps_ec_mask=0x1c0");
        assert(!started && !hv_writes);
        hv_reads=0; /* init checked SPI idle, start per-command accounting. */
    }
#endif
    check_identity();
#if ARAGATZ_BOOT_WDT
    if (!strncmp(scenario(),"wdt_",4)) { check_watchdog(); return 0; }
#endif
    if (!strncmp(scenario(),"net",3)) return 0;
    if (!strcmp(scenario(),"reboot")) { assert(control_ready()); check_reboot(); return 0; }
    if (!control_ready()) { check_diagnostic_mode(); return 0; }
#if AR_HAVE_HVPS
#if !ARAGATZ_HVPS_LAB
    if (!strncmp(scenario(),"power_",6)) { check_power(); return 0; }
    if (!strcmp(scenario(),"cathode")) { check_cathode_start(); return 0; }
    if (!strcmp(scenario(),"manual")) { check_manual_job(); return 0; }
    if (!strncmp(scenario(),"dac_",4)) { check_dac_job(); return 0; }
    if (!strcmp(scenario(),"ec_status")) { check_ec_status(); return 0; }
#endif
    if (!strcmp(scenario(),"gpio")) { check_gpio(); return 0; }
    if (!strcmp(scenario(),"gpio_timeout") || !strcmp(scenario(),"gpio_restore")) {
        gpio_fixture();
        bad_restore=!strcmp(scenario(),"gpio_restore");
        stuck_frame=bad_restore ? 0 : 17;
        cmd("diag hvps gpio",bad_restore ? "ERR HVPS_SPI_RESTORE" : "ERR HVPS_EXP_TIMEOUT");
        assert(started==(bad_restore ? 18U : 17U));
#if !ARAGATZ_HVPS_LAB
        char out[RESPONSE_SIZE];
        cached_status("hvps all status",out);
        assert(strstr(out," valid=0 ") && strstr(out," ec9=unknown") && !strstr(out,"_code="));
        assert(strstr(out,bad_restore ? "error=HVPS_SPI_RESTORE " : "error=HVPS_EXP_TIMEOUT "));
#endif
        unsigned writes=hv_writes;
        cmd("diag hvps gpio","ERR HVPS_SPI_LOCKED");
        cmd("diag hvps snapshot","ERR HVPS_SPI_LOCKED");
        assert(hv_writes==writes);
        return 0;
    }
    if (!strcmp(scenario(),"snapshot_timeout") || !strcmp(scenario(),"snapshot_restore")) {
        bad_restore=!strcmp(scenario(),"snapshot_restore");
        stuck_frame=bad_restore ? 0 : 26;
        cmd("diag hvps snapshot",bad_restore ? "ERR HVPS_SPI_RESTORE" : "ERR HVPS_EXP_TIMEOUT");
        assert(started==(bad_restore ? 27U : 26U));
        unsigned writes=hv_writes;
        cmd("diag hvps snapshot","ERR HVPS_SPI_LOCKED");
        cmd("diag hvps gpio","ERR HVPS_SPI_LOCKED");
        cmd("diag hvps expanders","ERR HVPS_SPI_LOCKED");
        assert(hv_writes==writes);
        return 0;
    }
#endif
    assert(!strcmp(scenario(),"normal") || !strcmp(scenario(),"exp") ||
           !strcmp(scenario(),"dac") || !strcmp(scenario(),"restore") || !strcmp(scenario(),"cathode"));
    assert(afi_reads==channel_count*2 && ports[1].accept);
    cmd("diag ps","OK ps=ok pl=ready reason=none stage=pre_main ps_writes=0 fclk0_hz=200000000"
        " fpga0_clk=0x00100500 throttle=0 fpga_rst=0x00000000 lvl_shftr=0xf");
    check_hvps();
#if ARAGATZ_HVPS_LAB
    cmd("info","OK board=1 protocol=2 firmware=control-3.16-lab channels=1");
    if (!strcmp(scenario(),"cathode")) check_cathode_start();
    else check_spi(scenario());
    return 0;
#elif AR_HAVE_HVPS
    check_expanders();
    check_snapshot();
    if (!strcmp(scenario(),"exp") || !strcmp(scenario(),"restore")) {
        bad_restore=!strcmp(scenario(),"restore");
        stuck_frame=bad_restore ? 0 : 3;
        cmd("diag hvps expanders",bad_restore ? "ERR HVPS_SPI_RESTORE" : "ERR HVPS_EXP_TIMEOUT");
        assert(started==(bad_restore ? 6U : 3U));
        unsigned writes=hv_writes;
        cmd("diag hvps expanders","ERR HVPS_SPI_LOCKED");
        cmd("diag hvps snapshot","ERR HVPS_SPI_LOCKED");
        cmd("diag hvps gpio","ERR HVPS_SPI_LOCKED");
        assert(hv_writes==writes);
        return 0;
    }
#endif
    if (channel_count==3) {
        check_three_channels();
        return 0;
    }
    check_udp();
    cmd("info","OK board=1 protocol=2 firmware=control-" CONTROL_VERSION " channels=1");
    cmd("capture 2 start x","ERR NO_DEVICE");
    cmd("diag hp0 1","OK");cmd("gen start","ERR BUSY");
    assert(!strcmp(reboot_check(),"BUSY"));
    cmd("diag hvps axi","ERR BUSY");
    cmd("diag hvps expanders","ERR BUSY");
    cmd("diag hvps snapshot","ERR BUSY");
    cmd("diag hvps gpio","ERR BUSY");
    for(int i=0;i<200;i++)transfer_data();
    cmd("diag status","OK state=pass");
    alias=1;cmd("diag hp0 1","OK");for(int i=0;i<200;i++) transfer_data();cmd("diag status","OK state=failed");
    assert(channels[0].fault); alias=0;cmd("capture 1 clear-errors","OK");
    cmd("capture 1 configure N_FRAGMENTS 2 N_FRAMES 1","ERR RANGE");
    assert(channels[0].cfg.events==100);
    check_event_size_limits();
    cmd("reg write d1 MEM_ADDR 128","ERR FIELD");
    cmd("capture 1 configure N_FRAGMENTS 2 N_FRAMES 4","OK");
    cmd("capture 1 start 012345678901234567890123456789ab","OK");wait_write();
    cmd("diag hvps expanders","ERR BUSY");
    cmd("diag hvps snapshot","ERR BUSY");
    cmd("diag hvps gpio","ERR BUSY");
    assert(!strcmp(reboot_check(),"BUSY"));
    cmd("capture 1 configure N_FRAGMENTS 3","ERR BUSY");event(0);event(1);transfer_data();
    wait_write();assert(channels[0].banks[0].state==READY);
    event(0);cmd("capture 1 stop","OK");transfer_data(); transfer_data();transfer_data();
    assert(channels[0].banks[1].state==READY && channels[0].banks[1].events==1);
    struct tcp_pcb p;
    open_data(&p);feed(&p,"NE");feed(&p,"XT 1\n");throttle=1;transfer_data();assert(!queued);transfer_data();assert(queued>6400);
    assert(p.recv(p.arg,&p,NULL,0)==ERR_ABRT);
    assert(channels[0].banks[0].state==READY);
    open_data(&p);feed(&p,"NEXT 1\n");transfer_data();
    int total=queued;char ack[90];
    snprintf(ack,sizeof ack,"ACK %s %llu %u\n",channels[0].banks[0].run,channels[0].banks[0].seq,channels[0].banks[0].crc);
    feed(&p,ack);transfer_data();assert(channels[0].banks[0].state==SENDING);
    p.sent(p.arg,&p,total);transfer_data();assert(channels[0].banks[0].state==FREE && closed);
    assert(queued==total+3 && !memcmp(tx+total,"OK\n",3));assert(invalidates && flushes);
    check_ring();
    check_prepared_wrap();
    puts("PASS: HP0 model 19 probes; bit-27 alias rejected; STOP, independent banks, replay, TCP and durable reader ACK");
}
