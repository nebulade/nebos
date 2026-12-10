/* Intel 8255x (PRO/100) Ethernet driver (see e100.c). */
#ifndef E100_H
#define E100_H

#include "netdev.h"

/* Probe + reset + configure the NIC.  Idempotent; 0 on success, -1 if the
 * device is absent (or its descriptors could not be allocated). */
int e100_init(void);

/* 1 once a supported NIC has been probed successfully. */
int e100_present(void);

/* Copy the NIC's 6-byte MAC address into out[]. */
void e100_get_mac(unsigned char out[6]);

/* Status lines (chip, PCI address, MAC, PHY, link and counters). */
void e100_print_info(void);

/* Short counter summary for the boot log. */
void e100_dump_brief(void);

/* Register dump for `netregs`. */
void e100_dump_regs(void);

/* Poll one received frame: length (>= 14), or -1 when none is pending. */
int e100_rx(unsigned char *buf, unsigned int maxlen);

/* Transmit a raw Ethernet frame.  0 on success, -1 on error. */
int e100_tx(const unsigned char *buf, unsigned int len);

/* netdev adapter (see netdev.h). */
extern const struct netdev e100_netdev;

#endif
