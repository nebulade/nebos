/* USB RNDIS tethering driver (Android phones and QEMU usb-net). */
#ifndef RNDIS_H
#define RNDIS_H

#include "netdev.h"

extern const struct netdev rndis_netdev;

/* Register the USB device probe; call before the first USB scan. */
void rndis_register(void);

#endif
