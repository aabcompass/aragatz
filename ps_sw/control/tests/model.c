/* Linux model of one Capture for the HP0/address and bank ownership regressions. */
#include <assert.h>
#include <sys/mman.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "control.h"
#include "lwip/tcp.h"

extern int start_application(void);
extern int transfer_data(void);

static uint32_t capr[64],genr[64];
static int alias, queued, closed, throttle, flushes, invalidates;
static unsigned char tx[40000];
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
void XTime_GetTime(XTime *t){static XTime time;*t=++time;}
void Xil_DCacheFlushRange(INTPTR addr,uint32_t n){assert(addr>=FIRST_POOL&&n%128==0);flushes++;}
void Xil_DCacheInvalidateRange(INTPTR addr,uint32_t n){assert(addr>=FIRST_POOL&&n%128==0);invalidates++;}
uint32_t Xil_In32(UINTPTR a) {
    if(a>=CAP_BASE && a<CAP_BASE+256) return capr[(a-CAP_BASE)/4];
    if(a>=GEN_BASE && a<GEN_BASE+256) return genr[(a-GEN_BASE)/4];
    assert(a>=FIRST_POOL && a<FIRST_POOL+POOL_SIZE);
    return *(uint32_t*)a;
}
#define CREG(x) capr[(x)/4]
#define GREG(x) genr[(x)/4]
static void event(unsigned index) {
    unsigned size=128+768*CREG(CAP_N_FRAMES),addr=CREG(CAP_MEM_ADDR)+index*size;
    uint64_t *p=(uint64_t*)(UINTPTR)(alias ? addr&~BANK_SIZE : addr);
    p[0]=((uint64_t)index<<32)|CREG(CAP_HEADER_ID);
    p[1]=++CREG(CAP_LAST_TIMESTAMP_LO);
    p[2]=(uint64_t)ARAGATZ_TRIGGER_MAGIC<<32 | GREG(GEN_TRIG_FIRST);
    for(unsigned i=0;i<4;i++) p[i+3]=(uint64_t)CREG(CAP_AUX0+8*i+4)<<32|CREG(CAP_AUX0+8*i);
    for(unsigned i=7;i<16;i++) p[i]=0x1234567812345678ULL;
    for(unsigned i=16;i<size/8;i++) p[i]=(uint64_t)GREG(GEN_CONSTANT_HI)<<32|GREG(GEN_CONSTANT_LO);
    CREG(CAP_LAST_STATUS)=1; CREG(CAP_LAST_ADDR)=addr; CREG(CAP_LAST_FRAMES)=CREG(CAP_N_FRAMES);
    CREG(CAP_LAST_BYTES)=size; CREG(CAP_RUN_FRAGMENTS)=index+1; CREG(CAP_TRIG_ACCEPTED)++;
    if(CREG(CAP_RUN_FRAGMENTS)==CREG(CAP_N_FRAGMENTS)) CREG(CAP_STATUS)=CAP_STATE_END;
}
void Xil_Out32(UINTPTR a,uint32_t value) {
    if (a>=GEN_BASE && a<GEN_BASE+256) {
        if(a!=GEN_BASE) genr[(a-GEN_BASE)/4]=value;
        else if(value==GEN_CMD_START) { GREG(GEN_STATUS)=1; if(diag_busy()) event(0); }
        else if(value==GEN_CMD_STOP) GREG(GEN_STATUS)=0;
    } else {
        assert(a>=CAP_BASE && a<CAP_BASE+256);
        if(a!=CAP_BASE) capr[(a-CAP_BASE)/4]=value;
        else if(value==CAP_CMD_START){ CREG(CAP_STATUS)=CAP_STATE_FILL; CREG(CAP_RUN_FRAGMENTS)=0;}
        else if(value==CAP_CMD_STOP) CREG(CAP_STATUS)=CAP_STATE_IDLE;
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
static void wait_write(void){for(int i=0;i<32 && (channels[0].active<0 || channels[0].banks[channels[0].active].state!=WRITING);i++)transfer_data();assert(channels[0].active>=0 && channels[0].banks[channels[0].active].state==WRITING);}
static void check_event_size_limits(void)
{
    cmd("capture 1 configure N_FRAMES 5209 N_FRAGMENTS 1", "OK");
    /* Largest frame count for two events including both preambles. */
    cmd("capture 1 configure N_FRAMES 87381 N_FRAGMENTS 2", "OK");
    cmd("capture 1 configure N_FRAMES 87382", "ERR RANGE");
    cmd("capture 1 configure N_FRAGMENTS 1", "OK");
    cmd("reg write d1 N_FRAMES 131072", "OK");
    assert(CREG(CAP_N_FRAMES)==131072 && stride(channels[0].cfg)==100663424);
    cmd("capture 1 configure N_FRAMES 131073", "ERR RANGE");
    cmd("capture 1 configure N_FRAGMENTS 2", "ERR RANGE");
    /* With a 32-bit product this bank size would wrap to zero. */
    cmd("capture 1 configure N_FRAGMENTS 33554432", "ERR RANGE");
    cmd("capture 1 configure N_PREV 65", "ERR RANGE");
    assert(CREG(CAP_N_FRAMES)==131072 && CREG(CAP_N_FRAGMENTS)==1);
    assert(channels[0].cfg.frames==131072 && channels[0].cfg.events==1);
}
int main(void){
    void *start=mmap((void*)(UINTPTR)FIRST_POOL,POOL_SIZE,PROT_READ|PROT_WRITE,MAP_PRIVATE|MAP_ANONYMOUS|MAP_FIXED_NOREPLACE,-1,0);
    assert(start==(void*)(UINTPTR)FIRST_POOL); CREG(CAP_VERSION)=GREG(GEN_VERSION)=ARAGATZ_IP_VERSION;
    assert(!start_application());
    check_udp();
    cmd("info","OK board=1"); cmd("capture 2 start x","ERR NO_DEVICE");
    cmd("diag hp0 1","OK");cmd("gen start","ERR BUSY"); for(int i=0;i<200;i++)transfer_data(); cmd("diag status","OK state=pass");
    alias=1;cmd("diag hp0 1","OK");for(int i=0;i<200;i++) transfer_data();cmd("diag status","OK state=failed");
    assert(channels[0].fault); alias=0;cmd("capture 1 clear-errors","OK");
    cmd("capture 1 configure N_FRAGMENTS 2 N_FRAMES 1","ERR RANGE");
    assert(channels[0].cfg.events==100);
    check_event_size_limits();
    cmd("reg write d1 MEM_ADDR 128","ERR FIELD");
    cmd("capture 1 configure N_FRAGMENTS 2 N_FRAMES 4","OK");
    cmd("capture 1 start 012345678901234567890123456789ab","OK");wait_write();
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
    puts("PASS: HP0 model 19 probes; bit-27 alias rejected; STOP, independent banks, replay, TCP and durable reader ACK");
}
