/* Replace only the board identity passed to the existing Vitis GEM0 adapter.
 * No generated source changes, no second network interface or PHY driver. */
#include "control.h"
#include "uenv.h"
#include "lwip/opt.h"
#include "netif/xadapter.h"
#include <stdio.h>
#include <string.h>

#if !LWIP_IPV4 || LWIP_IPV6
#error "Aragatz Control requires the IPv4-only echo project"
#endif

#if LWIP_DHCP
#include "lwip/dhcp.h"
static struct netif *control_netif;

/* The Vitis echo main can call dhcp_start after netif_set_up. GEM0 already
 * has its static address, so leave it in place and skip DHCP discovery.
 * Preserve the BSP's normal behavior for any other interface. */
extern __typeof__(dhcp_start) __real_dhcp_start;
err_t __wrap_dhcp_start(struct netif *netif)
{
    if (netif && netif == control_netif) return ERR_OK;
    return __real_dhcp_start(netif);
}
#endif

static struct {
    uint8_t raw_host, host, mac[6];
    uint32_t error;
    int status, loaded;
} address;

static void load_identity(void)
{
    if (address.loaded) return;
    address.status = uenv_sd_config(&address.raw_host, &address.error);
    unsigned host = address.status == FROM_SD ? address.raw_host : 10;
    if (host == 103) host = 10;  /* Legacy Mini-EUSO alias, before deriving MAC. */
    address.host = (uint8_t)host;
    const uint8_t mac[6] = {0, 0x0a, 0x35, 0, 1, (uint8_t)(host - 8)};
    memcpy(address.mac, mac, sizeof mac);
    address.loaded = 1;
}

extern __typeof__(xemac_add) __real_xemac_add;
struct netif *__wrap_xemac_add(struct netif *netif, ip_addr_t *ip, ip_addr_t *mask,
                              ip_addr_t *gateway, unsigned char *mac, UINTPTR base)
{
    if (base != XPAR_XEMACPS_0_BASEADDR || !ip || !mask || !gateway || !mac) return NULL;
    load_identity();
    IP4_ADDR(ip, 192, 168, 7, address.host);
    IP4_ADDR(mask, 255, 255, 255, 0);
    IP4_ADDR(gateway, 192, 168, 7, 1);
    memcpy(mac, address.mac, sizeof address.mac);
    struct netif *added = __real_xemac_add(netif, ip, mask, gateway, mac, base);
#if LWIP_DHCP
    control_netif = added;
#endif
    return added;
}

void append_identity(char *out)
{
    static const char *const names[] = {
        "ok", "clock_off", "init_error", "io_error", "no_fat",
        "no_file", "bad_ip", "too_large", "broken_chain"
    };
    size_t n = strlen(out);
    if (!address.loaded) {
        snprintf(out+n, RESPONSE_SIZE-n, " address_source=unknown");
        return;
    }
    const uint8_t *m = address.mac;
    snprintf(out+n, RESPONSE_SIZE-n,
             " ip=192.168.7.%u mac=%02x:%02x:%02x:%02x:%02x:%02x address_source=%s"
             " uenv_octet=%u sd_status=%s sd_error=0x%08x",
             (unsigned)address.host, m[0], m[1], m[2], m[3], m[4], m[5],
             address.status == FROM_SD ? "uEnv.txt" : "fallback",
             (unsigned)address.raw_host, names[address.status], (unsigned)address.error);
}
