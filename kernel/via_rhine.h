/* VIA Rhine (VT86C100A / VT6102 / VT6105 / VT6105M) Ethernet driver. */
#ifndef VIA_RHINE_H
#define VIA_RHINE_H

/* Probe + reset + configure the NIC.  Idempotent; 0 on success, -1 if absent. */
int via_rhine_init(void);

void via_rhine_get_mac(unsigned char out[6]);
void via_rhine_set_mac(const unsigned char mac[6]);
int  via_rhine_rx(unsigned char *buf, unsigned int maxlen);
int  via_rhine_tx(const unsigned char *buf, unsigned int len);
int  via_rhine_link_up(void);
int  via_rhine_set_speed(unsigned int mbps);
int  via_rhine_set_loopback(int on);

void via_rhine_print_info(void);
void via_rhine_dump_regs(void);
void via_rhine_reset(void);
void via_rhine_stop(void);

/* netdev adapter (see netdev.h). */
#include "netdev.h"
extern const struct netdev via_rhine_netdev;

#endif
