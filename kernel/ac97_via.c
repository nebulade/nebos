/* VIA VT8233/8235/8237 AC'97 audio: the southbridge's own "DXS" scatter-
 * gather playback channel (BAR0 + 0x00) and its AC'97 command register
 * (BAR0 + 0x80).  This is the EPIA's controller (1106:3059, rev 0x60) and it
 * is *not* the Intel NABM layout, so it lives in its own backend next to
 * ac97_ich.c.
 *
 * Bring-up follows Linux's via82xx: the AC link is enabled through PCI config
 * space (0x40/0x41) with VRA and PCM on, the primary codec must report ready,
 * and a table of {address, length|flags} pairs describes the ring.  The last
 * entry carries EOL and the stop index is set to 0xff, so the channel walks
 * the table forever.  Polled: no interrupts, the current index and remaining
 * byte count come from BAR0 + 0x0c. */

#include "audio.h"
#include "ac97.h"
#include "ac97_via.h"
#include "io.h"
#include "mm.h"
#include "pci.h"
#include "serial.h"
#include "timer.h"

/* DXS playback channel registers (BAR0 + 0x00). */
#define VIA_STATUS      0x00
#define VIA_CONTROL     0x01
#define VIA_VOL_L       0x02
#define VIA_VOL_R       0x03
#define VIA_TABLE       0x04   /* dword */
#define VIA_STOP_IDX    0x08   /* dword: stop index | type | rate */
#define VIA_CURR_COUNT  0x0c   /* dword: index << 24 | remaining bytes */

/* Channel control bits. */
#define VIA_CTRL_START      0x80
#define VIA_CTRL_TERMINATE  0x40
#define VIA_CTRL_AUTOSTART  0x20
#define VIA_CTRL_PAUSE      0x08
#define VIA_CTRL_RESET      0x01

/* Channel status bits. */
#define VIA_STAT_ACTIVE     0x80
#define VIA_STAT_EOL        0x02
#define VIA_STAT_FLAG       0x01

/* The control value Linux uses for playback: EOL/FLAG interrupt enables and
 * autostart at EOL, plus the start bit. */
#define VIA_CTRL_INT (VIA_CTRL_AUTOSTART | 0x02 | 0x01)

/* STOP_IDX: 16-bit stereo, 20-bit rate, stop index never reached.  The
 * rate field is 20 bits: 0x100000 (48 kHz) does not fit, so 48 kHz and above
 * use the maximum (Linux's via82xx does the same) and must not be confused
 * with the stereo bit at 20. */
#define VIA_TYPE_16BIT      0x00200000u
#define VIA_TYPE_STEREO     0x00100000u
#define VIA_RATE_MAX        0x000FFFFFu

/* Table entry flags. */
#define VIA_TBL_FLAG        0x40000000u
#define VIA_TBL_EOL         0x80000000u

/* AC'97 command register at BAR0 + 0x80. */
#define VIA_AC97            0x80
#define VIA_AC97_PRIMARY_VALID  0x02000000u
#define VIA_AC97_BUSY       0x01000000u
#define VIA_AC97_READ       0x00800000u
#define VIA_AC97_CMD_SHIFT  16

/* PCI config space (VIA ACLink control/status). */
#define VIA_CFG_ACLINK_STAT 0x40
#define VIA_CFG_ACLINK_CTRL 0x41
#define VIA_ACLINK_C00_READY    0x01
#define VIA_ALINK_CTRL_ENABLE   0x80
#define VIA_ALINK_CTRL_RESET    0x40
#define VIA_ALINK_CTRL_SYNC     0x20
#define VIA_ALINK_CTRL_VRA      0x08
#define VIA_ALINK_CTRL_PCM      0x04
#define VIA_ALINK_CTRL_INIT (VIA_ALINK_CTRL_ENABLE | VIA_ALINK_CTRL_RESET | \
			     VIA_ALINK_CTRL_PCM | VIA_ALINK_CTRL_VRA)

static unsigned short base;
static unsigned int rev;
static int inited, present;
static unsigned int bus_no, dev_no, func_no;
static unsigned int table_phys;
static unsigned int ring_phys;
static unsigned int last_pos;
static unsigned int cur_rate = 48000;
static int running;
static struct ac97_bus codec;

/* ---- codec access through the VIA command register ---- */

static void via_delay_us(unsigned int us)
{
	unsigned int i;

	for (i = 0; i < us * 2; i++)
		(void)port_inb(0x80);
}

static unsigned int ac97_xread(void)
{
	return port_inl((unsigned short)(base + VIA_AC97));
}

static int ac97_wait_idle(void)
{
	unsigned int t = 2000;

	while (t--) {
		if (!(ac97_xread() & VIA_AC97_BUSY))
			return 0;
		via_delay_us(1);
	}
	return -1;
}

static void ac97_xwrite(unsigned int val)
{
	(void)ac97_wait_idle();
	port_outl((unsigned short)(base + VIA_AC97), val);
	(void)ac97_wait_idle();
}

static unsigned short via_codec_read(unsigned char reg)
{
	unsigned int xval;
	unsigned int v;
	int tries = 0;

	xval = VIA_AC97_PRIMARY_VALID | VIA_AC97_READ |
	       (unsigned int)(reg & 0x7E) << VIA_AC97_CMD_SHIFT;
	for (;;) {
		unsigned int t = 1000;

		if (tries++ > 3)
			return 0xFFFF;
		ac97_xwrite(xval);
		via_delay_us(20);
		while (t--) {
			v = ac97_xread();
			if ((v & (VIA_AC97_BUSY | VIA_AC97_PRIMARY_VALID)) ==
			    VIA_AC97_PRIMARY_VALID)
				break;
			via_delay_us(1);
		}
		if (v & VIA_AC97_BUSY)
			continue;
		via_delay_us(25);
		return (unsigned short)(ac97_xread() & 0xFFFF);
	}
}

static void via_codec_write(unsigned char reg, unsigned short val)
{
	unsigned int xval;

	xval = ((unsigned int)(reg & 0x7E) << VIA_AC97_CMD_SHIFT) |
	       ((unsigned int)val & 0xFFFF);
	ac97_xwrite(xval);
}

/* ---- descriptor table ---- */

static void table_build(void)
{
	volatile unsigned int *t = (volatile unsigned int *)table_phys;
	unsigned int i;

	for (i = 0; i < AUDIO_PERIODS; i++) {
		t[i * 2 + 0] = ring_phys + i * AUDIO_PERIOD_BYTES;
		t[i * 2 + 1] = AUDIO_PERIOD_BYTES |
			       (i + 1 == AUDIO_PERIODS ? VIA_TBL_EOL
						       : VIA_TBL_FLAG);
	}
}

static unsigned int rate_bits(unsigned int hz)
{
	if (hz >= 48000)
		return VIA_RATE_MAX;
	return (0x100000u / 48000u) * hz +
	       ((0x100000u % 48000u) * hz) / 48000u;
}

static void write_stop_idx(void)
{
	port_outl((unsigned short)(base + VIA_STOP_IDX),
		  0xFF000000u | VIA_TYPE_16BIT | VIA_TYPE_STEREO |
		  rate_bits(cur_rate));
}

static void channel_reset(void)
{
	port_outb((unsigned short)(base + VIA_CONTROL),
		  VIA_CTRL_PAUSE | VIA_CTRL_TERMINATE | VIA_CTRL_RESET);
	(void)port_inb((unsigned short)(base + VIA_CONTROL));
	via_delay_us(50);
	port_outb((unsigned short)(base + VIA_CONTROL), 0x00);
	port_outb((unsigned short)(base + VIA_STATUS),
		  VIA_STAT_EOL | VIA_STAT_FLAG);
	/* DXS per-channel volume bytes: 0 = no attenuation (the AC'97 mixer
	 * is the volume control). */
	port_outb((unsigned short)(base + VIA_VOL_L), 0x00);
	port_outb((unsigned short)(base + VIA_VOL_R), 0x00);
	running = 0;
}

static int via_prepare(unsigned int phys)
{
	table_phys = mm_alloc_page();
	if (!table_phys)
		return -1;
	ring_phys = phys;
	table_build();
	port_outl((unsigned short)(base + VIA_TABLE), table_phys);
	via_delay_us(20);
	write_stop_idx();
	channel_reset();
	return 0;
}

static int via_start(unsigned int periods)
{
	(void)periods;   /* the table walks itself; the pump stops starvation */

	last_pos = 0;
	port_outl((unsigned short)(base + VIA_TABLE), table_phys);
	via_delay_us(20);
	write_stop_idx();
	port_outb((unsigned short)(base + VIA_CONTROL),
		  VIA_CTRL_INT | VIA_CTRL_START);
	via_delay_us(1000);
	running = 1;
	if (!(port_inb((unsigned short)(base + VIA_STATUS)) & VIA_STAT_ACTIVE)) {
		io_putstr("ac97-via: channel did not start (st 0x");
		io_puthex(port_inb((unsigned short)(base + VIA_STATUS)));
		io_putstr(" ct 0x");
		io_puthex(port_inb((unsigned short)(base + VIA_CONTROL)));
		io_putstr(" cur 0x");
		io_puthex(port_inl((unsigned short)(base + VIA_CURR_COUNT)));
		io_putstr(")\n");
		running = 0;
		return -1;
	}
	return 0;
}

static void via_stop(void)
{
	channel_reset();
}

static int via_halted(void)
{
	/* The DXS walks its whole table (stop index 0xff) and keeps reading
	 * the ring, so it never reports a clean halt. */
	return 0;
}

static unsigned int via_pos(void)
{
	unsigned int v, idx, count, used;

	if (!running)
		return last_pos;

	v = port_inl((unsigned short)(base + VIA_CURR_COUNT));
	idx = (v >> 24) & 0xFF;
	count = v & 0xFFFFFF;
	if (idx >= AUDIO_PERIODS)
		idx = 0;
	if (count == 0 || count > AUDIO_PERIOD_BYTES)
		used = AUDIO_PERIOD_BYTES;
	else
		used = AUDIO_PERIOD_BYTES - count;
	last_pos = (idx * AUDIO_PERIOD_BYTES + used) % AUDIO_RING_BYTES;
	return last_pos;
}

static int via_set_rate(unsigned int hz)
{
	/* Keep the codec at its native 48 kHz and let the DXS sample-rate
	 * converter produce the stream's rate; the rate field in STOP_IDX is
	 * that source rate.  Linux's via82xx does the same on VIA-branded
	 * boards (`VIA_DXS_SRC` in check_dxs_list) and avoids programming the
	 * codec's VRA: on the EPIA a 44.1 kHz VRA setting produced audibly
	 * distorted output, while the DXS SRC path is clean.  A codec without
	 * VRA is at 48 kHz anyway, so the write is harmless there. */
	(void)ac97_codec_set_rate(&codec, 48000);
	cur_rate = hz;
	write_stop_idx();
	return (int)hz;
}

static void via_volume(unsigned int pct)
{
	ac97_codec_volume(&codec, pct);
}

static void via_dump(void)
{
	io_putstr("ac97-via: base 0x");
	io_puthex(base);
	io_putstr(" rev 0x");
	io_puthex(rev);
	io_putstr(" subsys 0x");
	io_puthex(pci_cfg_read32(bus_no, dev_no, func_no, 0x2C));
	io_putstr(" status 0x");
	io_puthex(port_inb((unsigned short)(base + VIA_STATUS)));
	io_putstr(" ctrl 0x");
	io_puthex(port_inb((unsigned short)(base + VIA_CONTROL)));
	io_putstr("\nac97-via: table 0x");
	io_puthex(port_inl((unsigned short)(base + VIA_TABLE)));
	io_putstr(" stop_idx 0x");
	io_puthex(port_inl((unsigned short)(base + VIA_STOP_IDX)));
	io_putstr(" cur 0x");
	io_puthex(port_inl((unsigned short)(base + VIA_CURR_COUNT)));
	io_putstr(" ac97 0x");
	io_puthex(ac97_xread());
	io_putstr("\n");
	io_putstr("ac97-via: codec vendor 0x");
	io_puthex(via_codec_read(0x7c));
	io_putstr(":0x");
	io_puthex(via_codec_read(0x7e));
	io_putstr(" ext 0x");
	io_puthex(via_codec_read(0x28));
	io_putstr(" ctrl 0x");
	io_puthex(via_codec_read(0x2a));
	io_putstr(" rate 0x");
	io_puthex(via_codec_read(0x2c));
	io_putstr(" master 0x");
	io_puthex(via_codec_read(0x02));
	io_putstr(" pcm 0x");
	io_puthex(via_codec_read(0x18));
	io_putstr("\n");
}

/* ---- probe ---- */

static int via_pci_probe(void)
{
	unsigned int bus, dev, func;

	for (bus = 0; bus < 256; bus++) {
		for (dev = 0; dev < 32; dev++) {
			unsigned int id = pci_cfg_read32(bus, dev, 0, 0x00);
			unsigned int nfunc, htype;

			if (id == 0xFFFFFFFFu || id == 0)
				continue;
			if ((id & 0xFFFFu) != 0x1106u)
				continue;
			htype = (pci_cfg_read32(bus, dev, 0, 0x0C) >> 16) & 0xFFu;
			nfunc = (htype & 0x80u) ? 8u : 1u;
			for (func = 0; func < nfunc; func++) {
				unsigned int idf = pci_cfg_read32(bus, dev, func, 0x00);
				unsigned int devid, cmd, bar;

				if ((idf & 0xFFFFu) != 0x1106u)
					continue;
				devid = (idf >> 16) & 0xFFFFu;
				/* 0x3059 = VT8233/8235/8237 AC'97.  The
				 * 686A/B (0x3058) has an older DXS layout and
				 * is not claimed. */
				if (devid != 0x3059u)
					continue;

				cmd = pci_cfg_read32(bus, dev, func, 0x04);
				pci_cfg_write32(bus, dev, func, 0x04, cmd | 0x0005u);
				bar = pci_cfg_read32(bus, dev, func, 0x10);
				if (!(bar & 1u) || (bar & 0xFFFCu) == 0)
					continue;
				base = (unsigned short)(bar & 0xFFFCu);
				rev = pci_cfg_read32(bus, dev, func, 0x08) & 0xFFu;
				bus_no = bus;
				dev_no = dev;
				func_no = func;
				return 0;
			}
		}
	}
	return -1;
}

/* Award BIOS bug workaround from via82xx: DXS does not apply VRA properly
 * while the MC97 (modem) function is disabled; setting bit 6 of its config
 * byte 0x44 fixes it on boards that have one. */
static void mc97_quirk(void)
{
	unsigned int bus, dev, func;

	for (bus = 0; bus < 256; bus++) {
		for (dev = 0; dev < 32; dev++) {
			for (func = 0; func < 8; func++) {
				unsigned int idf = pci_cfg_read32(bus, dev, func, 0x00);
				unsigned char v;

				if ((idf & 0xFFFFu) != 0x1106u ||
				    ((idf >> 16) & 0xFFFFu) != 0x3068u)
					continue;
				v = pci_cfg_read8(bus, dev, func, 0x44);
				pci_cfg_write8(bus, dev, func, 0x44,
					       (unsigned char)(v | 0x40));
				return;
			}
		}
	}
}

static void link_init(void)
{
	unsigned char pval;

	/* Reset the link even when the firmware left the codec ready: the SGD
	 * engine is only reliably usable after a fresh AC-link reset. */
	pci_cfg_write8(bus_no, dev_no, func_no, VIA_CFG_ACLINK_CTRL,
		       VIA_ALINK_CTRL_ENABLE | VIA_ALINK_CTRL_RESET |
		       VIA_ALINK_CTRL_SYNC);
	via_delay_us(100);
	pci_cfg_write8(bus_no, dev_no, func_no, VIA_CFG_ACLINK_CTRL, 0x00);
	via_delay_us(100);
	/* ACLink on, reset released, PCM out and VRA enabled. */
	pci_cfg_write8(bus_no, dev_no, func_no, VIA_CFG_ACLINK_CTRL,
		       VIA_ALINK_CTRL_INIT);
	via_delay_us(100);
	pval = pci_cfg_read8(bus_no, dev_no, func_no, VIA_CFG_ACLINK_CTRL);
	if ((pval & VIA_ALINK_CTRL_INIT) != VIA_ALINK_CTRL_INIT)
		pci_cfg_write8(bus_no, dev_no, func_no, VIA_CFG_ACLINK_CTRL,
			       VIA_ALINK_CTRL_INIT);
}

static int via_init(void)
{
	unsigned int t0;

	if (inited)
		return present ? 0 : -1;
	inited = 1;

	if (via_pci_probe() != 0) {
		serial_puts(SERIAL_COM1, "ac97-via: no VIA AC'97 controller\n");
		return -1;
	}

	serial_puts(SERIAL_COM1, "ac97-via: VT8233/35/37 base ");
	serial_puthex(SERIAL_COM1, base);
	serial_puts(SERIAL_COM1, " rev ");
	serial_puthex(SERIAL_COM1, rev);
	serial_puts(SERIAL_COM1, " ac97cr ");
	serial_puthex(SERIAL_COM1, pci_cfg_read8(bus_no, dev_no, func_no,
						 VIA_CFG_ACLINK_CTRL));
	serial_putc(SERIAL_COM1, '\n');

	link_init();
	mc97_quirk();

	/* Wait for the primary codec (the ACLink reset clears BUSY when the
	 * codec is up). */
	t0 = get_ticks_ms();
	while (ac97_xread() & VIA_AC97_BUSY) {
		if (get_ticks_ms() - t0 > 750) {
			serial_puts(SERIAL_COM1, "ac97-via: codec not ready\n");
			return -1;
		}
		via_delay_us(200);
	}

	codec.read = via_codec_read;
	codec.write = via_codec_write;
	ac97_codec_init(&codec, 48000);
	ac97_codec_print(&codec);
	channel_reset();

	present = 1;
	return 0;
}

static struct audio_dev via_dev = {
	.name = "via8233",
	.chip = "VT8233/8235/8237",
	.caps = AUDIO_CAP_PCM16,
	.init = via_init,
	.prepare = via_prepare,
	.set_rate = via_set_rate,
	.volume = via_volume,
	.start = via_start,
	.stop = via_stop,
	.limits = 0,
	.pos = via_pos,
	.halted = via_halted,
	.dump = via_dump,
};

struct audio_dev *ac97_via_dev(void)
{
	return &via_dev;
}
