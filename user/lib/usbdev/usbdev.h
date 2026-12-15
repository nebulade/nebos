/* Thin ring-3 wrapper around the generic SYS_USB service. */
#ifndef USBDEV_H
#define USBDEV_H

#include "syscall.h"

int usbdev_count(void);
int usbdev_info(unsigned int index, struct sys_usb_iface *out);
int usbdev_open(unsigned int index);
void usbdev_close(int handle);

int usbdev_ctrl_in(int handle, unsigned int rt, unsigned int req,
		   unsigned int value, unsigned int index,
		   void *buf, unsigned int len);
int usbdev_ctrl_out(int handle, unsigned int rt, unsigned int req,
		    unsigned int value, unsigned int index,
		    const void *buf, unsigned int len);
int usbdev_bulk_out(int handle, unsigned int ep, unsigned int mps,
		    const void *buf, unsigned int len, int zero_packet);
int usbdev_bulk_in(int handle, unsigned int ep, unsigned int mps,
		   void *buf, unsigned int len, unsigned int timeout_ms);
int usbdev_reset(int handle, unsigned int ep, int dir_in);

#endif
