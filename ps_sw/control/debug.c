#include "control.h"
#include "lwip/udp.h"
#include "lwip/pbuf.h"
#include <stdio.h>
#include <string.h>

enum { RING_SIZE=2048, DATAGRAM=240 };
static char ring[RING_SIZE];
static volatile unsigned head,tail,drops,enabled;
static struct udp_pcb *logger;
static ip_addr_t destination;
static unsigned port=5004;
static int configured;

/* Preserve the caller's IRQ mask, including when called from an ISR. */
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
const char *log_control(unsigned n,char **a,char *out)
{
    if(n==3 && !strcmp(a[0],"set")) {
        uint32_t value; ip_addr_t ip;
        if(!parse_u32(a[2],&value)||!value||value>65535||!ipaddr_aton(a[1],&ip)) return "ADDRESS";
        destination=ip; port=value; configured=1;
    } else if(n==1 && !strcmp(a[0],"on")) {
        if(!configured) return "NO_DESTINATION";
        if(!logger) logger=udp_new();
        if(!logger) return "MEMORY";
        enabled=1;
    } else if(n==1 && !strcmp(a[0],"off")) { enabled=0; tail=head; }
    else if(n!=1 || strcmp(a[0],"status")) return "SYNTAX";
    snprintf(out,RESPONSE_SIZE,"OK enabled=%u host=%s port=%u dropped_bytes=%u",
             enabled,configured?ipaddr_ntoa(&destination):"unset",port,drops);
    return NULL;
}
void log_service(void)
{
    if(!enabled || tail==head) return;
    char data[DATAGRAM];
    unsigned n=0;
    while(n<DATAGRAM && tail!=head) { data[n++]=ring[tail]; tail=(tail+1)%RING_SIZE; }
    struct pbuf *p=pbuf_alloc(PBUF_TRANSPORT,n,PBUF_RAM);
    if (!p || pbuf_take(p,data,n)!=ERR_OK || udp_sendto(logger,p,&destination,port)!=ERR_OK) {
        unsigned flags=lock_irq(); drops+=n; unlock_irq(flags);
    }
    if(p) pbuf_free(p);
}
