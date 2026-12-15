/* Sound Blaster 16 and CT4170 (Vibra 16XV) ISA playback backend.
 *
 * The card is an ISA PnP device: the BIOS (with "PnP OS Installed" set to
 * No) assigns its base I/O, IRQ and two DMA channels, and the card is
 * already active by the time the kernel runs.  We discover the base port by
 * probing the DSP, read the BIOS-assigned resources from the card's ISA PnP
 * configuration registers (and cross-check the mixer's IRQ/DMA readback),
 * and drive the card through the mixer at base+4/5 and the DSP at base+6..0x0F.
 *
 * The CT4170 (Vibra 16XV) has no real 16-bit DMA channel: its DSP routes
 * 16-bit samples through the selected 8-bit 8237 DMA channel, two bytes per
 * 16-bit sample (BLASTER's D1/H1 mode).  We therefore program that low 8237
 * channel with a byte count and the DSP with a word count.  A normal SB16's
 * high DMA channel (5-7) is handled too, so the backend also works under
 * QEMU.  The card's IRQ line stays masked; the DSP's 16-bit IRQ latch is
 * acknowledged by reading its ack port as the auto-init buffer wraps.
 *
 * Like the AC'97 backends, playback is polled: an auto-initialized DMA
 * buffer is continuously cycled by the card, pcm_poll() watches the 8237's
 * current address for progress, and refills the bounce buffer from the PCM
 * ring behind the playback position.  The card's IRQ line is left masked at
 * the PIC and its 16-bit IRQ latch is acknowledged on each wrap. */

#include "audio.h"
#include "io.h"
#include "mm.h"
#include "pci.h"
#include "sb16.h"
#include "serial.h"
#include "timer.h"

#define SB_BOUNCE_BYTES   32768u   /* 8 PCM periods; must be power of two */
#define SB_BOUNCE_PAGES   (SB_BOUNCE_BYTES / 4096u)

#define SB_DSP_RESET      0x06
#define SB_DSP_READ       0x0A
#define SB_DSP_WRITE      0x0C
#define SB_DSP_RSTAT      0x0E    /* data available / 8-bit IRQ acknowledge */
#define SB_DSP_RACK16     0x0F    /* 16-bit IRQ acknowledge */

#define SB_MIXER          0x04
#define SB_MIXER_DATA     0x05

#define SB_DSP_GETVER     0xE1
#define SB_DSP_RATE_OUT   0x41
#define SB_DSP_SPEAKER_ON 0xD1
#define SB_DSP_DMA16_HALT 0xD5
#define SB_DSP_DMA16_AUTO 0xB6
#define SB_DSP_DMA16_EXIT 0xD9
#define SB_FMT_S16_STEREO 0x30

static const unsigned short sb_ports[] = {
	0x220, 0x240, 0x260, 0x280, 0x2A0, 0x2C0, 0x2E0,
};

static unsigned char pnp_csn;

static unsigned short base;
static unsigned int dsp_major, dsp_minor;
static unsigned int irq_line = 0xFF, dma8_chan = 0xFF, dma16_chan = 0xFF;
static unsigned int dma_is_high;   /* 16-bit channel on the slave 8237 */
static int present, inited;

static unsigned int ring_phys;
static unsigned int bounce_phys;
static unsigned char *bounce;
static unsigned int base_addr_reg;  /* base offset (bytes or words) */
static unsigned int cur_rate = 44100;

static int running;
static unsigned int last_pos;
static unsigned int consumed;       /* bytes consumed since start */
static unsigned int copied;         /* bytes copied from the PCM ring */
static unsigned int last_dma_off;   /* last observed offset in the bounce */

static void delay_loops(unsigned int n)
{
	while (n--)
		(void)port_inb(0x80);
}

/* ---- mixer and DSP access ---- */

static void mixer_write(unsigned char reg, unsigned char val)
{
	port_outb((unsigned short)(base + SB_MIXER), reg);
	delay_loops(20);
	port_outb((unsigned short)(base + SB_MIXER_DATA), val);
	delay_loops(20);
}

static unsigned char mixer_read(unsigned char reg)
{
	unsigned char v;

	port_outb((unsigned short)(base + SB_MIXER), reg);
	delay_loops(20);
	v = port_inb((unsigned short)(base + SB_MIXER_DATA));
	delay_loops(20);
	return v;
}

static int dsp_write(unsigned char val)
{
	unsigned int i;
	unsigned int st = 0;

	for (i = 0; i < 20000; i++) {
		st = port_inb((unsigned short)(base + SB_DSP_WRITE));
		if (!(st & 0x80)) {
			port_outb((unsigned short)(base + SB_DSP_WRITE), val);
			return 0;
		}
	}
	serial_puts(SERIAL_COM1, "sb16: dsp write timeout val 0x");
	serial_puthex(SERIAL_COM1, val);
	serial_puts(SERIAL_COM1, " st 0x");
	serial_puthex(SERIAL_COM1, st);
	serial_putc(SERIAL_COM1, '\n');
	return -1;
}

static int dsp_read_byte(unsigned char *out)
{
	unsigned int i;

	for (i = 0; i < 40000; i++) {
		if (port_inb((unsigned short)(base + SB_DSP_RSTAT)) & 0x80) {
			*out = port_inb((unsigned short)(base + SB_DSP_READ));
			return 0;
		}
	}
	return -1;
}

static int dsp_reset(void)
{
	unsigned char c;
	unsigned int i;

	port_outb((unsigned short)(base + SB_DSP_RESET), 1);
	delay_loops(10);
	port_outb((unsigned short)(base + SB_DSP_RESET), 0);
	delay_loops(30);
	for (i = 0; i < 40000; i++) {
		if (port_inb((unsigned short)(base + SB_DSP_RSTAT)) & 0x80) {
			c = port_inb((unsigned short)(base + SB_DSP_READ));
			return c == 0xAA ? 0 : -1;
		}
	}
	return -1;
}

/* ---- ISA PnP resource readback ----
 *
 * The PhoenixBIOS PnP allocator leaves the card active with CSNs assigned.
 * We only read the already-programmed configuration: put the card in the
 * config key state, select a CSN and logical device 0 (the audio function),
 * and read the activate/port/IRQ/DMA registers.  No resource is written, so
 * the card stays exactly as the BIOS configured it. */

#define PNP_ADDR   0x279
#define PNP_WRITE  0xA79
#define PNP_RDP    0x213   /* safe read-data port (also Linux's default) */

static void pnp_waddr(unsigned char v)
{
	port_outb(PNP_ADDR, v);
	delay_loops(8);
}

static void pnp_wdata(unsigned char v)
{
	port_outb(PNP_WRITE, v);
}

static void pnp_write(unsigned char idx, unsigned char val)
{
	pnp_waddr(idx);
	pnp_wdata(val);
}

static unsigned char pnp_read(unsigned char idx)
{
	pnp_waddr(idx);
	return port_inb(PNP_RDP);
}

static void pnp_key(void)
{
	unsigned char code = 0x6A, msb;
	int i;

	delay_loops(200);
	pnp_waddr(0x00);
	pnp_waddr(0x00);
	pnp_waddr(code);
	for (i = 1; i < 32; i++) {
		msb = (unsigned char)(((code & 0x01) ^ ((code & 0x02) >> 1)) << 7);
		code = (unsigned char)((code >> 1) | msb);
		pnp_waddr(code);
	}
}

struct pnp_sb {
	int ok;
	unsigned char csn;
	unsigned char active;
	unsigned short port0, port1, port2;
	unsigned char irq;
	unsigned char dma0, dma1;
};

static void pnp_read_sb(int csn, int logdev, struct pnp_sb *out)
{
	unsigned char a, p0h, p0l;

	out->ok = 0;
	out->csn = (unsigned char)csn;
	pnp_write(0x03, (unsigned char)csn);  /* wake card by CSN */
	delay_loops(20);
	pnp_write(0x07, (unsigned char)logdev);
	delay_loops(20);
	a = pnp_read(0x30);
	p0h = pnp_read(0x60);
	p0l = pnp_read(0x61);
	out->active = a;
	out->port0 = (unsigned short)((p0h << 8) | p0l);
	out->port1 = (unsigned short)((pnp_read(0x62) << 8) | pnp_read(0x63));
	out->port2 = (unsigned short)((pnp_read(0x64) << 8) | pnp_read(0x65));
	out->irq = pnp_read(0x70);
	out->dma0 = pnp_read(0x74);
	out->dma1 = pnp_read(0x75);
	if (a == 0 || a == 1)
		out->ok = 1;
}

static int pnp_find(unsigned short want_port, struct pnp_sb *found)
{
	int csn;

	pnp_csn = 0;
	pnp_key();
	pnp_write(0x00, (unsigned char)(PNP_RDP >> 2));
	delay_loops(20);
	for (csn = 1; csn <= 8; csn++) {
		struct pnp_sb s;

		pnp_read_sb(csn, 0, &s);
		if (s.ok && s.port0 == want_port) {
			*found = s;
			pnp_csn = (unsigned char)csn;
			pnp_write(0x02, 0x02);    /* return to wait-for-key */
			return 0;
		}
	}
	pnp_write(0x02, 0x02);
	return -1;
}

int sb16_pnp_logdev(unsigned int logdev, int activate,
		    struct sb16_pnp_dev *out)
{
	struct pnp_sb s;

	if (!pnp_csn || !out)
		return -1;
	pnp_key();
	pnp_write(0x00, (unsigned char)(PNP_RDP >> 2));
	delay_loops(20);
	pnp_read_sb(pnp_csn, (int)logdev, &s);
	if (!s.ok) {
		pnp_write(0x02, 0x02);
		out->csn = s.csn;
		out->active = s.active;
		out->port0 = s.port0;
		out->port1 = s.port1;
		out->port2 = s.port2;
		out->irq = s.irq;
		out->dma0 = s.dma0;
		out->dma1 = s.dma1;
		return -1;
	}
	if (activate && s.active != 1) {
		/* Select the logical device and give it its standard address
		 * if the resource registers were left empty, then activate. */
		pnp_write(0x03, pnp_csn);
		delay_loops(20);
		pnp_write(0x07, (unsigned char)logdev);
		delay_loops(20);
		if (s.port0 < 0x200 || s.port0 > 0x2E0 ||
		    (s.port0 & 0x1F) != 0) {
			pnp_write(0x60, 0x02);
			pnp_write(0x61, 0x00);
			delay_loops(20);
		}
		pnp_write(0x30, 1);
		delay_loops(200);
		pnp_read_sb(pnp_csn, (int)logdev, &s);
	}
	pnp_write(0x02, 0x02);
	if (!s.ok)
		return -1;
	out->csn = s.csn;
	out->active = s.active;
	out->port0 = s.port0;
	out->port1 = s.port1;
	out->port2 = s.port2;
	out->irq = s.irq;
	out->dma0 = s.dma0;
	out->dma1 = s.dma1;
	return 0;
}

/* ---- 8237 ISA DMA ---- */

static unsigned short dma_addr_port(unsigned int ch)
{
	if (ch < 4)
		return (unsigned short)(0x00 + ch * 2);
	return (unsigned short)(0xC0 + (ch - 4) * 2);
}

static unsigned short dma_count_port(unsigned int ch)
{
	if (ch < 4)
		return (unsigned short)(0x01 + ch * 2);
	return (unsigned short)(0xC2 + (ch - 4) * 2);
}

static unsigned short dma_page_port(unsigned int ch)
{
	switch (ch) {
	case 0: return 0x87;
	case 1: return 0x83;
	case 2: return 0x81;
	case 3: return 0x82;
	case 5: return 0x8B;
	case 6: return 0x89;
	case 7: return 0x8A;
	default: return 0;
	}
}

static unsigned short dma_mask_port(unsigned int ch)
{
	return (unsigned short)(ch < 4 ? 0x0A : 0xD4);
}

static unsigned short dma_mode_port(unsigned int ch)
{
	return (unsigned short)(ch < 4 ? 0x0B : 0xD6);
}

static unsigned short dma_ff_port(unsigned int ch)
{
	return (unsigned short)(ch < 4 ? 0x0C : 0xD8);
}

static unsigned short dma_chan_bits(unsigned int ch)
{
	return (unsigned short)(ch & 3);
}

static unsigned int dma_xfer_chan(void)
{
	return dma16_chan;
}

static void dma_mask(unsigned int ch)
{
	port_outb(dma_mask_port(ch),
		  (unsigned char)(0x04 | dma_chan_bits(ch)));
}

static void dma_unmask(unsigned int ch)
{
	port_outb(dma_mask_port(ch),
		  (unsigned char)dma_chan_bits(ch));
}

/* Program an auto-initialized playback transfer over `bytes` bytes. */
static void dma_program(unsigned int ch, unsigned int phys, unsigned int bytes)
{
	unsigned short a = dma_addr_port(ch);
	unsigned short c = dma_count_port(ch);
	unsigned short p = dma_page_port(ch);
	unsigned short ff = dma_ff_port(ch);
	unsigned char mode = (unsigned char)(0x58 | dma_chan_bits(ch));
	unsigned int addr, count;

	/* A 16-bit (slave-controller) channel counts words and shifts the
	 * address right by one.  A low channel used by the CT4170 for
	 * translated 16-bit data is an ordinary 8-bit channel: byte count. */
	if (dma_is_high) {
		addr = (phys >> 1) & 0xFFFF;
		count = (bytes >> 1) - 1;
	} else {
		addr = phys & 0xFFFF;
		count = bytes - 1;
	}
	base_addr_reg = addr;

	dma_mask(ch);
	port_outb(ff, 0x00);           /* clear byte-pointer flip-flop */
	port_outb(dma_mode_port(ch), 0x00 | mode);
	port_outb(p, (unsigned char)(phys >> 16));
	port_outb(a, (unsigned char)(addr & 0xFF));
	port_outb(a, (unsigned char)((addr >> 8) & 0xFF));
	port_outb(c, (unsigned char)(count & 0xFF));
	port_outb(c, (unsigned char)((count >> 8) & 0xFF));
	dma_unmask(ch);
}

static unsigned int dma_raw_addr(unsigned short a, unsigned short ff)
{
	unsigned int lo, hi;

	port_outb(ff, 0x00);
	lo = port_inb(a);
	hi = port_inb(a);
	return (hi << 8) | lo;
}

/* Current byte offset inside the bounce buffer (0..SB_BOUNCE_BYTES-1).
 *
 * The 8237 has no atomic 16-bit current-address read: while the DSP is
 * fetching at 44.1 kHz stereo the low byte changes between the two port
 * reads and a torn sample can look up to 256 bytes (or a full bounce
 * wrap) off.  sb_limits() uses this position to overwrite already-fetched
 * bounce bytes; a torn read makes it overwrite bytes the card has not
 * fetched yet and is heard as a skip/click.  Take two samples and accept
 * only a pair that advanced by at most a few DMA units (the card moves
 * less than one unit during the reads). */
static unsigned int dma_offset(void)
{
	unsigned int ch = dma_xfer_chan();
	unsigned short a = dma_addr_port(ch);
	unsigned short ff = dma_ff_port(ch);
	unsigned int prev, cur, off, i;

	prev = dma_raw_addr(a, ff);
	for (i = 0; i < 16; i++) {
		cur = dma_raw_addr(a, ff);
		off = (cur - base_addr_reg) & 0xFFFF;
		if (dma_is_high)
			off *= 2;
		if (((cur - prev) & 0xFFFF) <= 4 &&
		    off < SB_BOUNCE_BYTES)
			return off;
		prev = cur;
	}
	/* No stable pair (should not happen): keep the previous position
	 * rather than jumping the bounce copy pointer. */
	return last_dma_off;
}

/* ---- PCM ring and bounce buffer ---- */

static void copy_chunk(unsigned int total, unsigned int n)
{
	unsigned int src = total & (AUDIO_RING_BYTES - 1);
	unsigned int dst = total & (SB_BOUNCE_BYTES - 1);
	const unsigned char *s = (const unsigned char *)(ring_phys + src);
	unsigned char *d = bounce + dst;
	unsigned int i;

	for (i = 0; i < n; i++)
		d[i] = s[i];
}

static void fill_bounce_until(unsigned int limit)
{
	if (limit <= copied)
		return;
	while (copied < limit) {
		unsigned int n = limit - copied;
		unsigned int dst = copied & (SB_BOUNCE_BYTES - 1);
		unsigned int src = copied & (AUDIO_RING_BYTES - 1);

		if (n > SB_BOUNCE_BYTES - dst)
			n = SB_BOUNCE_BYTES - dst;
		if (n > AUDIO_RING_BYTES - src)
			n = AUDIO_RING_BYTES - src;
		copy_chunk(copied, n);
		copied += n;
	}
}

/* ---- volume, rate, DSP transfer ---- */

static void sb_volume(unsigned int pct)
{
	unsigned int level;
	unsigned char v;

	if (pct > 100)
		pct = 100;
	/* SB16 5-bit volume registers (2 dB steps, 31 = 0 dB), separate
	 * left/right: master 0x30/0x31, PCM 0x32/0x33. */
	level = (pct * 31u + 50u) / 100u;
	v = (unsigned char)(level << 3);
	mixer_write(0x30, v);
	mixer_write(0x31, v);
	mixer_write(0x32, v);
	mixer_write(0x33, v);
}

static int sb_set_rate(unsigned int hz)
{
	unsigned int r = hz;

	if (r < AUDIO_RATE_MIN)
		r = AUDIO_RATE_MIN;
	if (r > 44100)
		r = 44100;
	if (dsp_write(SB_DSP_RATE_OUT) != 0 ||
	    dsp_write((unsigned char)((r >> 8) & 0xFF)) != 0 ||
	    dsp_write((unsigned char)(r & 0xFF)) != 0)
		return -1;
	cur_rate = r;
	return (int)r;
}

static int sb_prepare(unsigned int phys)
{
	unsigned int p, tries;
	unsigned int failed[4];
	unsigned int nfailed = 0, i;

	ring_phys = phys;
	if (bounce) {
		last_pos = consumed = copied = 0;
		return 0;
	}
	for (tries = 0; tries < 4; tries++) {
		p = mm_alloc_pages(SB_BOUNCE_PAGES);
		if (!p)
			break;
		if (((p & 0xFFFFu) + SB_BOUNCE_BYTES) <= 0x10000u) {
			bounce_phys = p;
			break;
		}
		if (nfailed < 4)
			failed[nfailed++] = p;
		p = 0;
	}
	for (i = 0; i < nfailed; i++)
		mm_free_range(failed[i], SB_BOUNCE_BYTES);
	if (!p) {
		serial_puts(SERIAL_COM1, "sb16: no 64K-safe bounce buffer\n");
		return -1;
	}
	bounce = (unsigned char *)bounce_phys;
	last_pos = consumed = copied = 0;
	return 0;
}

static int sb_start(unsigned int periods)
{
	unsigned short count;

	(void)periods;
	if (!bounce || !ring_phys)
		return -1;

	/* The PCM core starts with at least PCM_START_PERIODS (8) periods =
	 * exactly one bounce buffer queued from ring offset 0. */
	copy_chunk(0, SB_BOUNCE_BYTES);
	consumed = 0;
	copied = SB_BOUNCE_BYTES;
	last_dma_off = 0;
	last_pos = 0;
	running = 1;

	if (sb_set_rate(cur_rate) < 0) {
		serial_puts(SERIAL_COM1, "sb16: start rate failed\n");
		running = 0;
		return -1;
	}
	dma_program(dma16_chan, bounce_phys, SB_BOUNCE_BYTES);
	if (dsp_write(SB_DSP_SPEAKER_ON) != 0 ||
	    dsp_write(SB_DSP_DMA16_AUTO) != 0 ||
	    dsp_write(SB_FMT_S16_STEREO) != 0) {
		serial_puts(SERIAL_COM1, "sb16: start dsp command failed\n");
		running = 0;
		return -1;
	}
	/* DSP length is the number of 16-bit words in the auto-init buffer
	 * minus one (stereo interleaved words). */
	count = (unsigned short)((SB_BOUNCE_BYTES / 2) - 1);
	if (dsp_write((unsigned char)(count & 0xFF)) != 0 ||
	    dsp_write((unsigned char)((count >> 8) & 0xFF)) != 0) {
		serial_puts(SERIAL_COM1, "sb16: start dsp length failed\n");
		running = 0;
		return -1;
	}
	if (dsp_write(0xD6) != 0) {
		serial_puts(SERIAL_COM1, "sb16: start dsp continue failed\n");
		running = 0;
		return -1;
	}
	return 0;
}

static void sb_stop(void)
{
	if (!running)
		return;
	dsp_write(SB_DSP_DMA16_HALT);
	dsp_write(SB_DSP_DMA16_EXIT);
	dma_mask(dma16_chan);
	/* Clear any pending interrupt latch. */
	(void)port_inb((unsigned short)(base + SB_DSP_RACK16));
	last_pos = consumed & (AUDIO_RING_BYTES - 1);
	running = 0;
}

static void sb_limits(unsigned int civ, unsigned int valid)
{
	unsigned int target;

	(void)civ;
	if (!running)
		return;
	/* `valid` is the number of complete 4 KB periods queued ahead of our
	 * current ring position.  Never let the copy pointer run a full
	 * bounce buffer ahead of playback (it would overwrite the bytes the
	 * card is about to fetch).  Keep a small guard behind the sampled
	 * DMA pointer so a poll racing the fetch cannot overwrite a byte the
	 * card is about to read. */
	target = consumed + valid * AUDIO_PERIOD_BYTES;
	if (target > consumed + SB_BOUNCE_BYTES - 256u)
		target = consumed + SB_BOUNCE_BYTES - 256u;
	fill_bounce_until(target);
}

static unsigned int sb_pos(void)
{
	unsigned int off, delta;

	if (!running)
		return last_pos;
	off = dma_offset();
	delta = (off - last_dma_off) & (SB_BOUNCE_BYTES - 1);
	if (off < last_dma_off) {
		/* auto-init wrapped: acknowledge the card's 16-bit IRQ */
		(void)port_inb((unsigned short)(base + SB_DSP_RACK16));
	}
	if (delta) {
		last_dma_off = off;
		consumed += delta;
	}
	last_pos = consumed & (AUDIO_RING_BYTES - 1);
	return last_pos;
}

static int sb_halted(void)
{
	return 0;
}

static void io_dec(unsigned int v)
{
	char b[12];
	int n = 0;

	if (!v) { io_putchar('0'); return; }
	while (v && n < (int)sizeof(b)) {
		b[n++] = (char)('0' + (v % 10));
		v /= 10;
	}
	while (n--)
		io_putchar(b[n]);
}

static void sb_dump(void)
{
	unsigned int off = dma_offset();

	io_putstr("sb16: base 0x");
	io_puthex(base);
	io_putstr(" dsp ");
	io_dec(dsp_major);
	io_putstr(".");
	io_dec(dsp_minor);
	io_putstr(" irq ");
	io_dec(irq_line);
	io_putstr(" dma8 ");
	io_dec(dma8_chan);
	io_putstr(" dma16 ");
	io_dec(dma16_chan);
	io_putstr(dma_is_high ? " (high)" : " (low/translated)");
	io_putstr("\n");
	io_putstr("sb16: mixer irq 0x");
	io_puthex(mixer_read(0x80));
	io_putstr(" dma 0x");
	io_puthex(mixer_read(0x81));
	io_putstr(" irqstat 0x");
	io_puthex(mixer_read(0x82));
	io_putstr(" dspff 0x");
	io_puthex(mixer_read(0xFF));
	io_putstr(" bounce 0x");
	io_puthex(bounce_phys);
	io_putstr(" dmaoff 0x");
	io_puthex(off);
	io_putstr(" consumed 0x");
	io_puthex(consumed);
	io_putstr(" copied 0x");
	io_puthex(copied);
	io_putstr(" rate ");
	io_dec(cur_rate);
	io_putstr("\n");
	io_putstr("sb16: dma status 0x");
	io_puthex(port_inb(0x08));
	io_putstr(" mask 0x");
	io_puthex(port_inb(0x0F));
	io_putstr(" cur 0x");
	io_puthex(off);
	io_putstr(" dsp_wstat 0x");
	io_puthex(port_inb((unsigned short)(base + SB_DSP_WRITE)));
	io_putstr(" dsp_rstat 0x");
	io_puthex(port_inb((unsigned short)(base + SB_DSP_RSTAT)));
	io_putstr("\n");
}

/* ---- probe ---- */

static int sb_probe_base(void)
{
	unsigned int i;

	for (i = 0; i < sizeof(sb_ports) / sizeof(sb_ports[0]); i++) {
		unsigned char c;
		unsigned int major, minor;

		base = sb_ports[i];
		if (dsp_reset() != 0)
			continue;
		if (dsp_write(SB_DSP_GETVER) != 0)
			continue;
		if (dsp_read_byte(&c) != 0)
			continue;
		major = c;
		if (dsp_read_byte(&c) != 0)
			continue;
		minor = c;
		if (major < 4) {
			serial_puts(SERIAL_COM1, "sb16: non-SB16 DSP at ");
			serial_puthex(SERIAL_COM1, base);
			serial_puts(SERIAL_COM1, " version ");
			serial_putdec(SERIAL_COM1, major);
			serial_putc(SERIAL_COM1, '.');
			serial_putdec(SERIAL_COM1, minor);
			serial_putc(SERIAL_COM1, '\n');
			continue;
		}
		dsp_major = major;
		dsp_minor = minor;
		return 0;
	}
	return -1;
}

static int sb_init(void)
{
	struct pnp_sb pnp;
	unsigned char m_irq, m_dma, m_reg81;
	if (inited)
		return present ? 0 : -1;
	inited = 1;

	if (sb_probe_base() != 0) {
		serial_puts(SERIAL_COM1, "sb16: no Sound Blaster DSP found\n");
		return -1;
	}

	m_irq = mixer_read(0x80);
	m_reg81 = mixer_read(0x81);
	m_dma = m_reg81;

	serial_puts(SERIAL_COM1, "sb16: DSP ");
	serial_putdec(SERIAL_COM1, dsp_major);
	serial_putc(SERIAL_COM1, '.');
	serial_putdec(SERIAL_COM1, dsp_minor);
	serial_puts(SERIAL_COM1, " at ");
	serial_puthex(SERIAL_COM1, base);
	serial_puts(SERIAL_COM1, " mixer irq ");
	serial_puthex(SERIAL_COM1, m_irq);
	serial_puts(SERIAL_COM1, " dma ");
	serial_puthex(SERIAL_COM1, m_dma);
	serial_puts(SERIAL_COM1, " ff ");
	serial_puthex(SERIAL_COM1, mixer_read(0xFF));
	serial_putc(SERIAL_COM1, '\n');

	irq_line = 0xFF;
	if (m_irq & 0x01) irq_line = 2;
	else if (m_irq & 0x02) irq_line = 5;
	else if (m_irq & 0x04) irq_line = 7;
	else if (m_irq & 0x08) irq_line = 10;

	dma8_chan = 0xFF;
	if (m_dma & 0x01) dma8_chan = 0;
	else if (m_dma & 0x02) dma8_chan = 1;
	else if (m_dma & 0x08) dma8_chan = 3;

	if (pnp_find(base, &pnp) == 0) {
		serial_puts(SERIAL_COM1, "sb16: pnp csn ");
		serial_putdec(SERIAL_COM1, pnp.csn);
		serial_puts(SERIAL_COM1, " active ");
		serial_putdec(SERIAL_COM1, pnp.active);
		serial_puts(SERIAL_COM1, " ports ");
		serial_puthex(SERIAL_COM1, pnp.port0);
		serial_putc(SERIAL_COM1, '/');
		serial_puthex(SERIAL_COM1, pnp.port1);
		serial_putc(SERIAL_COM1, '/');
		serial_puthex(SERIAL_COM1, pnp.port2);
		serial_puts(SERIAL_COM1, " irq ");
		serial_putdec(SERIAL_COM1, pnp.irq);
		serial_puts(SERIAL_COM1, " dma ");
		serial_putdec(SERIAL_COM1, pnp.dma0);
		serial_putc(SERIAL_COM1, '/');
		serial_putdec(SERIAL_COM1, pnp.dma1);
		serial_putc(SERIAL_COM1, '\n');
		if (pnp.irq == 2 || pnp.irq == 5 || pnp.irq == 7 || pnp.irq == 10)
			irq_line = pnp.irq;
		if (pnp.dma0 <= 3)
			dma8_chan = pnp.dma0;
		/* On the CT4170 the 16-bit DSP path uses the selected 8-bit
		 * DMA channel (D1/H1): the card asserts DRQ on the mixer's
		 * 8-bit channel, not on the PnP second low channel.  Only a
		 * real high channel (5-7) goes to the slave controller. */
		if (pnp.dma1 >= 5 && pnp.dma1 <= 7)
			dma16_chan = pnp.dma1;
	}

	if (dma16_chan == 0xFFu) {
		/* A normal SB16 advertises its 16-bit channel in the mixer
		 * DMA bits; without one (CT4170) the 16-bit DSP path uses
		 * the low 8-bit channel itself. */
		if (m_dma & 0x20) dma16_chan = 5;
		else if (m_dma & 0x40) dma16_chan = 6;
		else if (m_dma & 0x80) dma16_chan = 7;
		else if (dma8_chan <= 3) dma16_chan = dma8_chan;
		else dma16_chan = 1;
	}
	if (irq_line == 0xFF)
		irq_line = 5;
	if (dma8_chan == 0xFF)
		dma8_chan = 1;
	if (dma16_chan >= 4)
		dma_is_high = 1;
	else
		dma_is_high = 0;

	serial_puts(SERIAL_COM1, "sb16: using irq ");
	serial_putdec(SERIAL_COM1, irq_line);
	serial_puts(SERIAL_COM1, " dma8 ");
	serial_putdec(SERIAL_COM1, dma8_chan);
	serial_puts(SERIAL_COM1, " dma16 ");
	serial_putdec(SERIAL_COM1, dma16_chan);
	serial_puts(SERIAL_COM1, dma_is_high ? " (16-bit high DMA)" :
		    " (16-bit low/translated DMA)");
	serial_putc(SERIAL_COM1, '\n');
	/* Unmute and enable the DSP output stage. */
	sb_volume(80);
	dsp_write(SB_DSP_SPEAKER_ON);
	present = 1;
	return 0;
}

static struct audio_dev sb_dev = {
	.name = "sb16",
	.chip = "Sound Blaster 16 / Vibra 16XV",
	.caps = AUDIO_CAP_PCM16,
	.init = sb_init,
	.prepare = sb_prepare,
	.set_rate = sb_set_rate,
	.volume = sb_volume,
	.start = sb_start,
	.stop = sb_stop,
	.limits = sb_limits,
	.pos = sb_pos,
	.halted = sb_halted,
	.dump = sb_dump,
};

struct audio_dev *sb16_dev(void)
{
	return &sb_dev;
}
