/* SYS_USB: ring-3 USB client sessions and bounded transfers. */

#include "mm.h"
#include "paging.h"
#include "process.h"
#include "sched.h"
#include "sys_usb.h"
#include "syscall.h"
#include "timer.h"
#include "usb.h"

#define USB_XFER_MAX    2048u
#define USB_SESSION_MAX 8

struct usb_session {
	unsigned int used;
	unsigned int pid;
	unsigned int ctrl;
	unsigned int addr;
	unsigned int mps;
	unsigned int low;
	unsigned int iface;
};

static struct usb_session *sessions;
static unsigned char *bounce;

static void kcopy(void *d, const void *s, unsigned int n)
{
	__asm__ volatile ("cld; rep movsb"
			  : "+D"(d), "+S"(s), "+c"(n) : : "memory");
}

static void kzero(void *d, unsigned int n)
{
	__asm__ volatile ("cld; rep stosb"
			  : "+D"(d), "+c"(n) : "a"(0) : "memory");
}

static int usb_storage_ready(void)
{
	unsigned char *p;

	if (!sessions) {
		p = (unsigned char *)mm_alloc_page();
		if (!p)
			return -1;
		kzero(p, 4096);
		sessions = (struct usb_session *)p;
	}
	if (!bounce) {
		p = (unsigned char *)mm_alloc_page();
		if (!p)
			return -1;
		bounce = p;
	}
	return 0;
}

static struct usb_session *session_for(unsigned int handle)
{
	unsigned int pid = current_proc() ? current_proc()->pid : 0;
	struct usb_session *s;

	if (!sessions || !handle || handle > USB_SESSION_MAX)
		return 0;
	s = &sessions[handle - 1];
	return (s->used && s->pid == pid) ? s : 0;
}

void sys_usb_reap(unsigned int pid)
{
	if (!sessions)
		return;
	for (unsigned int i = 0; i < USB_SESSION_MAX; i++)
		if (sessions[i].used && sessions[i].pid == pid)
			sessions[i].used = 0;
}

static int usb_do_ctrl(struct usb_session *s, const struct sys_usb_req *r,
		       unsigned int cr3)
{
	int ret;
	int dir_in = (r->flags & SYS_USB_REQ_CTRL_IN) != 0;

	if (r->len > USB_XFER_MAX)
		return SYS_EINVAL;
	if (r->len && !paging_user_range_ok(cr3, r->buf, r->len, dir_in))
		return SYS_EINVAL;
	if (!dir_in && r->len)
		kcopy(bounce, (const void *)r->buf, r->len);
	if (usb_bus_claim_wait_hid(500) != 0)
		return SYS_USB_EBUSY;
	if (dir_in) {
		unsigned int n;

		ret = usb_control_in(s->ctrl, s->addr, s->mps, (int)s->low,
				     (unsigned char)r->rt,
				     (unsigned char)r->request,
				     (unsigned short)r->value,
				     (unsigned short)r->w_index,
				     bounce, r->len);
		if (ret > 0) {
			n = (unsigned int)ret;
			if (n > r->len)
				n = r->len;
			kcopy((void *)r->buf, bounce, n);
			ret = (int)n;
		}
	} else if (r->len) {
		ret = usb_control_out_data(s->ctrl, s->addr, s->mps,
					   (int)s->low, (unsigned char)r->rt,
					   (unsigned char)r->request,
					   (unsigned short)r->value,
					   (unsigned short)r->w_index,
					   bounce, r->len);
	} else {
		ret = usb_control_out(s->ctrl, s->addr, s->mps, (int)s->low,
				      (unsigned char)r->rt,
				      (unsigned char)r->request,
				      (unsigned short)r->value,
				      (unsigned short)r->w_index);
	}
	usb_bus_release();
	return ret < 0 ? SYS_EIO : ret;
}

static int usb_do_bulk_out(struct usb_session *s,
			   const struct sys_usb_req *r, unsigned int cr3)
{
	int ret;

	if (!r->len || r->len > USB_XFER_MAX || r->ep < 1 || r->ep > 15 ||
	    r->mps < 1 || r->mps > 1024 ||
	    !paging_user_range_ok(cr3, r->buf, r->len, 0))
		return SYS_EINVAL;
	kcopy(bounce, (const void *)r->buf, r->len);
	if (usb_bus_claim_wait_hid(500) != 0)
		return SYS_USB_EBUSY;
	ret = usb_bulk_out(s->ctrl, s->addr, r->ep, r->mps, bounce, r->len,
			   (r->flags & SYS_USB_REQ_ZERO_PACKET) != 0);
	usb_bus_release();
	/* The HCD wrappers return 0 on success; SYS_USB reports bytes. */
	return ret < 0 ? SYS_EIO : (int)r->len;
}

static int usb_do_bulk_in(struct usb_session *s,
			  const struct sys_usb_req *r, unsigned int cr3)
{
	unsigned int len, timeout, t0;
	int ret;

	if (!r->len || r->ep < 1 || r->ep > 15 || r->mps < 1 ||
	    r->mps > 1024)
		return SYS_EINVAL;
	len = r->len > USB_XFER_MAX ? USB_XFER_MAX : r->len;
	if (!paging_user_range_ok(cr3, r->buf, len, 1))
		return SYS_EINVAL;
	timeout = r->timeout_ms ? r->timeout_ms : 5000u;
	if (usb_bus_claim_wait_hid(500) != 0)
		return SYS_USB_EBUSY;
	t0 = get_ticks_ms();
	for (;;) {
		ret = usb_bulk_in(s->ctrl, s->addr, r->ep, r->mps, bounce,
				  len);
		if (ret > 0) {
			if ((unsigned int)ret > len)
				ret = (int)len;
			kcopy((void *)r->buf, bounce, (unsigned int)ret);
			break;
		}
		if (ret < 0) {
			ret = SYS_EIO;
			break;
		}
		if (get_ticks_ms() - t0 >= timeout) {
			usb_bulk_reset(s->ctrl, s->addr, r->ep, 1);
			ret = SYS_USB_ETIMEDOUT;
			break;
		}
		process_sleep_ms(1);
	}
	usb_bus_release();
	return ret;
}

static int usb_do_reset(struct usb_session *s, const struct sys_usb_req *r)
{
	int in = (r->flags & SYS_USB_REQ_RESET_IN) != 0;
	unsigned int ep = r->ep;

	if (ep < 1 || ep > 15)
		return SYS_EINVAL;
	if (usb_bus_claim_wait_hid(500) != 0)
		return SYS_USB_EBUSY;
	usb_control_out(s->ctrl, s->addr, s->mps, (int)s->low, 0x02u, 0x01u,
			0, (unsigned short)(ep | (in ? 0x80u : 0u)));
	usb_bulk_reset(s->ctrl, s->addr, ep, in);
	usb_bus_release();
	return 0;
}

int sys_usb(void *ureq)
{
	struct sys_usb_req r;
	struct usb_session *s;
	struct sys_usb_iface info;
	unsigned int cr3 = current_proc()->cr3;
	unsigned int pid = current_proc()->pid;
	int ret = SYS_EINVAL;

	if (usb_storage_ready() != 0)
		return SYS_EIO;
	if (!ureq || !paging_user_range_ok(cr3, (unsigned int)ureq,
					   sizeof(r), 1))
		return SYS_EINVAL;
	kcopy(&r, ureq, sizeof(r));
	r.result = 0;

	switch (r.op) {
	case SYS_USB_OP_COUNT:
		ret = usb_client_count();
		break;
	case SYS_USB_OP_INFO:
		if (!paging_user_range_ok(cr3, r.buf, sizeof(info), 1))
			break;
		if (!usb_client_info(r.index, &info)) {
			ret = SYS_ENODEV;
			break;
		}
		kcopy((void *)r.buf, &info, sizeof(info));
		ret = 1;
		break;
	case SYS_USB_OP_OPEN: {
		unsigned int i;

		if (!usb_client_info(r.index, &info)) {
			ret = SYS_ENODEV;
			break;
		}
		if (info.flags & SYS_USB_IF_KERNEL) {
			ret = SYS_USB_EACCESS;
			break;
		}
		for (i = 0; i < USB_SESSION_MAX; i++) {
			if (sessions[i].used && sessions[i].ctrl == info.ctrl &&
			    sessions[i].addr == info.addr &&
			    sessions[i].iface == info.iface) {
				ret = SYS_USB_EBUSY;
				break;
			}
		}
		if (i < USB_SESSION_MAX)
			break;
		for (i = 0; i < USB_SESSION_MAX; i++)
			if (!sessions[i].used)
				break;
		if (i == USB_SESSION_MAX) {
			ret = SYS_USB_EBUSY;
			break;
		}
		s = &sessions[i];
		s->used = 1;
		s->pid = pid;
		s->ctrl = info.ctrl;
		s->addr = info.addr;
		s->mps = info.mps;
		s->low = info.low_speed;
		s->iface = info.iface;
		ret = (int)(i + 1);
		break;
	}
	case SYS_USB_OP_CLOSE:
		s = session_for(r.index);
		if (!s) {
			ret = SYS_EBADF;
			break;
		}
		s->used = 0;
		ret = 0;
		break;
	case SYS_USB_OP_CTRL:
		s = session_for(r.index);
		ret = s ? usb_do_ctrl(s, &r, cr3) : SYS_EBADF;
		break;
	case SYS_USB_OP_BULK_OUT:
		s = session_for(r.index);
		ret = s ? usb_do_bulk_out(s, &r, cr3) : SYS_EBADF;
		break;
	case SYS_USB_OP_BULK_IN:
		s = session_for(r.index);
		ret = s ? usb_do_bulk_in(s, &r, cr3) : SYS_EBADF;
		break;
	case SYS_USB_OP_RESET:
		s = session_for(r.index);
		ret = s ? usb_do_reset(s, &r) : SYS_EBADF;
		break;
	default:
		break;
	}
	r.result = (unsigned int)ret;
	kcopy(ureq, &r, sizeof(r));
	return ret;
}
