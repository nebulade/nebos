/* Thin ring-3 wrapper around SYS_USB (see kernel/sys_usb.c). */

#include "usbdev.h"
#include "ucmd_lib.h"

static int usb_call(struct sys_usb_req *r)
{
	int ret;

	r->result = 0;
	ret = u_syscall1(SYS_USB, (int)r);
	if ((int)r->result < 0)
		return (int)r->result;
	return ret < 0 ? ret : (int)r->result;
}

int usbdev_count(void)
{
	struct sys_usb_req r;

	for (unsigned int i = 0; i < sizeof(r); i++)
		((unsigned char *)&r)[i] = 0;
	r.op = SYS_USB_OP_COUNT;
	return usb_call(&r);
}

int usbdev_info(unsigned int index, struct sys_usb_iface *out)
{
	struct sys_usb_req r;

	for (unsigned int i = 0; i < sizeof(r); i++)
		((unsigned char *)&r)[i] = 0;
	r.op = SYS_USB_OP_INFO;
	r.index = index;
	r.buf = (unsigned int)out;
	return usb_call(&r);
}

int usbdev_open(unsigned int index)
{
	struct sys_usb_req r;

	for (unsigned int i = 0; i < sizeof(r); i++)
		((unsigned char *)&r)[i] = 0;
	r.op = SYS_USB_OP_OPEN;
	r.index = index;
	return usb_call(&r);
}

void usbdev_close(int handle)
{
	struct sys_usb_req r;

	for (unsigned int i = 0; i < sizeof(r); i++)
		((unsigned char *)&r)[i] = 0;
	r.op = SYS_USB_OP_CLOSE;
	r.index = (unsigned int)handle;
	(void)usb_call(&r);
}

int usbdev_ctrl_in(int handle, unsigned int rt, unsigned int req,
		   unsigned int value, unsigned int index,
		   void *buf, unsigned int len)
{
	struct sys_usb_req r;

	for (unsigned int i = 0; i < sizeof(r); i++)
		((unsigned char *)&r)[i] = 0;
	r.op = SYS_USB_OP_CTRL;
	r.index = (unsigned int)handle;
	r.buf = (unsigned int)buf;
	r.len = len;
	r.rt = rt;
	r.request = req;
	r.value = value;
	r.w_index = index;
	r.flags = SYS_USB_REQ_CTRL_IN;
	return usb_call(&r);
}

int usbdev_ctrl_out(int handle, unsigned int rt, unsigned int req,
		    unsigned int value, unsigned int index,
		    const void *buf, unsigned int len)
{
	struct sys_usb_req r;

	for (unsigned int i = 0; i < sizeof(r); i++)
		((unsigned char *)&r)[i] = 0;
	r.op = SYS_USB_OP_CTRL;
	r.index = (unsigned int)handle;
	r.buf = (unsigned int)buf;
	r.len = len;
	r.rt = rt;
	r.request = req;
	r.value = value;
	r.w_index = index;
	return usb_call(&r);
}

int usbdev_bulk_out(int handle, unsigned int ep, unsigned int mps,
		    const void *buf, unsigned int len, int zero_packet)
{
	struct sys_usb_req r;

	for (unsigned int i = 0; i < sizeof(r); i++)
		((unsigned char *)&r)[i] = 0;
	r.op = SYS_USB_OP_BULK_OUT;
	r.index = (unsigned int)handle;
	r.buf = (unsigned int)buf;
	r.len = len;
	r.ep = ep;
	r.mps = mps;
	if (zero_packet)
		r.flags |= SYS_USB_REQ_ZERO_PACKET;
	return usb_call(&r);
}

int usbdev_bulk_in(int handle, unsigned int ep, unsigned int mps,
		   void *buf, unsigned int len, unsigned int timeout_ms)
{
	struct sys_usb_req r;

	for (unsigned int i = 0; i < sizeof(r); i++)
		((unsigned char *)&r)[i] = 0;
	r.op = SYS_USB_OP_BULK_IN;
	r.index = (unsigned int)handle;
	r.buf = (unsigned int)buf;
	r.len = len;
	r.ep = ep;
	r.mps = mps;
	r.timeout_ms = timeout_ms;
	return usb_call(&r);
}

int usbdev_reset(int handle, unsigned int ep, int dir_in)
{
	struct sys_usb_req r;

	for (unsigned int i = 0; i < sizeof(r); i++)
		((unsigned char *)&r)[i] = 0;
	r.op = SYS_USB_OP_RESET;
	r.index = (unsigned int)handle;
	r.ep = ep;
	if (dir_in)
		r.flags |= SYS_USB_REQ_RESET_IN;
	return usb_call(&r);
}
