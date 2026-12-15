/* Scanner frontend: device discovery and backend dispatch. */

#include <stdlib.h>

#include "scan.h"
#include "scan_internal.h"
#include "usbdev.h"

static const struct scan_backend *const backends[] = {
	&scan_backend_ledm,
};

static int scan_debug_on;
static char open_err[96] = "scanner open failed";

void scan_set_debug(int on)
{
	scan_debug_on = on;
}

int scan_debug_enabled(void)
{
	return scan_debug_on;
}

void scan_open_fail(const char *msg)
{
	unsigned int i = 0;

	while (msg && msg[i] && i + 1 < sizeof(open_err)) {
		open_err[i] = msg[i];
		i++;
	}
	open_err[i] = '\0';
}

const char *scan_open_error(void)
{
	return open_err;
}

static void hex4(char *out, unsigned int v)
{
	static const char h[] = "0123456789abcdef";

	out[0] = h[(v >> 12) & 15];
	out[1] = h[(v >> 8) & 15];
	out[2] = h[(v >> 4) & 15];
	out[3] = h[v & 15];
}

int scan_discover(struct scan_device *out, int max)
{
	int count = usbdev_count();
	int found = 0;

	if (!out || max <= 0 || count <= 0)
		return 0;
	for (int i = 0; i < count && found < max; i++) {
		struct sys_usb_iface in;
		const struct scan_backend *be = 0;

		if (usbdev_info((unsigned int)i, &in) != 1)
			continue;
		if (in.flags & SYS_USB_IF_KERNEL)
			continue;
		if (in.alt != 0 || !in.ep_in || !in.ep_out)
			continue;
		for (unsigned int b = 0; b < sizeof(backends) / sizeof(backends[0]); b++) {
			if (backends[b]->match(&in)) {
				be = backends[b];
				break;
			}
		}
		if (!be)
			continue;
		{
			struct scan_device *d = &out[found++];
			unsigned int n = 0;
			const char *nm = be->name;

			while (nm && nm[n] && n + 1 < sizeof(d->name))
				n++;
			for (unsigned int k = 0; k < n; k++)
				d->name[k] = nm[k];
			if (n + 1 < sizeof(d->name))
				d->name[n++] = ' ';
			if (n + 5 < sizeof(d->name)) {
				hex4(&d->name[n], in.vendor);
				n += 4;
				d->name[n++] = ':';
				hex4(&d->name[n], in.product);
				n += 4;
				d->name[n] = '\0';
			} else {
				d->name[n] = '\0';
			}
			d->vendor = in.vendor;
			d->product = in.product;
			d->index = (unsigned int)i;
		}
	}
	return found;
}

int scan_open(const struct scan_device *dev, struct scan_session **out)
{
	struct sys_usb_iface in;
	const struct scan_backend *be = 0;
	struct scan_session *s;

	scan_open_fail("scanner open failed");
	if (!dev || !out)
		return -1;
	if (usbdev_info(dev->index, &in) != 1) {
		scan_open_fail("scanner interface disappeared");
		return -1;
	}
	if ((in.flags & SYS_USB_IF_KERNEL) || in.alt != 0 ||
	    !in.ep_in || !in.ep_out) {
		scan_open_fail("scanner interface is unavailable");
		return -1;
	}
	for (unsigned int b = 0; b < sizeof(backends) / sizeof(backends[0]); b++) {
		if (backends[b]->match(&in)) {
			be = backends[b];
			break;
		}
	}
	if (!be) {
		scan_open_fail("no scanner backend matches the interface");
		return -1;
	}
	s = (struct scan_session *)calloc(1, sizeof(*s));
	if (!s) {
		scan_open_fail("out of memory");
		return -1;
	}
	s->ops = be;
	if (be->open(s, dev) != 0) {
		free(s);
		return -1;
	}
	*out = s;
	return 0;
}

void scan_close(struct scan_session *s)
{
	if (!s)
		return;
	if (s->ops && s->ops->close)
		s->ops->close(s);
	free(s);
}

int scan_get_caps(struct scan_session *s, struct scan_caps *out)
{
	if (!s || !s->ops || !s->ops->get_caps)
		return -1;
	return s->ops->get_caps(s, out);
}

int scan_start(struct scan_session *s, const struct scan_settings *st)
{
	if (!s || !s->ops || !s->ops->start)
		return -1;
	return s->ops->start(s, st);
}

int scan_poll(struct scan_session *s, struct scan_progress *p)
{
	if (!s || !s->ops || !s->ops->poll)
		return -1;
	return s->ops->poll(s, p);
}

int scan_read(struct scan_session *s, void *buf, unsigned int max,
	      unsigned int *out_len, struct scan_progress *p)
{
	if (!s || !s->ops || !s->ops->read)
		return -1;
	return s->ops->read(s, buf, max, out_len, p);
}

int scan_cancel(struct scan_session *s)
{
	if (!s || !s->ops || !s->ops->cancel)
		return -1;
	return s->ops->cancel(s);
}

const char *scan_error(const struct scan_session *s)
{
	if (!s || !s->ops || !s->ops->error)
		return "scanner error";
	return s->ops->error(s);
}
