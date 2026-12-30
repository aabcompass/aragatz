#include "hvps_power.h"
#include "platform_config.h"
#include "xil_printf.h"
#include "lwip/tcp.h"
#include <stdio.h>
#include <string.h>

#if !defined(PLATFORM_EMAC_BASEADDR) || !defined(XPAR_XEMACPS_0_BASEADDR) || PLATFORM_EMAC_BASEADDR != XPAR_XEMACPS_0_BASEADDR
#error "Use the Aragatz echo BSP for GEM0"
#endif
enum phase { REQUEST, LINE, BODY, VERDICT, CHALLENGE, CONFIRM, REBOOT_ACK };
struct session {
    struct tcp_pcb *pcb;
    struct channel *source;
    struct bank *bank;
    enum phase phase;
    char input[512], header[RESPONSE_SIZE+2];
    unsigned used, header_size;
    uint32_t queued, acked;
    int verified;
    XTime touched;
};
static struct session ctl,data;
static unsigned turn;
static int online, ready;
/* One outstanding challenge, bound to the single TCP control connection. */
static char ticket[25];
static XTime reboot_since;

static int reboot_pending(void)
{
    return ctl.pcb && (ctl.phase==CHALLENGE || ctl.phase==CONFIRM || ctl.phase==REBOOT_ACK);
}

static int reboot_expired(void)
{
    return now_ticks()-reboot_since >= 5ULL*COUNTS_PER_SECOND;
}

int control_ready(void) { return ready; }

static void lost(void *arg,err_t e)
{
    (void)e;
    struct session *s=arg;
    if(s->bank) {
        s->bank->state=READY;
        s->bank=NULL;
        s->source=NULL;
    }
    s->pcb=NULL;
}
static err_t drop(struct session *s)
{
    tcp_abort(s->pcb);
    if(s->pcb) lost(s,ERR_ABRT);
    return ERR_ABRT;
}
static void reply(struct session *s,const char *msg,enum phase phase)
{
    if(msg) snprintf(s->header,sizeof s->header,"%s",msg);
#if ARAGATZ_BOOT_WDT
    /* Includes accepted reboot handshakes and diagnostic-only mode.
     * command() tokenizes the request in place, leaving its first token. */
    if (s==&ctl && !strncmp(s->header,"OK",2) &&
        (!s->header[2] || s->header[2]==' ')) {
        boot_wdt_confirm();
        if (!strcmp(s->input+strspn(s->input," "),"info"))
            boot_wdt_info(s->header);
    }
#endif
    s->header_size=strlen(s->header);
    s->header[s->header_size++]='\n';
    s->queued=0; s->acked=0; s->phase=phase;
}
static void next(struct session *s,uint32_t mask)
{
    for(unsigned i=0;i<channel_count;i++) {
        unsigned k=(turn+i)%channel_count;
        if(!(mask&(1U<<k))) continue;
        struct channel *c = &channels[k];
        if (!c->checked) continue;
        struct bank *b = &c->banks[c->head];
        if (b->state != READY) continue;
        turn = (k + 1) % channel_count;
        s->source = c;
        s->bank = b;
        b->state = SENDING;
        snprintf(s->header,sizeof s->header,
                 "BANK v=2 board=1 channel=%u run=%s seq=%llu bytes=%u events=%u frames=%u prev=%u triggers=%u crc=%u clock=%s gtu_ns=%u",
                 k+1,b->run,b->seq,b->bytes,b->events,b->cfg.frames,b->cfg.prev,b->cfg.triggers,b->crc,AR_CLOCK,AR_GTU_NS);
        reply(s,NULL,BODY); return;
    }
    reply(s,"EMPTY",LINE);
}
static int reboot_request(struct session *s)
{
    static const char prepare[] = "reboot prepare ";
    static const char confirm[] = "reboot confirm ";
    ip_addr_t allowed;
    IP4_ADDR(&allowed,192,168,7,2);
    const char *error = NULL;
    if (!ip_addr_cmp(&s->pcb->remote_ip,&allowed)) error="REBOOT_PEER";
    else if (data.pcb) error="BUSY";
    else if (s->phase==CONFIRM) {
        if (reboot_expired() || s->acked!=s->header_size ||
            strncmp(s->input,confirm,sizeof confirm-1) ||
            strcmp(s->input+sizeof confirm-1,ticket)) error="REBOOT_CONFIRM";
    } else if (strncmp(s->input,prepare,sizeof prepare-1) ||
               strlen(s->input+sizeof prepare-1)!=16 ||
               strspn(s->input+sizeof prepare-1,"0123456789abcdef")!=16) error="REBOOT_CONFIRM";
    if (!error) error=reboot_check();
    if (error) {
        snprintf(s->header,sizeof s->header,"ERR %s",error);
        reply(s,NULL,LINE);
        return 1;
    }
    if (s->phase==CONFIRM) {
        snprintf(s->header,sizeof s->header,"OK accepted=1 reboot=1 ticket=%s",ticket);
        reply(s,NULL,REBOOT_ACK);
    } else {
        reboot_since=now_ticks();
        snprintf(ticket,sizeof ticket,"%.16s%08x",s->input+sizeof prepare-1,(unsigned)reboot_since);
        snprintf(s->header,sizeof s->header,"OK challenge=%s",ticket);
        reply(s,NULL,CHALLENGE);
    }
    return 1;
}

static int process(struct session *s)
{
    if (s==&ctl && (s->phase==CONFIRM ||
        (s->phase==REQUEST && (!strcmp(s->input,"reboot") || !strncmp(s->input,"reboot ",7)))))
        return reboot_request(s);
    if(s->phase==REQUEST && s==&ctl) { command(s->input,s->header); reply(s,NULL,LINE); return 1; }
    if(s->phase==REQUEST) {
        uint32_t mask;
        unsigned installed=(1U<<channel_count)-1;
        if(!strcmp(s->input,"NEXT ALL")) next(s,installed);
        else if(!strncmp(s->input,"NEXT ",5) && parse_u32(s->input+5,&mask) && mask && mask<=7) {
            if(mask&~installed) reply(s,"ERR NO_DEVICE",LINE);
            else next(s,mask);
        }
        else reply(s,"ERR REQUEST",LINE);
        return 1;
    }
    if(s->phase!=VERDICT || s->verified) return 0;
    char expect[80];
    snprintf(expect,sizeof expect,"ACK %s %llu %u",s->bank->run,s->bank->seq,s->bank->crc);
    if(strcmp(expect,s->input)) return 0;
    s->verified=1;
    return 1;
}
static err_t receive(void *arg,struct tcp_pcb *pcb,struct pbuf *p,err_t e)
{
    struct session *s=arg;
    if(!p) return s->phase==LINE || s->verified ||
        (s->phase==REBOOT_ACK && s->acked==s->header_size) ? ERR_OK : drop(s);
    if (s->phase==CHALLENGE || s->phase==REBOOT_ACK) { pbuf_free(p); return drop(s); }
    unsigned n=p->tot_len;
    int ok=e==ERR_OK && n<sizeof s->input-s->used &&
        pbuf_copy_partial(p,s->input+s->used,n,0)==n;
    if(ok) tcp_recved(pcb,n);
    pbuf_free(p);
    if(!ok) return drop(s);
    unsigned end=s->used+n;
    for(unsigned i=s->used;i<end;i++) {
        unsigned char c=s->input[i];
        if(c=='\n' && i==end-1) {
            s->input[i]=0; s->used=0;
            s->touched=now_ticks();
            return process(s) ? ERR_OK : drop(s);
        }
        if(c<32 || c>126) return drop(s);
    }
    s->used=end; s->touched=now_ticks(); return ERR_OK;
}
static err_t sent(void *arg,struct tcp_pcb *pcb,u16_t len)
{
    (void)pcb;
    struct session *s=arg;
    s->acked+=len; s->touched=now_ticks(); return ERR_OK;
}
static err_t accept_peer(void *arg,struct tcp_pcb *pcb,err_t e)
{
    struct session *s=arg;
    if(!pcb) return e;
    if(e!=ERR_OK || s->pcb || (s==&data && reboot_pending())) { tcp_abort(pcb); return ERR_ABRT; }
    memset(s,0,sizeof *s); s->pcb=pcb; s->touched=now_ticks();
    tcp_arg(pcb,s); tcp_recv(pcb,receive); tcp_sent(pcb,sent); tcp_err(pcb,lost);
    return ERR_OK;
}
static struct tcp_pcb *listen_on(unsigned port,struct session *s)
{
    struct tcp_pcb *p=tcp_new(),*listener=NULL;
    if(p && tcp_bind(p,IP_ADDR_ANY,port)==ERR_OK) listener=tcp_listen(p);
    if(!listener) { if(p) tcp_close(p); return NULL; }
    tcp_arg(listener,s); tcp_accept(listener,accept_peer);
    return listener;
}
static void pump(struct session *s)
{
    struct tcp_pcb *pcb=s->pcb;
    if(!pcb) return;
    if (s==&ctl && reboot_pending() && reboot_expired()) { drop(s); return; }
    if(now_ticks()-s->touched>=120ULL*COUNTS_PER_SECOND) { drop(s); return; }
    if(s->phase==REQUEST || s->phase==CONFIRM) return;
    if(s->phase==VERDICT && s->verified && s->acked==s->queued) {
        log_printf("run %s bank_lo=%u bytes=%u verified\r\n",s->bank->run,(unsigned)s->bank->seq,(unsigned)s->bank->bytes);
        acknowledge_bank(s->source);
        s->source=NULL;
        s->bank=NULL;
        reply(s,"OK",LINE);
    }
    uint32_t total=s->header_size+(s->bank?s->bank->bytes:0);
    for(unsigned i=0;i<8 && s->queued<total;i++) {
        const void *ptr;
        uint32_t n=total-s->queued;
        if(s->queued<s->header_size) { ptr=s->header+s->queued; n=s->header_size-s->queued; }
        else ptr=(void *)(UINTPTR)(s->bank->base+(s->queued-s->header_size));
        if(n>tcp_mss(pcb)) n=tcp_mss(pcb);
        if(n>tcp_sndbuf(pcb)) n=tcp_sndbuf(pcb);
        if(!n) break;
        err_t e=tcp_write(pcb,ptr,(u16_t)n,TCP_WRITE_FLAG_COPY);
        if(e==ERR_MEM || e==ERR_BUF) break;
        if(e!=ERR_OK) { drop(s); return; }
        s->queued+=n;
    }
    if(s->phase==BODY && s->queued==total) s->phase=VERDICT;
    if(s->queued>s->acked) {
        err_t e=tcp_output(pcb);
        if(e!=ERR_OK && e!=ERR_MEM && e!=ERR_BUF) { drop(s); return; }
        if(e!=ERR_OK) return;
    }
    if (s->phase==CHALLENGE && s->queued==total) s->phase=CONFIRM;
    /* tcp_write only queues bytes. Keep tcp_sent attached through the
     * final ACK and perform the reset here, outside the lwIP callback. */
    int reboot = s->phase==REBOOT_ACK && s->acked==total;
    if((s->phase==LINE || reboot) && s->queued==total) {
        tcp_arg(pcb,NULL); tcp_recv(pcb,NULL); tcp_sent(pcb,NULL); tcp_err(pcb,NULL);
        err_t result=tcp_close(pcb);
        if(result!=ERR_OK) {
            tcp_arg(pcb,s); tcp_recv(pcb,receive); tcp_sent(pcb,sent); tcp_err(pcb,lost);
            if(result!=ERR_MEM) drop(s);
            return;
        }
        s->pcb=NULL;
        if (reboot) {
            reboot_system();
            xil_printf("System reset did not complete\r\n");
        }
    }
}
void print_app_header(void) { xil_printf("Aragatz control v" CONTROL_VERSION ", science data v2\r\n"); }
int start_application(void)
{
    /* No PL access when the PS handoff is incompatible. Retain the
     * control socket for info and the cached PS snapshot in either case. */
    ready = !ps_startup_error() && layout_init();
#if AR_HAVE_HVPS
    /* Match hv_cath's startup path after GEM setup. A missing HV board must
     * leave Control reachable, including info, WDT confirmation and reboot. */
    if (ready) {
        hvps_boot_init();
#if !ARAGATZ_HVPS_LAB
        hvps_irq_init();
#endif
    }
#endif
    struct tcp_pcb *listener=listen_on(5002,&ctl);
    if(!listener) return -1;
    if (!ready) {
        online=1;
        xil_printf("Diagnostics only on TCP 5002. Run aragatz diag ps\r\n");
        return 0;
    }
    if(!listen_on(5003,&data)) { tcp_close(listener); return -1; }
    online=1;
    xil_printf("Control TCP 5002, data TCP 5003\r\n");
    return 0;
}
int transfer_data(void)
{
    if (online) {
        if (!ready) { pump(&ctl); return 0; }
        service_channels();
#if AR_HAVE_HVPS
        hvps_service();
#endif
        pump(&ctl); pump(&data); log_service();
    }
    return 0;
}
