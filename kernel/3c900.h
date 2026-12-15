/* 3Com EtherLink XL PCI 3C900 (Boomerang) 10 Mbps Ethernet driver. */
#ifndef C900_H
#define C900_H

#include "netdev.h"

int c900_init(void);
void c900_get_mac(unsigned char out[6]);
int c900_rx(unsigned char *buf, unsigned int maxlen);
int c900_tx(const unsigned char *buf, unsigned int len);
int c900_link_up(void);
void c900_print_info(void);
void c900_dump_regs(void);
void c900_dump_brief(void);
void c900_reset(void);
void c900_stop(void);

extern const struct netdev c900_netdev;

#endif
