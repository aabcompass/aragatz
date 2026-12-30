#ifndef ARAGATZ_HVPS_POWER_H
#define ARAGATZ_HVPS_POWER_H
#include "control.h"
#if AR_HAVE_HVPS

enum {
    EXP_CHIPS = 3, MCP_IODIR = 0, MCP_IPOL, MCP_GPINTEN, MCP_DEFVAL, MCP_INTCON,
    MCP_IOCON, MCP_GPPU, MCP_INTF, MCP_INTCAP, MCP_GPIO, MCP_OLAT
};

unsigned hvps_ec_mask(void);
const char *hvps_init_ecs(unsigned mask, char *out);

#if !ARAGATZ_HVPS_LAB
/* SPI is private to the application loop. Only the power owner may access
 * clearing registers or change an expander while monitoring is active. */
int hvps_initialized(void);
int hvps_intr_low(void);
const char *hvps_exp_access(unsigned chip, unsigned addr, uint8_t *value, int write);
void hvps_save_levels(const uint8_t *dir, const uint8_t *gpio, const char *error);

void hvps_irq_init(void);
const char *diag_hvps_irq(char *out);
void hvps_irq_info(char *out);
int hvps_power_held(void);
void hvps_wiring_changed(void);
const char *hvps_config_interlock(void);
void hvps_expect_cathode(uint32_t word);
void hvps_live_write_failed(const char *error);
const char *hvps_on_ready(unsigned mask);
void hvps_start_on(unsigned mask);
void hvps_start_off(unsigned mask);
void hvps_power_service(void);
int hvps_power_done(const char **error);
void hvps_power_status(const unsigned *ec, unsigned count, char *out);
#endif
#endif
#endif
