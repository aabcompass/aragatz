/* SDHC register model with a sparse MBR + FAT16/32 card. Exercise the
 * production CMD17 reader, linker wrapper and the public info response. */
#include "control.h"
#include <assert.h>
#include <stdlib.h>
#include <string.h>

#define SD 0xe0100000U
static unsigned cmd, arg, pos, status, adapter_calls;
static uint8_t block[512];

static int is(const char *s) { return !strcmp(getenv("AR_MODEL_CASE"),s); }
static void le32(unsigned off, uint32_t v)
{
    for (unsigned i=0; i<4; i++) block[off+i]=v>>(8*i);
}
static void load_block(void)
{
    int fat16=is("net103");
    const char *text=fat16 ? "ipaddr=192.168.7.103\r\n" :
                     is("net2") ? "ipaddr=192.168.7.2" :
                     is("net_bad") ? "ipaddr=192.168.7.12oops" :
                     "ethaddr=aa:bb:cc:dd:ee:ff\n ipaddr=192.168.7.42";
    memset(block,0,sizeof block);
    pos=0;
    switch (arg) {
    case 0:
        block[450]=fat16 ? 6 : 12;
        block[454]=1;
        break;
    case 1:
        block[12]=2; block[13]=block[14]=block[16]=1;
        if (fat16) block[17]=16;
        le32(32,fat16 ? 50000 : 70000);
        le32(fat16 ? 22 : 36,600);
        if (!fat16) block[44]=2;
        break;
    case 602:
        if (is("net_no_file")) return;
        memcpy(block,"UENV    TXT",11);
        block[26]=fat16 ? 2 : 3;
        le32(28,is("net_size") ? 4097 : (fat16 ? 0 : 512)+strlen(text));
        return;
    case 603:
        if (!fat16) { memset(block,'\n',512); return; }
        memcpy(block,text,strlen(text));
        return;
    case 2:
        assert(!fat16);
        le32(12,is("net_chain") ? 0 : 5);
        return;
    case 605:
        memcpy(block,text,strlen(text));
        return;
    default: abort();
    }
    block[510]=0x55; block[511]=0xaa;
}

uint8_t Xil_In8(UINTPTR a)
{
    if (a==SD+0x29) return !is("net_power");
    assert(a==SD+0x2f || a==SD+0x28);
    return 0;
}
uint16_t Xil_In16(UINTPTR a) { assert(a==SD+0x2c); return 2; }
void Xil_Out8(UINTPTR a,uint8_t v)
{
    assert((a==SD+0x2f && v==6) || (a==SD+0x28 && !v) || (a==SD+0x2e && v==14));
}
void Xil_Out16(UINTPTR a,uint16_t v)
{
    if (a!=SD+14) {
        assert(a==SD+0x2c || a==SD+4 || a==SD+6 || a==SD+12);
        return;
    }
    cmd=v>>8;
    status=1;
    switch (cmd) {
    case 0: case 2: case 3: case 8: case 41: case 55: return;
    case 7: status|=2; return;
    case 17:
        if (is("net_io")) { status=0x18000; return; }
        load_block();
        status|=0x22;
        return;
    default: abort(); /* no writes or other data commands */
    }
}
void sd_write32(UINTPTR a,uint32_t v)
{
    if (a==SD+8) arg=v;
    else if (a==SD+0x30) status&=~v;
    else assert(a==SD+0x34 || a==SD+0x38);
}
uint32_t sd_read32(UINTPTR a)
{
    switch (a) {
    case 0xf800012c: return !strncmp(getenv("AR_MODEL_CASE"),"net",3) ? 1<<10 : 0;
    case 0xf8000150: return 1;
    case 0xf8000218: case SD+0x24: return 0;
    case SD+0x30: return status;
    case SD+0x10: return cmd==8 ? 0x1aa : cmd==41 ? 0xc0ff8000 : cmd==3 ? 0x10000 : 0;
    case SD+0x20:
        assert(cmd==17 && pos<512);
        pos+=4;
        return block[pos-4] | block[pos-3]<<8 | block[pos-2]<<16 | (uint32_t)block[pos-1]<<24;
    default: abort();
    }
}

struct netif *xemac_add(struct netif *n,ip_addr_t *ip,ip_addr_t *mask,ip_addr_t *gw,
                        unsigned char *mac,UINTPTR base)
{
    assert(++adapter_calls==1 && base==PLATFORM_EMAC_BASEADDR);
    assert(*ip==(is("net42") ? 0xc0a8072a : 0xc0a8070a));
    assert(*mask==0xffffff00 && *gw==0xc0a80701);
    assert(!memcmp(mac,"\x00\x0a\x35\x00\x01",5) && mac[5]==(is("net42") ? 0x22 : 2));
    n->ip_addr=*ip;
    return n;
}
#if LWIP_DHCP
err_t dhcp_start(struct netif *n)
{
    /* Clear the address to make an unexpected DHCP call observable. */
    n->ip_addr=0;
    return ERR_OK;
}
#endif
void check_identity(void)
{
    char input[]="info", out[RESPONSE_SIZE];
    assert(adapter_calls==1);
    command(input,out);
    assert(strstr(out,is("net42") ? " ip=192.168.7.42 mac=00:0a:35:00:01:22" :
                                    " ip=192.168.7.10 mac=00:0a:35:00:01:02"));
    if (is("net42") || is("net103")) {
        assert(strstr(out,is("net42") ? "address_source=uEnv.txt uenv_octet=42 sd_status=ok" :
                                       "address_source=uEnv.txt uenv_octet=103 sd_status=ok"));
    } else {
        assert(strstr(out,"address_source=fallback uenv_octet=0"));
        assert(strstr(out,is("net2") || is("net_bad") ? "sd_status=bad_ip" :
                          is("net_io") ? "sd_status=io_error sd_error=0x11000001" :
                          is("net_no_file") ? "sd_status=no_file" :
                          is("net_power") ? "sd_status=init_error" :
                          is("net_chain") ? "sd_status=broken_chain" :
                          is("net_size") ? "sd_status=too_large" : "sd_status=clock_off"));
    }
}
