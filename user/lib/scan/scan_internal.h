/* Backend interface shared by scan.c and the protocol backends. */
#ifndef SCAN_INTERNAL_H
#define SCAN_INTERNAL_H

#include "scan.h"
#include "syscall.h"

struct scan_backend {
	const char *name;
	int (*match)(const struct sys_usb_iface *iface);
	int (*open)(struct scan_session *s, const struct scan_device *dev);
	void (*close)(struct scan_session *s);
	int (*get_caps)(struct scan_session *s, struct scan_caps *out);
	int (*start)(struct scan_session *s, const struct scan_settings *st);
	int (*poll)(struct scan_session *s, struct scan_progress *p);
	int (*read)(struct scan_session *s, void *buf, unsigned int max,
		    unsigned int *out_len, struct scan_progress *p);
	int (*cancel)(struct scan_session *s);
	const char *(*error)(const struct scan_session *s);
};

struct scan_session {
	const struct scan_backend *ops;
	void *priv;
};

extern const struct scan_backend scan_backend_ledm;
int scan_debug_enabled(void);
void scan_open_fail(const char *msg);

/* XML parsers (host-testable, no syscalls). */
int scan_parse_caps(const char *xml, unsigned int len, struct scan_caps *c);
int scan_parse_status(const char *xml, unsigned int len);
/* Returns 0 waiting, 1 ready (binary_url filled), 2 canceled, 3 completed/no
 * image, -1 malformed. */
int scan_parse_job(const char *xml, unsigned int len,
		   char *binary_url, unsigned int url_cap);

#endif
