/* Intel 82801 (ICH) AC'97 controller: PCM out through the bus-master
 * "PCM out" block (NABM BAR1 + 0x10) and the codec through the NAM I/O
 * window (BAR0).  QEMU's `-device AC97` is the same 82801AA, which is what
 * the headless audio test drives.
 *
 * Polled like everything else: the descriptor list runs from CIV to LVI and
 * halts at LVI, so pcm_poll() moves LVI ahead of the position every 2 ms
 * instead of taking the buffer-completion interrupt. */
#include "audio.h"
#include "ac97.h"
#include "ac97_ich.h"
#include "io.h"
#include "mm.h"
#include "pci.h"
#include "serial.h"
#include "timer.h"

/* NABM (bus master) blocks. */
#define ICH_PO          0x10   /* PCM out */
#define ICH_GLOB_CNT    0x2c
#define ICH_GLOB_STA    0x30
#define ICH_ACC_SEMA    0x34

/* Per-block register offsets. */
#define ICH_BDBAR       0x00
#define ICH_CIV         0x04
#define ICH_LVI         0x05
#define ICH_SR          0x06
#define ICH_PICB        0x08
#define ICH_PIV         0x0a
#define ICH_CR          0x0b

/* Status register bits. */
#define ICH_FIFOE       0x10
#define ICH_BCIS        0x08
#define ICH_LVBCI       0x04
#define ICH_CELV        0x02
#define ICH_DCH         0x01

/* Control register bits. */
#define ICH_IOCE        0x10
#define ICH_FEIE        0x08
#define ICH_LVBIE       0x04
#define ICH_RR          0x02
#define ICH_RPBM        0x01

/* Global control/status. */
#define ICH_GCNT_ACLINK 0x00000008
#define ICH_GCNT_COLD   0x00000002
#define ICH_GCNT_WARM   0x00000004
#define ICH_GCNT_CH246  0x00300000
#define ICH_GSTA_PCR    0x00000100
#define ICH_GSTA_CLEAR  0x0000c0a0  /* RCS | MCINT | POINT | PIINT */

#define ICH_BDL_IOC     0x80000000u

static unsigned short nam, nabm;
static unsigned int rev;
static int inited, present;

static unsigned int bdl_phys;
static unsigned int ring_phys;
static unsigned int last_pos;
static unsigned int cur_rate = 48000;
static int running;

static struct ac97_bus codec;

/* ---- codec access (NAM window + codec access semaphore) ---- */

static void nam_sema(void)
{
	unsigned int t = 1000;

	while ((port_inb((unsigned short)(nabm + ICH_ACC_SEMA)) & 1) && t--)
		(void)port_inb(0x80);
}

static unsigned short ich_codec_read(unsigned char reg)
{
	unsigned short v;

	nam_sema();
	v = port_inw((unsigned short)(nam + (reg & 0x7e)));
	(void)port_inw(nam);            /* release the semaphore */
	return v;
}

static void ich_codec_write(unsigned char reg, unsigned short val)
{
	nam_sema();
	port_outw((unsigned short)(nam + (reg & 0x7e)), val);
	(void)port_inw(nam);
}

static void nsleep(unsigned int ms)
{
	unsigned int t0 = get_ticks_ms();

	while (get_ticks_ms() - t0 < ms)
		(void)port_inb(0x80);
}

/* ---- descriptor list ---- */

static void bdl_build(void)
{
	volatile unsigned int *bdl = (volatile unsigned int *)bdl_phys;
	unsigned int i;

	for (i = 0; i < AUDIO_PERIODS; i++) {
		bdl[i * 2 + 0] = ring_phys + i * AUDIO_PERIOD_BYTES;
		/* Length in samples (16-bit words) plus interrupt-on-
		 * completion; we poll, but the bit is harmless. */
		bdl[i * 2 + 1] = (AUDIO_PERIOD_BYTES / 2) | ICH_BDL_IOC;
	}
}

static void ich_reset_channel(void)
{
	unsigned int t0;

	port_outb((unsigned short)(nabm + ICH_PO + ICH_CR), 0x00);
	t0 = get_ticks_ms();
	while (!(port_inb((unsigned short)(nabm + ICH_PO + ICH_SR)) & ICH_DCH) &&
	       get_ticks_ms() - t0 < 20)
		(void)port_inb(0x80);
	port_outb((unsigned short)(nabm + ICH_PO + ICH_CR), ICH_RR);
	port_outb((unsigned short)(nabm + ICH_PO + ICH_SR),
		  ICH_FIFOE | ICH_BCIS | ICH_LVBCI);
}

static int ich_prepare(unsigned int phys)
{
	bdl_phys = mm_alloc_page();
	if (!bdl_phys)
		return -1;
	ring_phys = phys;
	bdl_build();
	port_outl((unsigned short)(nabm + ICH_PO + ICH_BDBAR), bdl_phys);
	ich_reset_channel();
	port_outb((unsigned short)(nabm + ICH_PO + ICH_LVI), AUDIO_PERIODS - 1);
	port_outb((unsigned short)(nabm + ICH_PO + ICH_CIV), 0);
	return 0;
}

static int ich_start(unsigned int periods)
{
	if (!periods)
		return -1;
	if (periods > AUDIO_PERIODS)
		periods = AUDIO_PERIODS;
	running = 1;
	last_pos = 0;
	port_outl((unsigned short)(nabm + ICH_PO + ICH_BDBAR), bdl_phys);
	port_outb((unsigned short)(nabm + ICH_PO + ICH_LVI),
		  (unsigned char)(periods - 1));
	port_outb((unsigned short)(nabm + ICH_PO + ICH_CR),
		  ICH_IOCE | ICH_RPBM);
	serial_puts(SERIAL_COM1, "ich: start lvi ");
	serial_putdec(SERIAL_COM1, periods - 1);
	serial_puts(SERIAL_COM1, " cr ");
	serial_puthex(SERIAL_COM1, port_inb((unsigned short)(nabm + ICH_PO + ICH_CR)));
	serial_puts(SERIAL_COM1, " sr ");
	serial_puthex(SERIAL_COM1, port_inb((unsigned short)(nabm + ICH_PO + ICH_SR)));
	serial_puts(SERIAL_COM1, " civ ");
	serial_putdec(SERIAL_COM1, port_inb((unsigned short)(nabm + ICH_PO + ICH_CIV)));
	serial_puts(SERIAL_COM1, " picb ");
	serial_putdec(SERIAL_COM1, port_inw((unsigned short)(nabm + ICH_PO + ICH_PICB)));
	serial_puts(SERIAL_COM1, " bdbar ");
	serial_puthex(SERIAL_COM1, port_inl((unsigned short)(nabm + ICH_PO + ICH_BDBAR)));
	serial_putc(SERIAL_COM1, '\n');
	return 0;
}

static void ich_stop(void)
{
	unsigned int t0;

	port_outb((unsigned short)(nabm + ICH_PO + ICH_CR), 0x00);
	t0 = get_ticks_ms();
	while (!(port_inb((unsigned short)(nabm + ICH_PO + ICH_SR)) & ICH_DCH) &&
	       get_ticks_ms() - t0 < 20)
		(void)port_inb(0x80);
	port_outb((unsigned short)(nabm + ICH_PO + ICH_CR), ICH_RR);
	port_outb((unsigned short)(nabm + ICH_PO + ICH_SR),
		  ICH_FIFOE | ICH_BCIS | ICH_LVBCI);
	running = 0;
}

/* Keep LVI `valid` buffers ahead of the current one; the controller halts
 * when it finishes the buffer at LVI. */
static void ich_limits(unsigned int civ, unsigned int valid)
{
	unsigned int lvi;

	if (!running)
		return;
	if (!valid)
		valid = 1;
	if (valid > AUDIO_PERIODS)
		valid = AUDIO_PERIODS;
	lvi = (civ + valid - 1) % AUDIO_PERIODS;
	/* The controller halts when it finishes the buffer at LVI.  Re-arm
	 * it first (start the bus master again), then move the limit: the
	 * write to LVI while halted restarts it with the prefetched index. */
	if (port_inb((unsigned short)(nabm + ICH_PO + ICH_SR)) & ICH_DCH)
		port_outb((unsigned short)(nabm + ICH_PO + ICH_CR),
			  ICH_IOCE | ICH_RPBM);
	if (port_inb((unsigned short)(nabm + ICH_PO + ICH_LVI)) != lvi)
		port_outb((unsigned short)(nabm + ICH_PO + ICH_LVI),
			  (unsigned char)lvi);
}

static int ich_halted(void)
{
	return running &&
	       (port_inb((unsigned short)(nabm + ICH_PO + ICH_SR)) & ICH_DCH);
}

static unsigned int ich_pos(void)
{
	unsigned int civ, picb, used;

	if (!running)
		return last_pos;

	civ = port_inb((unsigned short)(nabm + ICH_PO + ICH_CIV)) &
	      (AUDIO_PERIODS - 1);
	picb = port_inw((unsigned short)(nabm + ICH_PO + ICH_PICB));
	used = AUDIO_PERIOD_BYTES - picb * 2;
	if (used > AUDIO_PERIOD_BYTES)
		used = AUDIO_PERIOD_BYTES;
	last_pos = (civ * AUDIO_PERIOD_BYTES + used) % AUDIO_RING_BYTES;
	return last_pos;
}

static int ich_set_rate(unsigned int hz)
{
	if (ac97_codec_set_rate(&codec, hz) != 0) {
		/* No VRA: the codec is stuck at 48 kHz. */
		cur_rate = 48000;
		return 48000;
	}
	cur_rate = hz;
	return (int)hz;
}

static void ich_volume(unsigned int pct)
{
	ac97_codec_volume(&codec, pct);
}

static void ich_dump(void)
{
	io_putstr("ac97-ich: nam 0x");
	io_puthex(nam);
	io_putstr(" nabm 0x");
	io_puthex(nabm);
	io_putstr(" rev 0x");
	io_puthex(rev);
	io_putstr(" gcnt 0x");
	io_puthex(port_inl((unsigned short)(nabm + ICH_GLOB_CNT)));
	io_putstr(" gsta 0x");
	io_puthex(port_inl((unsigned short)(nabm + ICH_GLOB_STA)));
	io_putstr("\nac97-ich: civ 0x");
	io_puthex(port_inb((unsigned short)(nabm + ICH_PO + ICH_CIV)));
	io_putstr(" lvi 0x");
	io_puthex(port_inb((unsigned short)(nabm + ICH_PO + ICH_LVI)));
	io_putstr(" sr 0x");
	io_puthex(port_inb((unsigned short)(nabm + ICH_PO + ICH_SR)));
	io_putstr(" picb 0x");
	io_puthex(port_inw((unsigned short)(nabm + ICH_PO + ICH_PICB)));
	io_putstr(" bdbar 0x");
	io_puthex(port_inl((unsigned short)(nabm + ICH_PO + ICH_BDBAR)));
	io_putstr("\n");
}

/* ---- probe ---- */

static int ich_pci_probe(void)
{
	static const unsigned short ids[] = {
		0x2415, 0x2425, 0x2445, 0x2485, 0x24c5, 0x24d5,
		0x2668, 0x2698, 0x27de, 0x7195, 0x7605,
	};
	unsigned int bus, dev, func, i;

	for (bus = 0; bus < 256; bus++) {
		for (dev = 0; dev < 32; dev++) {
			unsigned int id = pci_cfg_read32(bus, dev, 0, 0x00);
			unsigned int nfunc, htype;

			if (id == 0xFFFFFFFFu || id == 0)
				continue;
			if ((id & 0xFFFFu) != 0x8086u)
				continue;
			htype = (pci_cfg_read32(bus, dev, 0, 0x0C) >> 16) & 0xFFu;
			nfunc = (htype & 0x80u) ? 8u : 1u;
			for (func = 0; func < nfunc; func++) {
				unsigned int idf = pci_cfg_read32(bus, dev, func, 0x00);
				unsigned int devid, cmd, bar0, bar1;

				if ((idf & 0xFFFFu) != 0x8086u)
					continue;
				devid = (idf >> 16) & 0xFFFFu;
				for (i = 0; i < sizeof(ids) / sizeof(ids[0]); i++)
					if (ids[i] == devid)
						break;
				if (i == sizeof(ids) / sizeof(ids[0]))
					continue;

				cmd = pci_cfg_read32(bus, dev, func, 0x04);
				pci_cfg_write32(bus, dev, func, 0x04, cmd | 0x0005u);

				bar0 = pci_cfg_read32(bus, dev, func, 0x10);
				bar1 = pci_cfg_read32(bus, dev, func, 0x14);
				if (!(bar0 & 1u) || !(bar1 & 1u))
					continue;
				nam = (unsigned short)(bar0 & 0xFFFCu);
				nabm = (unsigned short)(bar1 & 0xFFFCu);
				if (!nam || !nabm)
					continue;
				rev = pci_cfg_read32(bus, dev, func, 0x08) & 0xFFu;
				return 0;
			}
		}
	}
	return -1;
}

static int ich_init(void)
{
	unsigned int cnt, t0;

	if (inited)
		return present ? 0 : -1;
	inited = 1;

	if (ich_pci_probe() != 0) {
		serial_puts(SERIAL_COM1, "ac97-ich: no Intel AC'97 controller\n");
		return -1;
	}

	serial_puts(SERIAL_COM1, "ac97-ich: Intel AC'97 nam ");
	serial_puthex(SERIAL_COM1, nam);
	serial_puts(SERIAL_COM1, " nabm ");
	serial_puthex(SERIAL_COM1, nabm);
	serial_puts(SERIAL_COM1, " rev ");
	serial_puthex(SERIAL_COM1, rev);
	serial_putc(SERIAL_COM1, '\n');

	/* Clear the latched global status bits (they are write-1-to-clear). */
	cnt = port_inl((unsigned short)(nabm + ICH_GLOB_STA));
	port_outl((unsigned short)(nabm + ICH_GLOB_STA),
		  cnt & ICH_GSTA_CLEAR);

	/* Cold reset the AC link, keeping it enabled with two channels. */
	cnt = port_inl((unsigned short)(nabm + ICH_GLOB_CNT));
	cnt &= ~(ICH_GCNT_ACLINK | ICH_GCNT_CH246);
	port_outl((unsigned short)(nabm + ICH_GLOB_CNT), cnt & ~ICH_GCNT_COLD);
	for (t0 = 0; t0 < 100; t0++)
		(void)port_inb(0x80);
	port_outl((unsigned short)(nabm + ICH_GLOB_CNT), cnt | ICH_GCNT_COLD);
	nsleep(2);

	/* Wait for the primary codec. */
	t0 = get_ticks_ms();
	while (!(port_inl((unsigned short)(nabm + ICH_GLOB_STA)) &
		 ICH_GSTA_PCR) &&
	       get_ticks_ms() - t0 < 1000)
		(void)port_inb(0x80);
	if (!(port_inl((unsigned short)(nabm + ICH_GLOB_STA)) & ICH_GSTA_PCR)) {
		serial_puts(SERIAL_COM1, "ac97-ich: primary codec not ready\n");
		return -1;
	}

	cnt = port_inl((unsigned short)(nabm + ICH_GLOB_CNT));
	cnt &= ~(ICH_GCNT_ACLINK | ICH_GCNT_CH246);
	port_outl((unsigned short)(nabm + ICH_GLOB_CNT), cnt);

	codec.read = ich_codec_read;
	codec.write = ich_codec_write;
	ac97_codec_init(&codec, 48000);
	ac97_codec_print(&codec);

	present = 1;
	return 0;
}

static struct audio_dev ich_dev = {
	.name = "ac97-ich",
	.chip = "82801 AC'97",
	.caps = AUDIO_CAP_PCM16,
	.init = ich_init,
	.prepare = ich_prepare,
	.set_rate = ich_set_rate,
	.volume = ich_volume,
	.start = ich_start,
	.stop = ich_stop,
	.limits = ich_limits,
	.pos = ich_pos,
	.halted = ich_halted,
	.dump = ich_dump,
};

struct audio_dev *ac97_ich_dev(void)
{
	return &ich_dev;
}
