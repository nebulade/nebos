/* USB mass-storage class driver: Bulk-Only Transport (BOT) + SCSI.
 *
 * The USB core's device probe sees every enumerated device; this driver
 * parses the configuration for an interface with class 8 / subclass 6 /
 * protocol 0x50 (SCSI transparent, bulk-only), claims its bulk IN/OUT
 * endpoints and exposes the disk as `usb0..` once usbmsc_blk_scan() runs.
 *
 * UHCI, EHCI and xHCI implement the bulk-transfer ops; an OHCI device is left
 * unclaimed.  A UHCI stick runs at full speed.  The block layer calls
 * usbmsc_read/write/flush from blkdev.c.
 */

#include "usbmsc.h"
#include "blkdev.h"
#include "io.h"
#include "mm.h"
#include "serial.h"
#include "timer.h"
#include "usb.h"

#define USB_MSC_MAX		8
/* Keep one WRITE(10) data stage inside a single EHCI qTD (16 KiB, the five
 * 4 KB buffer pages) and inside what a cheap flash stick accepts in one
 * burst: a 62-sector (31 KiB) stage made the device NAK the second qTD for
 * seconds while it flushed the first 16 KiB.  Smaller WRITE(10)s cost one
 * CBW/CSW per chunk but complete on hardware that chokes on the 31 KiB
 * stage. */
#define MSC_CHUNK_SECTORS	32u
#define MSC_BULK_CHUNK		2048u	/* EHCI's fixed bulk-IN buffer */
#define MSC_TIMEOUT_MS		3000u
/* The first media access after enumeration can take seconds while the card
 * or stick finishes its internal initialisation.  It is better to wait on
 * the outstanding READ(10) than to reset the pipe and restart that work. */
#define MSC_FIRST_READ_MS	15000u
/* Best-effort boot probe: one bounded attempt, then leave the device for a
 * later `storage` rescan. */
#define MSC_PROBE_MS		5000u
/* A write can hit a flash flush: the CSW may arrive seconds after the data
 * stage.  The read path already gives the first access a long deadline; a
 * write gets this one for its CBW/CSW too. */
#define MSC_WRITE_MS		10000u
/* SYNCHRONIZE CACHE can wait for everything the stick has cached, including
 * writes made before the format.  The old 3 s command timeout turned that
 * wait into a failed flush plus a reset/retry, while the medium was still
 * committing the data. */
#define MSC_FLUSH_MS		60000u
#define MSC_CBW_SIG		0x43425355u	/* "USBC" LE */
#define MSC_CSW_SIG		0x53425355u	/* "USBS" LE */

/* The BOT stage a command failed in, for the error trail. */
enum { MSC_STAGE_NONE, MSC_STAGE_CBW, MSC_STAGE_DATA, MSC_STAGE_CSW };

struct usb_msc {
	int present;
	unsigned int ctrl, addr, mps, port;
	int low;
	unsigned int ep_in, ep_in_mps;	/* endpoint numbers (1..15) */
	unsigned int ep_out, ep_out_mps;
	unsigned int iface;
	unsigned int lun;		/* BOT LUN of this slot */
	unsigned int max_lun;		/* from GET_MAX_LUN */
	unsigned int config;		/* configuration value, for recovery */
	unsigned int timeout_ms;	/* bulk-IN deadline */
	unsigned int first_read;	/* media not read since the probe */
	unsigned int first_write;	/* no write since the probe */
	int failed;			/* last media read failed */
	unsigned int sectors;
	unsigned int tag;
	unsigned int last_status, last_residue;
	unsigned int last_stage;
	unsigned int sense_key, sense_asc, sense_ascq;
	char model[41];
};

/* Page-allocated state keeps the kernel BSS below the low-memory wall. */
static struct usb_msc *msc;
static char (*msc_names)[6];
_Static_assert(sizeof(struct usb_msc) * USB_MSC_MAX +
	       USB_MSC_MAX * 6 <= 4096,
	       "USB MSC state must fit one page");
static unsigned int msc_generation;
static int msc_probe_only;
/* The device the shared HCD bulk endpoint state was last configured for. */
static int msc_last_unit = -1;

static void msc_fail_log(struct usb_msc *m, const char *op,
			 unsigned int lba, unsigned int count,
			 unsigned int status, unsigned int stage,
			 unsigned int residue);

void usbmsc_set_probe_only(int on)
{
	msc_probe_only = on;
}

void usbmsc_begin_full_scan(void)
{
	unsigned int i;

	if (!msc)
		return;
	/* The next command must re-synchronise the bulk data toggles instead
	 * of assuming the HCD's endpoint state still matches the device. */
	msc_last_unit = -1;
	for (i = 0; i < USB_MSC_MAX; i++)
		if (msc[i].present) {
			msc[i].first_read = 1;
			msc[i].first_write = 1;
			msc[i].failed = 0;
		}
}

int usbmsc_slot_failed(unsigned int unit)
{
	return msc && unit < USB_MSC_MAX && msc[unit].present && msc[unit].failed;
}

static unsigned int rd32le(const unsigned char *p)
{
	return (unsigned int)p[0] | ((unsigned int)p[1] << 8) |
	       ((unsigned int)p[2] << 16) | ((unsigned int)p[3] << 24);
}

static unsigned int rd32be(const unsigned char *p)
{
	return ((unsigned int)p[0] << 24) | ((unsigned int)p[1] << 16) |
	       ((unsigned int)p[2] << 8) | (unsigned int)p[3];
}

static void put32le(unsigned char *p, unsigned int v)
{
	p[0] = (unsigned char)(v & 0xFF);
	p[1] = (unsigned char)((v >> 8) & 0xFF);
	p[2] = (unsigned char)((v >> 16) & 0xFF);
	p[3] = (unsigned char)((v >> 24) & 0xFF);
}

static void put16be(unsigned char *p, unsigned int v)
{
	p[0] = (unsigned char)((v >> 8) & 0xFF);
	p[1] = (unsigned char)(v & 0xFF);
}

static void put32be(unsigned char *p, unsigned int v)
{
	p[0] = (unsigned char)((v >> 24) & 0xFF);
	p[1] = (unsigned char)((v >> 16) & 0xFF);
	p[2] = (unsigned char)((v >> 8) & 0xFF);
	p[3] = (unsigned char)(v & 0xFF);
}

/* Sleeps inside a bus scan or a claimed storage-rescan command (see
 * usb_delay_ms); busy-waits everywhere else. */
static void msc_delay(unsigned int ms)
{
	usb_delay_ms(ms);
}

/* Bulk IN with a deadline.  Transfers larger than the host controller's
 * internal bulk-IN buffer are split; EHCI's is 2048 bytes. */
static int msc_bulk_in(struct usb_msc *m, unsigned char *buf, unsigned int len)
{
	unsigned int got = 0, t0 = get_ticks_ms();

	while (got < len) {
		unsigned int want = len - got;
		int n;

		if (want > MSC_BULK_CHUNK)
			want = MSC_BULK_CHUNK;
		n = usb_bulk_in(m->ctrl, m->addr, m->ep_in, m->ep_in_mps,
				buf + got, want);
		if (n < 0)
			return n == -2 ? -2 : -1;
		if (n > 0) {
			/* A short packet is normal inside a BOT data stage:
			 * the device may split it at any USB transfer
			 * boundary.  Keep reading until the Stage's known
			 * byte count is reached. */
			got += (unsigned int)n;
			t0 = get_ticks_ms();
		} else if (get_ticks_ms() - t0 > m->timeout_ms) {
			/* A timed-out bulk-IN qTD stays armed in the HCD
			 * schedule; cancel it or every later transfer sees
			 * the endpoint as permanently busy. */
			usb_bulk_reset(m->ctrl, m->addr, m->ep_in, 1);
			return -1;
		} else {
			usb_poll_relax(t0);
		}
	}
	return 0;
}

static int msc_bulk_out(struct usb_msc *m, const unsigned char *buf,
			unsigned int len)
{
	if (usb_bulk_out(m->ctrl, m->addr, m->ep_out, m->ep_out_mps,
			 buf, len, 0) != 0) {
		usb_bulk_reset(m->ctrl, m->addr, m->ep_out, 0);
		return -1;
	}
	return 0;
}

/* BOT reset + clear both bulk endpoint halts. */
static void msc_reset(struct usb_msc *m)
{
	int r1, r2, r3;

	r1 = usb_control_out(m->ctrl, m->addr, m->mps, m->low,
			     0x21, 0xFF, 0, (unsigned short)m->iface);
	r2 = usb_control_out(m->ctrl, m->addr, m->mps, m->low,
			     0x02, 0x01, 0,
			     (unsigned short)(0x80u | m->ep_in));
	r3 = usb_control_out(m->ctrl, m->addr, m->mps, m->low,
			     0x02, 0x01, 0, (unsigned short)m->ep_out);
	if (r1 < 0 || r2 < 0 || r3 < 0) {
		serial_puts(SERIAL_COM1, "usbmsc: reset ctl ");
		serial_putdec(SERIAL_COM1, (unsigned int)(r1 < 0));
		serial_putdec(SERIAL_COM1, (unsigned int)(r2 < 0));
		serial_putdec(SERIAL_COM1, (unsigned int)(r3 < 0));
		serial_putc(SERIAL_COM1, '\n');
	}
	/* CLEAR_FEATURE resets the device's endpoint toggle to DATA0; the
	 * host side must do the same or the next CBW/data stage is sent with
	 * the wrong toggle (real EHCI hardware rejects it, QEMU does not). */
	usb_bulk_reset(m->ctrl, m->addr, m->ep_in, 1);
	usb_bulk_reset(m->ctrl, m->addr, m->ep_out, 0);
	m->tag++;
}

/* Last-resort recovery for a device whose BOT reset did not restore the
 * pipes: re-apply the configuration.  That resets the device's endpoints
 * (and their data toggles) to DATA0 without a port reset, so the address
 * and the driver's endpoint numbers stay valid. */
static void msc_reconfigure(struct usb_msc *m)
{
	if (!m->config)
		return;
	usb_control_out(m->ctrl, m->addr, m->mps, m->low,
			0x00, 0x09, (unsigned short)m->config, 0);
	usb_bulk_reset(m->ctrl, m->addr, m->ep_in, 1);
	usb_bulk_reset(m->ctrl, m->addr, m->ep_out, 0);
}

/* The HCD keeps one bulk endpoint state per direction, shared by every
 * mass-storage device.  Switching to another device resets the host side to
 * DATA0, while that device's endpoint still expects the toggle left by its
 * last command; the first CBW or data stage is then discarded and the
 * command times out.  QEMU ignores data toggles, so this only shows on real
 * hardware.  A BOT reset plus CLEAR_FEATURE on both endpoints puts the
 * device back at DATA0 too. */
static void msc_switch_guard(unsigned int unit, struct usb_msc *m)
{
	if (msc_last_unit == (int)unit)
		return;
	msc_last_unit = (int)unit;
	msc_reset(m);
}

static int bot_cmd(struct usb_msc *m, const unsigned char *cb,
		   unsigned int cb_len, void *data, unsigned int data_len,
		   int dir_in)
{
	unsigned char cbw[31];
	unsigned char csw[13];
	unsigned int tag = ++m->tag;

	for (unsigned int i = 0; i < sizeof(cbw); i++)
		cbw[i] = 0;
	put32le(cbw, MSC_CBW_SIG);
	put32le(cbw + 4, tag);
	put32le(cbw + 8, data_len);
	cbw[12] = (unsigned char)(dir_in ? 0x80 : 0x00);
	cbw[13] = (unsigned char)(m->lun & 0x0Fu);
	cbw[14] = (unsigned char)cb_len;
	for (unsigned int i = 0; i < cb_len && i < 16; i++)
		cbw[15 + i] = cb[i];

	m->last_status = 0;
	m->last_residue = 0;
	m->last_stage = MSC_STAGE_CBW;
	if (msc_bulk_out(m, cbw, sizeof(cbw)) != 0) {
		m->last_status = 0xFF;
		return -1;
	}
	if (data_len) {
		m->last_stage = MSC_STAGE_DATA;
		if (dir_in) {
			int n = msc_bulk_in(m, (unsigned char *)data, data_len);

			if (n == -2) {
				m->last_status = 0xFE;
				return -3;      /* data-stage STALL */
			}
			if (n != 0) {
				m->last_status = 0xFF;
				return -1;
			}
		} else if (msc_bulk_out(m, (const unsigned char *)data,
					data_len) != 0) {
			m->last_status = 0xFF;
			return -1;
		}
	}
	m->last_stage = MSC_STAGE_CSW;
	{
		int n = msc_bulk_in(m, csw, sizeof(csw));

		if (n == -2) {
			m->last_status = 0xFE;
			return -3;
		}
		if (n != 0) {
			m->last_status = 0xFF;
			return -1;
		}
	}
	if (rd32le(csw) != MSC_CSW_SIG || rd32le(csw + 4) != tag) {
		m->last_status = 0xFF;
		return -1;
	}
	m->last_status = csw[12];
	m->last_residue = rd32le(csw + 8);
	if (csw[12] != 0) {
		/* A command that completed with CHECK CONDITION (or another
		 * SCSI status) has valid sense data; a transport failure does
		 * not.  -2 tells the recovery path to ask for the sense
		 * before resetting the pipe. */
		return -2;
	}
	if (m->last_residue != 0)
		return -1;
	return 0;
}

/* Fetch the sense data after a failed command so the next CBW does not keep
 * returning the same unit attention/medium error. */
static int msc_sense(struct usb_msc *m)
{
	unsigned char cb[6] = { 0x03, 0, 0, 0, 18, 0 };
	unsigned char data[18];

	m->sense_key = m->sense_asc = m->sense_ascq = 0;
	if (bot_cmd(m, cb, sizeof(cb), data, sizeof(data), 1) != 0)
		return -1;
	m->sense_key = data[2] & 0x0F;
	m->sense_asc = data[12];
	m->sense_ascq = data[13];
	return 0;
}

static int msc_inquiry(struct usb_msc *m, unsigned char data[36])
{
	unsigned char cb[6] = { 0x12, 0, 0, 0, 36, 0 };

	return bot_cmd(m, cb, sizeof(cb), data, 36, 1);
}

static int msc_read_capacity(struct usb_msc *m, unsigned int *sectors)
{
	unsigned char cb[10] = { 0x25, 0, 0, 0, 0, 0, 0, 0, 0, 0 };
	unsigned char data[8];
	unsigned int last, block;

	{
		int r = bot_cmd(m, cb, sizeof(cb), data, sizeof(data), 1);

		if (r != 0)
			return r;	/* -1 transport, -2 CHECK CONDITION */
	}
	last = rd32be(data);
	block = rd32be(data + 4);
	if (block != 512 || last == 0xFFFFFFFFu)
		return -1;
	*sectors = last + 1;
	return 0;
}

static int msc_read10(struct usb_msc *m, unsigned int lba, unsigned int count,
		      void *buf)
{
	unsigned char cb[10] = { 0x28, 0, 0, 0, 0, 0, 0, 0, 0, 0 };

	put32be(cb + 2, lba);
	put16be(cb + 7, count);
	return bot_cmd(m, cb, sizeof(cb), buf, count * 512u, 1);
}

static int msc_read10_retry(struct usb_msc *m, unsigned int lba,
			    unsigned int count, void *buf)
{
	unsigned int i, t0 = get_ticks_ms();
	unsigned int status = 0, stage = MSC_STAGE_NONE, residue = 0;
	int probe_only = msc_probe_only;
	int last_err = -1;

	for (i = 0; i < 3; i++) {
		int r;

		if (i == 0 && (m->first_read || probe_only))
			m->timeout_ms = probe_only ? MSC_PROBE_MS :
						    MSC_FIRST_READ_MS;
		r = msc_read10(m, lba, count, buf);
		if (r != 0) {
			status = m->last_status;
			stage = m->last_stage;
			residue = m->last_residue;
		}
		if (i == 0 && m->first_read) {
			unsigned int elapsed = get_ticks_ms() - t0;

			m->first_read = 0;
			m->timeout_ms = MSC_TIMEOUT_MS;
			if (r == 0 && elapsed > 1000) {
				serial_puts(SERIAL_COM1,
					    "usbmsc: first read ");
				serial_putdec(SERIAL_COM1, elapsed);
				serial_puts(SERIAL_COM1, " ms\n");
			}
		}
		if (r == 0) {
			if (probe_only)
				m->timeout_ms = MSC_TIMEOUT_MS;
			return 0;
		}
		if (probe_only) {
			/* Best-effort probe: do not spend the reset and retry
			 * chain on a device that did not answer.  `storage`
			 * will try the full path. */
			m->timeout_ms = MSC_TIMEOUT_MS;
			msc_fail_log(m, "read", lba, count, status, stage,
				     residue);
			return -1;
		}
		/* Only a completed command with a non-zero CSW status has
		 * sense data.  After a timeout the endpoint is in an
		 * unknown state, and a REQUEST SENSE would just add another
		 * multi-second timeout before the reset. */
		if (r == -2)
			msc_sense(m);
		last_err = r;
		msc_reset(m);
		/* If the BOT reset alone did not restore the pipes, reset the
		 * device configuration once before the next retry. */
		if (i == 0)
			msc_reconfigure(m);
		msc_delay(10);
	}
	if (probe_only)
		m->timeout_ms = MSC_TIMEOUT_MS;
	msc_fail_log(m, "read", lba, count, status, stage, residue);
	return last_err;
}

static int msc_write10(struct usb_msc *m, unsigned int lba, unsigned int count,
		       const void *buf)
{
	unsigned char cb[10] = { 0x2A, 0, 0, 0, 0, 0, 0, 0, 0, 0 };

	put32be(cb + 2, lba);
	put16be(cb + 7, count);
	return bot_cmd(m, cb, sizeof(cb), (void *)buf, count * 512u, 0);
}

/* Writes need the same recovery as reads: fetch the sense data after a CSW
 * status error, BOT reset the pipe, and re-apply the configuration once (a
 * device that ignored CLEAR_FEATURE sometimes only resets its endpoint
 * toggles on SET_CONFIGURATION). */
static int msc_write10_retry(struct usb_msc *m, unsigned int lba,
			     unsigned int count, const void *buf)
{
	unsigned int i, saved = m->timeout_ms;
	unsigned int status = 0, stage = MSC_STAGE_NONE, residue = 0;
	int last_err = -1;

	m->timeout_ms = MSC_WRITE_MS;
	for (i = 0; i < 3; i++) {
		int r = msc_write10(m, lba, count, buf);

		if (r == 0) {
			m->timeout_ms = saved;
			return 0;
		}
		status = m->last_status;
		stage = m->last_stage;
		residue = m->last_residue;
		last_err = r;
		if (r == -2)
			msc_sense(m);
		msc_reset(m);
		if (i == 0)
			msc_reconfigure(m);
		msc_delay(10);
	}
	msc_fail_log(m, "write", lba, count, status, stage, residue);
	m->timeout_ms = saved;
	return last_err;
}

/* One line that says which controller/stage a failed command died in; the
 * format/install commands show it to the user. */
static void msc_fail_log(struct usb_msc *m, const char *op,
			 unsigned int lba, unsigned int count,
			 unsigned int status, unsigned int stage,
			 unsigned int residue)
{
	io_putstr("usbmsc: ");
	io_putstr(op);
	io_putstr(" lba ");
	io_puthex(lba);
	io_putstr(" count ");
	io_puthex(count);
	io_putstr(" failed on ");
	io_putstr(usb_hcd_name_ctrl(m->ctrl));
	io_putstr(" ctrl ");
	io_puthex(m->ctrl);
	io_putstr(" addr ");
	io_puthex(m->addr);
	io_putstr(" stage ");
	if (stage == MSC_STAGE_CBW)
		io_putstr("cbw");
	else if (stage == MSC_STAGE_DATA)
		io_putstr("data");
	else if (stage == MSC_STAGE_CSW)
		io_putstr("csw");
	else
		io_putstr("-");
	if (status == 0xFF) {
		io_putstr(" transport");
	} else {
		io_putstr(" status ");
		io_puthex(status);
		io_putstr(" sense ");
		io_puthex((m->sense_key << 16) | (m->sense_asc << 8) |
			  m->sense_ascq);
	}
	if (residue) {
		io_putstr(" residue ");
		io_puthex(residue);
	}
	io_putchar('\n');
}

static int msc_sync_cache(struct usb_msc *m)
{
	unsigned char cb[10] = { 0x35, 0, 0, 0, 0, 0, 0, 0, 0, 0 };
	unsigned int saved = m->timeout_ms;
	int r;

	m->timeout_ms = MSC_FLUSH_MS;
	r = bot_cmd(m, cb, sizeof(cb), 0, 0, 0);
	m->timeout_ms = saved;
	return r;
}

/* Find and configure a bulk-only mass-storage interface. */
static int msc_config(struct usb_msc *m)
{
	unsigned char hdr[9], cfg[256];
	unsigned int total, i, config = 0;
	unsigned int ep_in = 0, ep_out = 0, ep_in_mps = 0, ep_out_mps = 0;
	unsigned int iface = 0;
	int found = 0;

	if (usb_control_in(m->ctrl, m->addr, m->mps, m->low,
			   0x80, 0x06, 0x0200, 0, hdr, sizeof(hdr)) < 0)
		return -1;
	total = (unsigned int)hdr[2] | ((unsigned int)hdr[3] << 8);
	if (total < 9 || total > sizeof(cfg))
		return -1;
	if (usb_control_in(m->ctrl, m->addr, m->mps, m->low,
			   0x80, 0x06, 0x0200, 0, cfg, total) != (int)total)
		return -1;
	config = cfg[5];
	if (!config)
		return -1;

	i = 0;
	while (i + 2 <= total) {
		unsigned int blen = cfg[i];
		unsigned int btype = cfg[i + 1];

		if (blen < 2 || i + blen > total)
			break;
		if (btype == 0x04 && blen >= 9) {	/* interface */
			if (cfg[i + 5] == 8 && cfg[i + 6] == 6 &&
			    cfg[i + 7] == 0x50) {
				found = 1;
				iface = cfg[i + 2];
				ep_in = ep_out = 0;
				ep_in_mps = ep_out_mps = 0;
			} else {
				found = 0;
			}
		} else if (btype == 0x05 && blen >= 7 && found) {
			unsigned int epa = cfg[i + 2];
			unsigned int attr = cfg[i + 3] & 3u;
			unsigned int mps = ((unsigned int)cfg[i + 4] |
					    ((unsigned int)cfg[i + 5] << 8)) &
					   0x7FFu;

			if (attr == 2) {
				if (epa & 0x80) {
					ep_in = epa & 0x0F;
					ep_in_mps = mps;
				} else {
					ep_out = epa & 0x0F;
					ep_out_mps = mps;
				}
			}
		}
		i += blen;
	}
	if (!found || !ep_in || !ep_out)
		return -1;
	if (usb_control_out(m->ctrl, m->addr, m->mps, m->low,
			    0x00, 0x09, (unsigned short)config, 0) < 0)
		return -1;

	m->iface = iface;
	m->config = config;
	m->ep_in = ep_in;
	m->ep_in_mps = ep_in_mps ? ep_in_mps : 64;
	m->ep_out = ep_out;
	m->ep_out_mps = ep_out_mps ? ep_out_mps : 64;

	/* Multi-slot readers expose one LUN per slot (the AU6362 puts CF,
	 * MS, MMC/SD and SM on LUNs 0..3).  A single-LUN device stalls this
	 * class request, which the spec defines as "LUN 0 only". */
	{
		unsigned char lun = 0;

		m->max_lun = 0;
		if (usb_control_in(m->ctrl, m->addr, m->mps, m->low,
				   0xA1, 0xFE, 0, (unsigned short)iface,
				   &lun, 1) >= 0 &&
		    lun < 8)
			m->max_lun = lun;
	}
	return 0;
}

static void msc_set_model(struct usb_msc *m, const unsigned char data[36])
{
	unsigned int i, n = 0;

	for (i = 0; i < 8; i++)
		m->model[n++] = (char)data[8 + i];
	m->model[n++] = ' ';
	for (i = 0; i < 16; i++)
		m->model[n++] = (char)data[16 + i];
	while (n && (m->model[n - 1] == ' ' || m->model[n - 1] == '\0'))
		n--;
	m->model[n] = '\0';
}

static void msc_copy_pipe(struct usb_msc *dst, const struct usb_msc *src,
			  unsigned int lun)
{
	dst->present = 0;
	dst->ctrl = src->ctrl;
	dst->addr = src->addr;
	dst->mps = src->mps;
	dst->low = src->low;
	dst->port = src->port;
	dst->ep_in = src->ep_in;
	dst->ep_in_mps = src->ep_in_mps;
	dst->ep_out = src->ep_out;
	dst->ep_out_mps = src->ep_out_mps;
	dst->iface = src->iface;
	dst->config = src->config;
	dst->lun = lun;
	dst->max_lun = src->max_lun;
	dst->timeout_ms = MSC_TIMEOUT_MS;
	dst->first_read = 0;
	dst->first_write = 0;
	dst->failed = 0;
	dst->tag = 0;
	dst->sectors = 0;
	dst->last_status = 0;
	dst->last_residue = 0;
	dst->last_stage = MSC_STAGE_NONE;
	dst->sense_key = dst->sense_asc = dst->sense_ascq = 0;
	dst->model[0] = '\0';
}

/* Probe one LUN.  INQUIRY identifies the slot, READ CAPACITY reports the
 * medium.  TEST UNIT READY is deliberately not used: the Alcor AU6362 NAKs it
 * on an empty slot and never sends a CSW, which desynchronised the BOT pipe
 * and made every later transfer (including the next enumeration) time out.
 * This reader stalls READ CAPACITY on an empty slot or an unsupported card
 * instead of returning a CSW; that leaves the endpoint halted and the reader
 * refuses every further CBW, so the caller stops the scan. */
static int probe_lun(struct usb_msc *m, unsigned char inquiry[36],
		     unsigned int *sectors)
{
	unsigned int t0;
	int r;

	r = msc_inquiry(m, inquiry);
	if (r != 0) {
		if (r == -3) {          /* the LUN stalled INQUIRY */
			serial_puts(SERIAL_COM1, "usbmsc: lun ");
			serial_putdec(SERIAL_COM1, m->lun);
			serial_puts(SERIAL_COM1, " stalled; stopping\n");
			msc_reset(m);
			msc_reconfigure(m);
			return -1;      /* the reader is dead for this scan */
		}
		if (r == -2)
			msc_sense(m);
		return r == -1 ? -1 : 0;
	}

	msc_set_model(m, inquiry);

	t0 = get_ticks_ms();
	for (;;) {
		r = msc_read_capacity(m, sectors);
		if (r == 0 && *sectors > 0)
			return 1;
		if (r == -3) {
			/* An empty slot or an unsupported card stalls READ
			 * CAPACITY instead of returning a CSW, and the reader
			 * then refuses every further CBW.  Clear the halt,
			 * re-apply the configuration and stop this scan. */
			serial_puts(SERIAL_COM1, "usbmsc: lun ");
			serial_putdec(SERIAL_COM1, m->lun);
			serial_puts(SERIAL_COM1, " stalled; stopping\n");
			msc_reset(m);
			msc_reconfigure(m);
			return -1;
		}
		if (r == -2) {
			msc_sense(m);
			if (m->sense_key == 0x02 && m->sense_asc == 0x3A)
				return 0;	/* MEDIUM NOT PRESENT */
		} else if (r == -1) {
			return -1;		/* transport failure */
		}
		if (get_ticks_ms() - t0 >= 5000)
			return 0;
		msc_delay(200);
	}
}

static int device_probe(unsigned int ctrl, unsigned int addr,
			unsigned int mps, int low_speed, unsigned int port,
			unsigned int vendor, unsigned int product)
{
	struct usb_msc *base, *m;
	unsigned char inquiry[36];
	unsigned int i, lun, max_lun, sectors = 0;
	int first = -1, found = 0;

	(void)vendor;
	(void)product;

	if (!msc)
		return 0;
	/* A new bus scan re-enumerates every device with fresh addresses;
	 * forget the old set on its first probe. */
	{
		unsigned int gen = usb_generation();

		if (gen != msc_generation) {
			for (i = 0; i < USB_MSC_MAX; i++)
				msc[i].present = 0;
			msc_generation = gen;
			msc_last_unit = -1;
		}
	}

	for (i = 0; i < USB_MSC_MAX; i++)
		if (!msc[i].present) {
			first = (int)i;
			break;
		}
	if (first < 0)
		return 0;

	base = &msc[(unsigned int)first];
	m = base;
	m->present = 0;
	m->ctrl = ctrl;
	m->addr = addr;
	m->mps = mps;
	m->low = low_speed;
	m->port = port;
	m->lun = 0;
	m->tag = 0;
	m->iface = 0;
	m->config = 0;
	m->timeout_ms = MSC_TIMEOUT_MS;
	m->first_read = 0;
	m->first_write = 0;
	m->failed = 0;
	m->model[0] = '\0';

	if (msc_config(m) != 0)
		return 0;
	/* SET_CONFIGURATION is supposed to reset both sides' endpoint toggles
	 * to DATA0, but this reader keeps its own BOT state across it.  Do the
	 * same BOT reset + CLEAR_FEATURE the media path uses (msc_reset), while
	 * the device still answers control requests, or the first CBW/data
	 * stage is sent with the wrong toggle and the reader hangs mid-stage. */
	msc_reset(m);
	msc_last_unit = -1;
	max_lun = m->max_lun;
	if (max_lun > 7)
		max_lun = 7;
	serial_puts(SERIAL_COM1, "usbmsc: max lun ");
	serial_putdec(SERIAL_COM1, max_lun);
	serial_puts(SERIAL_COM1, "\n");

	/* The AU6362 exposes one LUN per slot (this unit: 0 SD, 1 CF,
	 * 2 SM, 3 MS).  An empty slot stalls READ CAPACITY and the reader then
	 * refuses further CBWs until it is port-reset, so the first populated
	 * LUN must be found before an empty one.  INQUIRY identifies the
	 * slot; capacity is checked in ascending order, SD first. */
	for (lun = 0; lun <= max_lun; lun++) {
		int r;

		if (lun == 0) {
			m = base;
		} else {
			int slot = -1;

			for (i = 0; i < USB_MSC_MAX; i++)
				if (!msc[i].present && (int)i != first) {
					slot = (int)i;
					break;
				}
			if (slot < 0)
				break;
			m = &msc[(unsigned int)slot];
			msc_copy_pipe(m, base, lun);
		}

		/* A slot that has just been powered can take seconds to answer
		 * its first INQUIRY; do not cancel the data stage early. */
		m->timeout_ms = MSC_FIRST_READ_MS;
		r = probe_lun(m, inquiry, &sectors);
		if (r == 1) {
			msc_set_model(m, inquiry);
			m->sectors = sectors;
			m->timeout_ms = MSC_TIMEOUT_MS;
			m->first_read = 1;
			m->first_write = 1;
			m->present = 1;
			found++;
			serial_puts(SERIAL_COM1, "usbmsc: ");
			serial_puts(SERIAL_COM1, m->model);
			serial_puts(SERIAL_COM1, " ");
			serial_putdec(SERIAL_COM1, sectors);
			serial_puts(SERIAL_COM1, " sectors on ");
			serial_puts(SERIAL_COM1, usb_hcd_name_ctrl(ctrl));
			serial_puts(SERIAL_COM1, " ctrl ");
			serial_putdec(SERIAL_COM1, ctrl);
			serial_puts(SERIAL_COM1, " addr ");
			serial_putdec(SERIAL_COM1, addr);
			serial_puts(SERIAL_COM1, " lun ");
			serial_putdec(SERIAL_COM1, lun);
			serial_puts(SERIAL_COM1, "\n");
		} else if (r == -1) {
			/* The transport failed: the reader is wedged.  Sending
			 * more commands would only time out again. */
			serial_puts(SERIAL_COM1, "usbmsc: lun ");
			serial_putdec(SERIAL_COM1, lun);
			serial_puts(SERIAL_COM1, " transport failed at stage ");
			serial_putdec(SERIAL_COM1, m->last_stage);
			serial_puts(SERIAL_COM1, "\n");
			break;
		} else {
			serial_puts(SERIAL_COM1, "usbmsc: lun ");
			serial_putdec(SERIAL_COM1, lun);
			serial_puts(SERIAL_COM1, " no medium (");
			serial_putdec(SERIAL_COM1, m->sense_key);
			serial_putc(SERIAL_COM1, '/');
			serial_putdec(SERIAL_COM1, m->sense_asc);
			serial_puts(SERIAL_COM1, ")\n");
		}
		/* r == 0: LUN exists but has no medium; try the next slot. */
	}
	return found ? 1 : 0;
}

void usbmsc_register(void)
{
	unsigned int i;

	if (!msc) {
		unsigned char *p = (unsigned char *)mm_alloc_page();

		if (!p)
			return;
		for (i = 0; i < 4096; i++)
			p[i] = 0;
		msc = (struct usb_msc *)p;
		msc_names = (char (*)[6])(p +
					 sizeof(struct usb_msc) * USB_MSC_MAX);
	}
	for (i = 0; i < USB_MSC_MAX; i++) {
		msc_names[i][0] = 'u';
		msc_names[i][1] = 's';
		msc_names[i][2] = 'b';
		msc_names[i][3] = (char)('0' + i);
		msc_names[i][4] = '\0';
	}
	usb_register_device_probe(device_probe);
}

/* A full bus scan re-enumerates every device.  device_probe() only runs for
 * devices that are present, so a machine whose last mass-storage device was
 * unplugged would otherwise never clear its slot; do it here, before the
 * probes fill the table again. */
void usbmsc_scan_begin(void)
{
	unsigned int i;

	if (!msc)
		return;
	for (i = 0; i < USB_MSC_MAX; i++)
		msc[i].present = 0;
	msc_last_unit = -1;
	msc_generation = usb_generation();
}

void usbmsc_blk_scan(void)
{
	unsigned int i;

	if (!msc)
		return;

	/* A storage rescan does not re-enumerate the USB bus.  A root-port
	 * device can still be checked directly: after an unplug its slot must
	 * not reappear in the block registry.  A device behind a hub waits
	 * for the next full usb_scan (usbmsc_scan_begin clears all slots). */
	for (i = 0; i < USB_MSC_MAX; i++) {
		if (!msc[i].present || msc[i].port == 0xFFu)
			continue;
		if (!usb_port_connected(msc[i].ctrl, msc[i].port)) {
			msc[i].present = 0;
			if (msc_last_unit == (int)i)
				msc_last_unit = -1;
		}
	}

	for (i = 0; i < USB_MSC_MAX; i++) {
		blk_dev_t *d;
		unsigned int j;

		if (!msc[i].present || blk_dev_count >= BLKDEV_MAX)
			continue;
		d = &blk_devs[blk_dev_count++];
		d->name = msc_names[i];
		d->kind = BLK_USB;
		d->bus = 0;
		d->unit = i;
		d->present = 1;
		d->total_sectors = msc[i].sectors;
		for (j = 0; j < sizeof(d->model) - 1 && msc[i].model[j]; j++)
			d->model[j] = msc[i].model[j];
		d->model[j] = '\0';
	}
}

static int msc_get(unsigned int unit, struct usb_msc **out)
{
	if (!msc || unit >= USB_MSC_MAX || !msc[unit].present)
		return -1;
	*out = &msc[unit];
	return 0;
}

static int msc_read_claimed(unsigned int unit, unsigned int lba, void *buf,
			    unsigned int count)
{
	struct usb_msc *m;
	unsigned char *p = (unsigned char *)buf;

	if (msc_get(unit, &m) != 0)
		return -1;
	if (lba > m->sectors || count > m->sectors - lba)
		return -1;
	msc_switch_guard(unit, m);
	while (count) {
		unsigned int n = count > MSC_CHUNK_SECTORS ? MSC_CHUNK_SECTORS : count;
		int r = msc_read10_retry(m, lba, n, p);

		if (r != 0) {
			/* A device that rejects the large READ(10) with a
			 * SCSI status (an illegal range, for example) may
			 * accept the same range one sector at a time; this
			 * also narrows a real medium error to one LBA.  A
			 * transport timeout (the pipe or controller is dead)
			 * is not narrowed: that would just multiply the
			 * multi-second deadlines. */
			if (r == -2 && n > 1) {
				unsigned int i;

				io_putstr("usbmsc: lba ");
				io_puthex(lba);
				io_putstr(" retrying 1-sector reads\n");
				for (i = 0; i < n; i++)
					if (msc_read10_retry(m, lba + i, 1,
							     p + i * 512u) != 0) {
						m->failed = 1;
						return -1;
					}
			} else {
				m->failed = 1;
				return -1;
			}
		}
		lba += n;
		p += n * 512u;
		count -= n;
	}
	m->failed = 0;
	return 0;
}

static int msc_write_claimed(unsigned int unit, unsigned int lba,
			     const void *buf, unsigned int count)
{
	struct usb_msc *m;
	const unsigned char *p = (const unsigned char *)buf;

	if (msc_get(unit, &m) != 0)
		return -1;
	if (lba > m->sectors || count > m->sectors - lba)
		return -1;
	msc_switch_guard(unit, m);
	if (m->first_write) {
		/* No write since enumeration: force both endpoint toggles to
		 * DATA0 before the first WRITE(10).  A read-only boot probe
		 * can leave the device at a parity the shared HCD endpoint
		 * state no longer carries, and a discarded data stage then
		 * costs a full CSW timeout before the recovery even starts. */
		m->first_write = 0;
		msc_reset(m);
	}
	while (count) {
		unsigned int n = count > MSC_CHUNK_SECTORS ? MSC_CHUNK_SECTORS : count;
		int r = msc_write10_retry(m, lba, n, p);

		if (r != 0) {
			/* A bridge that refuses the large WRITE(10) with a
			 * SCSI status may still accept single sectors; a
			 * transport timeout is not retried this way (it would
			 * just multiply the multi-second deadlines). */
			if (r == -2 && n > 1 && m->sense_key != 0x07) {
				unsigned int i;

				io_putstr("usbmsc: lba ");
				io_puthex(lba);
				io_putstr(" retrying 1-sector writes\n");
				for (i = 0; i < n; i++)
					if (msc_write10_retry(m, lba + i, 1,
							      p + i * 512u) != 0) {
						m->failed = 1;
						return -1;
					}
			} else {
				m->failed = 1;
				return -1;
			}
		}
		lba += n;
		p += n * 512u;
		count -= n;
	}
	m->failed = 0;
	return 0;
}

/* A stick that does not implement SYNCHRONIZE CACHE answers with ILLEGAL
 * REQUEST / invalid operation code.  Its writes are complete as far as the
 * command set is concerned, so a format should not report a failure. */
static int msc_flush_unsupported(struct usb_msc *m)
{
	if (m->sense_key != 0x05)
		return 0;
	if (m->sense_asc != 0x20 && m->sense_asc != 0x24)
		return 0;
	io_putstr("usbmsc: SYNCHRONIZE CACHE not supported\n");
	return 1;
}

static int msc_flush_claimed(unsigned int unit)
{
	struct usb_msc *m;
	unsigned int t0, status, stage, residue;
	int r;

	if (msc_get(unit, &m) != 0)
		return -1;
	msc_switch_guard(unit, m);
	t0 = get_ticks_ms();
	r = msc_sync_cache(m);
	if (r == 0)
		return 0;
	status = m->last_status;
	stage = m->last_stage;
	residue = m->last_residue;
	if (r == -2) {
		/* The device answered with a SCSI status.  Do not reset and
		 * repeat a command it rejected; an unsupported flush is not a
		 * format failure. */
		msc_sense(m);
		if (msc_flush_unsupported(m))
			return 0;
	} else if (get_ticks_ms() - t0 < MSC_FLUSH_MS / 2) {
		/* A quick transport error is worth one retry; a command that
		 * used its whole deadline is not. */
		msc_reset(m);
		r = msc_sync_cache(m);
		if (r == 0)
			return 0;
		status = m->last_status;
		stage = m->last_stage;
		residue = m->last_residue;
		if (r == -2) {
			msc_sense(m);
			if (msc_flush_unsupported(m))
				return 0;
		}
	}
	msc_fail_log(m, "flush", 0, 0, status, stage, residue);
	return -1;
}

/* The block-layer entry points claim the bus for the whole command, so the
 * storage rescan may sleep in the HCD wait loops (dropping the BKL) while
 * no other context can start a transfer on the same controller.  A short
 * foreign transfer (a NIC frame) is waited for; a scan that keeps the bus
 * longer makes the command fail with a named reason. */
static int msc_claim(unsigned int unit)
{
	if (usb_bus_claim_wait(500) == 0)
		return 0;
	io_putstr("usbmsc: ");
	io_putstr(msc && unit < USB_MSC_MAX ? msc_names[unit] : "usb?");
	io_putstr(": USB bus busy\n");
	return -1;
}

int usbmsc_read(unsigned int unit, unsigned int lba, void *buf,
		unsigned int count)
{
	int r;

	if (msc_claim(unit) != 0)
		return -1;
	r = msc_read_claimed(unit, lba, buf, count);
	usb_bus_release();
	return r;
}

int usbmsc_write(unsigned int unit, unsigned int lba, const void *buf,
		 unsigned int count)
{
	int r;

	if (msc_claim(unit) != 0)
		return -1;
	r = msc_write_claimed(unit, lba, buf, count);
	usb_bus_release();
	return r;
}

int usbmsc_flush(unsigned int unit)
{
	int r;

	if (msc_claim(unit) != 0)
		return -1;
	r = msc_flush_claimed(unit);
	usb_bus_release();
	return r;
}
