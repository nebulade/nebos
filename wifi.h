/* WiFi station (Intel 7265D/3165, 6200/6300): 802.11 MLME, Ethernet <-> 802.11 data
 * path, EAPOL queue for the ring-3 supplicant, and the `wifi` netdev.  The
 * firmware and the PCIe transport are iwl_mvm.c / iwl_trans.c. */
#ifndef WIFI_H
#define WIFI_H

#include "netdev.h"

extern const struct netdev wifi_netdev;

/* SYS_WIFI dispatcher (syscall.c). */
int sys_wifi(int op, int a2, int a3);

/* Stop the card's DMA before a kexec, even when it is not the active
 * netdev (its RX ring would otherwise keep writing into freed pages). */
void wifi_shutdown(void);

#endif
