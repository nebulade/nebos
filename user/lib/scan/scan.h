/* Scanner frontend library.
 *
 * Frontends (the `scan` CLI and the `scanner` ngui app) use this API; they
 * never touch USB or protocol framing.  The first backend speaks HP LEDM
 * over the ff/cc/00 bulk interface via usbdev; future backends can use the
 * same session/poll/read contract. */
#ifndef SCAN_H
#define SCAN_H

#define SCAN_NAME_MAX 64
#define SCAN_MAX_RESOLUTIONS 16

#define SCAN_MODE_COLOR   0
#define SCAN_MODE_GRAY    1
#define SCAN_MODE_LINEART 2

#define SCAN_SOURCE_PLATEN 0

#define SCAN_PHASE_IDLE      0
#define SCAN_PHASE_STARTING  1
#define SCAN_PHASE_WAITING   2
#define SCAN_PHASE_RECEIVING 3
#define SCAN_PHASE_DONE      4
#define SCAN_PHASE_CANCELED  5

struct scan_caps {
	int flatbed;
	int adf;
	int color;
	int gray;
	int lineart;
	unsigned int min_w, min_h;   /* 1/300 inch */
	unsigned int max_w, max_h;   /* 1/300 inch */
	unsigned int resolutions[SCAN_MAX_RESOLUTIONS];
	int n_resolutions;
	char model[40];
};

struct scan_device {
	char name[SCAN_NAME_MAX];
	unsigned int vendor;
	unsigned int product;
	unsigned int index;          /* usbdev interface index */
};

struct scan_settings {
	unsigned int resolution;
	int mode;                    /* SCAN_MODE_* */
	int source;                  /* SCAN_SOURCE_* */
	unsigned int x, y, width, height; /* 1/300 inch; w/h 0 = full platen */
	int brightness;              /* 0..2000, 1000 = neutral */
	int contrast;                /* 0..2000, 1000 = neutral */
};

struct scan_progress {
	int phase;                   /* SCAN_PHASE_* */
	unsigned int bytes;          /* JPEG bytes received */
	int total;                   /* Content-Length if known, else -1 */
};

struct scan_session;

int scan_discover(struct scan_device *out, int max);
int scan_open(const struct scan_device *dev, struct scan_session **out);
void scan_close(struct scan_session *s);
int scan_get_caps(struct scan_session *s, struct scan_caps *out);
int scan_start(struct scan_session *s, const struct scan_settings *settings);
int scan_poll(struct scan_session *s, struct scan_progress *p);
int scan_read(struct scan_session *s, void *buf, unsigned int max,
	      unsigned int *out_len, struct scan_progress *p);
int scan_cancel(struct scan_session *s);
const char *scan_error(const struct scan_session *s);
const char *scan_open_error(void);
void scan_set_debug(int on);

#endif
