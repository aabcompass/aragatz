#ifndef ARAGATZ_TEST_MODEL_H
#define ARAGATZ_TEST_MODEL_H
#include <stdint.h>
typedef uint16_t u16_t;
typedef int err_t;
struct pbuf {u16_t tot_len; const unsigned char *data;};
struct tcp_pcb;
typedef err_t (*recvfn)(void*,struct tcp_pcb*,struct pbuf*,err_t);
typedef err_t (*sentfn)(void*,struct tcp_pcb*,u16_t);
typedef err_t (*acceptfn)(void*,struct tcp_pcb*,err_t);
typedef void (*errfn)(void*,err_t);
struct tcp_pcb {recvfn recv;sentfn sent;errfn err;acceptfn accept;void *arg;uint32_t remote_ip;};
enum {ERR_OK=0,ERR_MEM=-1,ERR_BUF=-2,ERR_ABRT=-13,TCP_WRITE_FLAG_COPY=1};
#define IP_ADDR_ANY 0
#define tcp_arg(p,v) ((p)->arg=(v))
#define tcp_recv(p,v) ((p)->recv=(v))
#define tcp_err(p,v) ((p)->err=(v))
#define tcp_sent(p,v) ((p)->sent=(v))
#define tcp_accept(p,v) ((p)->accept=(v))
#define tcp_mss(p) 1460
void tcp_abort(struct tcp_pcb*);
err_t tcp_close(struct tcp_pcb*);
struct tcp_pcb *tcp_new(void),*tcp_listen(struct tcp_pcb*);
err_t tcp_bind(struct tcp_pcb*,void*,u16_t);
void tcp_recved(struct tcp_pcb*,u16_t);
u16_t pbuf_copy_partial(struct pbuf*,void*,u16_t,u16_t);
void pbuf_free(struct pbuf*);
err_t tcp_write(struct tcp_pcb*,const void*,u16_t,int);
err_t tcp_output(struct tcp_pcb*);
u16_t tcp_sndbuf(struct tcp_pcb*);
typedef uint32_t ip_addr_t;
struct udp_pcb { unsigned port; };
enum { PBUF_TRANSPORT, PBUF_RAM };
int ipaddr_aton(const char *,ip_addr_t *);
const char *ipaddr_ntoa(const ip_addr_t *);
#define ip_addr_cmp(a,b) (*(a)==*(b))
struct udp_pcb *udp_new(void);
struct pbuf *pbuf_alloc(int,u16_t,int);
err_t pbuf_take(struct pbuf *,const void *,u16_t);
err_t udp_sendto(struct udp_pcb *,struct pbuf *,const ip_addr_t *,u16_t);

#ifdef ARAGATZ_TEST_THREE
#define AR_HAVE_HVPS 0
#define AR_CAPTURE_BASES XPAR_CAMERA_CAPTURE_BD_0_BASEADDR, 0x40020000U, 0x40030000U
#define AR_CAPTURE_HP_LOW 0U, 0U, 0U
#define AR_CAPTURE_HP_HIGH 0x1fffffffU, 0x3fffffffU, 0x3fffffffU
#define AR_CAPTURE_HP_PORT 0, 1, 2
#else
#define AR_HAVE_HVPS 1
#define XPAR_AXI_CATHODE_CTRL_BD_0_BASEADDR 0x43c00000U
#define XPAR_HV_HK_BD_0_BASEADDR 0x43c20000U
#define XPAR_FABRIC_HV_HK_BD_0_INTR_OUT_INTR 61U
#define XPAR_SCUGIC_0_CPU_BASEADDR 0xf8f00100U
#define XPAR_SCUGIC_0_DIST_BASEADDR 0xf8f01000U
#define XSCUGIC_PENDING_SET_OFFSET 0x200U
void XScuGic_RegisterHandler(uint32_t,int,void(*)(void *),void *);
void XScuGic_SetPriTrigTypeByDistAddr(uint32_t,uint32_t,uint8_t,uint8_t);
void XScuGic_EnableIntr(uint32_t,uint32_t);
void XScuGic_DisableIntr(uint32_t,uint32_t);
void XScuGic_WriteReg(uint32_t,uint32_t,uint32_t);
#define AR_CAPTURE_BASES XPAR_CAMERA_CAPTURE_BD_0_BASEADDR
#define AR_CAPTURE_HP_LOW 0U
#define AR_CAPTURE_HP_HIGH 0x1fffffffU
#define AR_CAPTURE_HP_PORT 0
#endif
#define AR_CLOCK "ticks"
#define AR_GTU_NS 0U
#define XPAR_CAMERA_CAPTURE_BD_0_BASEADDR 0x40000000
#define XPAR_CAMERA_CAPTURE_BD_0_HIGHADDR 0x4000ffff
#define XPAR_CAMERA_TEST_GEN_BD_0_BASEADDR 0x40010000
#define XPAR_CAMERA_TEST_GEN_BD_0_HIGHADDR 0x4001ffff
#define XPAR_PS7_DDR_0_S_AXI_BASEADDR 0x00100000
#define XPAR_PS7_DDR_0_S_AXI_HIGHADDR 0x3fffffff
#define XPAR_PS7_UART_0_BASEADDR 0xe0000000
#define STDIN_BASEADDRESS XPAR_PS7_UART_0_BASEADDR
#define XPAR_XEMACPS_0_BASEADDR 0xe000b000
#include <stdint.h>
typedef uintptr_t UINTPTR;
typedef intptr_t INTPTR;
#define LWIP_IPV4 1
#define LWIP_IPV6 0
#ifndef LWIP_DHCP
#define LWIP_DHCP 0
#endif
#define IP4_ADDR(p,a,b,c,d) (*(p)=((uint32_t)(a)<<24)|((uint32_t)(b)<<16)|((uint32_t)(c)<<8)|(uint32_t)(d))
struct netif { ip_addr_t ip_addr; };
#if LWIP_DHCP
err_t dhcp_start(struct netif *);
#endif
struct netif *xemac_add(struct netif *,ip_addr_t *,ip_addr_t *,ip_addr_t *,unsigned char *,UINTPTR);
uint8_t Xil_In8(UINTPTR);
uint16_t Xil_In16(UINTPTR);
void Xil_Out8(UINTPTR,uint8_t);
void Xil_Out16(UINTPTR,uint16_t);
uint32_t sd_read32(UINTPTR);
void sd_write32(UINTPTR, uint32_t);
void check_identity(void);
uint32_t Xil_In32(UINTPTR);
void Xil_Out32(UINTPTR, uint32_t);
#include <stdint.h>
typedef uint64_t XTime;
void XTime_GetTime(XTime *);
#define XPAR_CPU_CORTEXA9_CORE_CLOCK_FREQ_HZ 800000000U
#define COUNTS_PER_SECOND 1000000
#define PLATFORM_EMAC_BASEADDR XPAR_XEMACPS_0_BASEADDR
void Xil_DCacheFlushRange(INTPTR, uint32_t);
void Xil_DCacheInvalidateRange(INTPTR, uint32_t);
#include <stdio.h>
#define xil_printf printf
#endif
