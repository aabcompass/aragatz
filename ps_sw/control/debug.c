#include "control.h"
#include "lwip/udp.h"
#include "lwip/pbuf.h"
#include <stdarg.h>
#include <stdio.h>
#include <string.h>

enum { RING_SIZE=2048, DATAGRAM=240 };
static char ring[RING_SIZE];
static volatile unsigned head,tail,drops,enabled;
static struct udp_pcb *logger;
static ip_addr_t destination;
static unsigned port=5004;
static int configured;
static unsigned tx_packets, tx_bytes, send_errors;
static err_t last_err;

/* Preserve the caller's IRQ mask, including when called from an ISR. */
#ifdef ARAGATZ_HOST_TEST
static inline unsigned lock_irq(void) { return 0; }
static inline void unlock_irq(unsigned flags) { (void)flags; }
#else
static inline unsigned lock_irq(void)
{
    unsigned flags;
    __asm__ volatile ("mrs %0, cpsr\n\tcpsid i" : "=r"(flags) :: "memory");
    return flags;
}
static inline void unlock_irq(unsigned flags)
{
    if (!(flags & 0x80)) __asm__ volatile ("cpsie i" ::: "memory");
}
#endif
extern void __real_outbyte(char);
void __wrap_outbyte(char c)
{
    __real_outbyte(c);
    unsigned flags=lock_irq();
    if(enabled) {
        unsigned next=(head+1)%RING_SIZE;
        if(next==tail) ++drops;
        else { ring[head]=c; head=next; }
    }
    unlock_irq(flags);
}

/* Use the same UART/queue path even if a BSP prints directly to the UART
   internally and its xil_printf() never calls the linked outbyte symbol. */
void log_printf(const char *format, ...)
{
    char line[160];
    va_list args;
    va_start(args,format);
    int n=vsnprintf(line,sizeof line,format,args);
    va_end(args);
    if(n<0) return;
    for(unsigned i=0;i<sizeof line-1 && i<(unsigned)n;i++) __wrap_outbyte(line[i]);
}

static void discard_queue(void)
{
    unsigned flags=lock_irq();
    drops+=(head+RING_SIZE-tail)%RING_SIZE;
    tail=head;
    unlock_irq(flags);
}

const char *log_control(unsigned n,char **a,char *out)
{
    if(n==3 && !strcmp(a[0],"set")) {
        uint32_t value; ip_addr_t ip;
        if(!parse_u32(a[2],&value)||!value||value>65535||!ipaddr_aton(a[1],&ip)) return "ADDRESS";
        if(configured && (value!=port || !ip_addr_cmp(&destination,&ip))) discard_queue();
        destination=ip; port=value; configured=1;
    } else if(n==1 && !strcmp(a[0],"on")) {
        if(!configured) return "NO_DESTINATION";
        if(!logger) logger=udp_new();
        if(!logger) return "MEMORY";
        enabled=1;
        log_printf("Aragatz UDP on\r\n");
    } else if(n==1 && !strcmp(a[0],"test")) {
        if(!enabled) return "UDP_DISABLED";
        log_printf("Aragatz UDP test\r\n");
    } else if(n==1 && !strcmp(a[0],"off")) {
        enabled=0;
        discard_queue();
    }
    else if(n!=1 || strcmp(a[0],"status")) return "SYNTAX";
    snprintf(out,RESPONSE_SIZE,"OK enabled=%u host=%s port=%u dropped_bytes=%u"
             " queued_bytes=%u tx_packets=%u tx_bytes=%u send_errors=%u last_err=%d",
             enabled,configured?ipaddr_ntoa(&destination):"unset",port,drops,
             (head+RING_SIZE-tail)%RING_SIZE,tx_packets,tx_bytes,send_errors,(int)last_err);
    return NULL;
}
void log_service(void)
{
    if(!enabled || tail==head) return;
    char data[DATAGRAM];
    unsigned n=0;
    while(n<DATAGRAM && tail!=head) { data[n++]=ring[tail]; tail=(tail+1)%RING_SIZE; }
    struct pbuf *p=pbuf_alloc(PBUF_TRANSPORT,n,PBUF_RAM);
    last_err=p ? pbuf_take(p,data,n) : ERR_MEM;
    if(last_err==ERR_OK) last_err=udp_sendto(logger,p,&destination,port);
    if(last_err!=ERR_OK) {
        ++send_errors;
        unsigned flags=lock_irq(); drops+=n; unlock_irq(flags);
    } else {
        ++tx_packets;
        tx_bytes+=n;
    }
    if(p) pbuf_free(p);
}
