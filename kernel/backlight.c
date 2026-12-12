/* Intel Cherryview/VLV display PWM panel backlight.
 *
 * Braswell/Cherryview (and Bay Trail/Valleyview) drive the internal panel
 * backlight from the display engine, not from the Chrome EC.  The VBT
 * (block 43, LFP backlight) on google/setzer selects PWM controller 0 at
 * 200 Hz, active high.  Linux drives the same registers from i915
 * (vlv_setup_backlight()/vlv_set_backlight()):
 *
 *   BLC_PWM_CTL2  pipe A  VLV_DISPLAY_BASE + 0x61250  (0x1E1250)
 *   BLC_PWM_CTL   pipe A  VLV_DISPLAY_BASE + 0x61254  (0x1E1254)
 *   pipe B adds 0x100.
 *
 * BLC_PWM_CTL2 bit 31 enables the PWM, bit 28 is the polarity.
 * BLC_PWM_CTL bits 31:16 are the period and bits 15:0 the duty cycle.
 *
 * The PWM clock is 19.2 MHz with a fixed /16 increment on Cherryview, so
 * 200 Hz is a period of 6000.  At probe time the period the firmware left
 * in the register wins; 6000 is only the fallback when it reads as zero.
 */
#include "backlight.h"
#include "paging.h"
#include "pci.h"
#include "serial.h"
#include "snc.h"

#define INTEL_CHV_GFX_B0	0x22b0
#define INTEL_CHV_GFX_C0	0x22b1
#define INTEL_KBL_GFX_GT2	0x5916	/* Yoga 720-13IKB HD 620 */
#define INTEL_KBL_GFX_GT2_2	0x591e
#define INTEL_KBL_GFX_GT2_3	0x5926

#define VLV_DISPLAY_BASE	0x180000u
#define VLV_BLC_PWM_CTL2(pipe)	(VLV_DISPLAY_BASE + 0x61250u + \
				 ((pipe) ? 0x100u : 0u))
#define VLV_BLC_PWM_CTL(pipe)	(VLV_DISPLAY_BASE + 0x61254u + \
				 ((pipe) ? 0x100u : 0u))
/* Sunrise Point-LP PCH display PWM, same register layout at 0xC825x. */
#define PCH_BLC_PWM_CTL2(pipe)	(0xc8250u + ((pipe) ? 0x100u : 0u))
#define PCH_BLC_PWM_CTL(pipe)	(0xc8254u + ((pipe) ? 0x100u : 0u))

enum {
	BLC_KIND_VLV,
	BLC_KIND_PCH,
	BLC_KIND_SNC,	/* Sony VAIO: brightness over the SNC SMI mailbox */
	BLC_KIND_NV,	/* GeForce Go (nv4x) PMC backlight register */
};

/* NVIDIA nv4x/G7x PMC backlight (nouveau's nv40 ops): bits 20:16 hold the
 * level and bits 4:0 the full-scale value it is measured against, which the
 * firmware programs to 21 on the PCG-7H1M (nvclock's maximum as well).  Only
 * the level is ever changed; clearing the scale switches the PWM off and a
 * level-only write then does nothing visible.  The Sony VAIO PCG-7H1M's
 * panel is driven by the GeForce Go 7400's (G72M) PWM; its SNC mailbox
 * stores the level but does not program it. */
#define NV_PMC_BACKLIGHT	0x000015F0u
#define NV_BACKLIGHT_MASK	0x001F0000u
#define NV_BACKLIGHT_SCALE_MASK	0x0000001Fu
#define NV_BACKLIGHT_SCALE_DEF	21u
#define NV_BACKLIGHT_MAX	31
#define NV_DEV_7H1M		0x01D8u

#define BLM_PWM_ENABLE		(1u << 31)
#define BLC_DUTY_MASK		0xFFFFu
#define BLC_MIN_PERCENT		5
#define BLC_STEP_PERCENT	10
#define BLC_DEFAULT_PERIOD	6000u	/* 19.2 MHz / (200 Hz * 16) */

static unsigned int blc_bar;      /* physical BAR (reported) */
static unsigned int blc_regs;     /* its kernel mapping */
static int blc_kind = BLC_KIND_VLV;
static unsigned int blc_pipe;
static unsigned int blc_period;
static unsigned int blc_duty;
static int blc_level;
static int blc_present;
static int blc_enabled;
static int blc_snc_tried;
static int blc_probe_tried;
static unsigned char *blc_nv_mmio;
static unsigned int blc_seq;	/* bumped on every user-visible change */

static unsigned int blc_ctl2_reg(unsigned int pipe)
{
	return blc_kind == BLC_KIND_PCH ? PCH_BLC_PWM_CTL2(pipe) :
					  VLV_BLC_PWM_CTL2(pipe);
}

static unsigned int blc_ctl_reg(unsigned int pipe)
{
	return blc_kind == BLC_KIND_PCH ? PCH_BLC_PWM_CTL(pipe) :
					  VLV_BLC_PWM_CTL(pipe);
}

static unsigned int blc_dsp_reg(unsigned int pipe)
{
	unsigned int off = 0x70180u + (pipe ? 0x1000u : 0u);

	return blc_kind == BLC_KIND_PCH ? off : VLV_DISPLAY_BASE + off;
}

static unsigned int blc_read(unsigned int reg)
{
	return *(volatile unsigned int *)(blc_regs + reg);
}

static void blc_write(unsigned int reg, unsigned int val)
{
	*(volatile unsigned int *)(blc_regs + reg) = val;
}

void backlight_init(unsigned int bus, unsigned int dev, unsigned int device_id)
{
	unsigned int bar0, ctl2[2], ctl[2], period, duty, i;
	int pipe, a_ok, b_ok;

	blc_bar = 0;
	blc_pipe = 0;
	blc_period = 0;
	blc_duty = 0;
	blc_level = 0;
	blc_present = 0;
	blc_enabled = 0;

	if (device_id == INTEL_CHV_GFX_B0 || device_id == INTEL_CHV_GFX_C0) {
		blc_kind = BLC_KIND_VLV;
	} else if (device_id == INTEL_KBL_GFX_GT2 ||
		   device_id == INTEL_KBL_GFX_GT2_2 ||
		   device_id == INTEL_KBL_GFX_GT2_3) {
		blc_kind = BLC_KIND_PCH;
	} else {
		return;
	}

	bar0 = pci_cfg_read32(bus, dev, 0, 0x10);
	if (bar0 & 1)
		return;			/* I/O BAR, not MMIO */
	if (!(bar0 & 0xFFFFFFF0u))
		return;
	if ((bar0 & 0x6) == 0x4 &&
	    pci_cfg_read32(bus, dev, 0, 0x14) != 0)
		return;			/* 64-bit BAR above 4 GB */

	/* The backlight registers live below 2 MB in the display MMIO BAR. */
	blc_bar = bar0 & 0xFFFFFFF0u;
	blc_regs = (unsigned int)ioremap(blc_bar, 0x200000, IOREMAP_MMIO);
	if (!blc_regs) {
		blc_bar = 0;
		return;
	}

	for (i = 0; i < 2; i++) {
		ctl2[i] = blc_read(blc_ctl2_reg(i));
		ctl[i] = blc_read(blc_ctl_reg(i));
	}

	a_ok = !(ctl2[0] == 0xFFFFFFFFu && ctl[0] == 0xFFFFFFFFu);
	b_ok = !(ctl2[1] == 0xFFFFFFFFu && ctl[1] == 0xFFFFFFFFu);
	if (!a_ok && !b_ok) {
		serial_puts(SERIAL_COM1, "backlight: no display MMIO\n");
		return;
	}

	/* Follow the pipe the firmware enabled; when both or neither are
	 * enabled, use the active display plane; otherwise fall back to the
	 * VBT's controller 0 (pipe A).  The internal panel is normally on A. */
	pipe = 0;
	if (!a_ok) {
		pipe = 1;
	} else if (b_ok &&
		   (ctl2[0] & BLM_PWM_ENABLE) == (ctl2[1] & BLM_PWM_ENABLE)) {
		unsigned int dspa = blc_read(blc_dsp_reg(0));
		unsigned int dspb = blc_read(blc_dsp_reg(1));

		if (!(dspa & (1u << 31)) && (dspb & (1u << 31)))
			pipe = 1;
	} else if (b_ok && (ctl2[1] & BLM_PWM_ENABLE)) {
		pipe = 1;
	}

	period = ctl[pipe] >> 16;
	if (!period)
		period = BLC_DEFAULT_PERIOD;
	duty = ctl[pipe] & BLC_DUTY_MASK;
	if (duty > period)
		duty = period;

	blc_pipe = (unsigned int)pipe;
	blc_period = period;
	blc_duty = duty;
	blc_level = (int)((duty * 100u + period / 2u) / period);
	if (blc_level > 100)
		blc_level = 100;
	if (blc_level < BLC_MIN_PERCENT)
		blc_level = BLC_MIN_PERCENT;
	blc_enabled = (ctl2[pipe] & BLM_PWM_ENABLE) != 0;
	blc_present = 1;

	serial_puts(SERIAL_COM1, blc_kind == BLC_KIND_PCH ?
		    "backlight: PCH PWM pipe " : "backlight: CHV PWM pipe ");
	serial_puts(SERIAL_COM1, pipe ? "B" : "A");
	serial_puts(SERIAL_COM1, ", period ");
	serial_putdec(SERIAL_COM1, period);
	serial_puts(SERIAL_COM1, ", duty ");
	serial_putdec(SERIAL_COM1, duty);
	serial_puts(SERIAL_COM1, " (");
	serial_putdec(SERIAL_COM1, (unsigned int)blc_level);
	serial_puts(SERIAL_COM1, "%), ");
	serial_puts(SERIAL_COM1, blc_enabled ? "enabled" : "disabled");
	serial_puts(SERIAL_COM1, ", ctl2 ");
	serial_puthex(SERIAL_COM1, ctl2[0]);
	serial_puthex(SERIAL_COM1, ctl2[1]);
	serial_puts(SERIAL_COM1, ", ctl ");
	serial_puthex(SERIAL_COM1, ctl[0]);
	serial_puthex(SERIAL_COM1, ctl[1]);
	serial_puts(SERIAL_COM1, "\n");
}

/* Lazy fallback for machines without an Intel display engine: the VAIO's
 * backlight is driven by the Sony SNC SMI handler. */
static int blc_snc_probe(void)
{
	int level, percent;

	blc_snc_tried = 1;
	level = snc_brightness_get();
	if (level < 0)
		return -1;
	blc_kind = BLC_KIND_SNC;
	blc_present = 1;
	blc_enabled = 1;
	percent = (level * 100 + 4) / 8;
	if (percent < BLC_MIN_PERCENT)
		percent = BLC_MIN_PERCENT;
	if (percent > 100)
		percent = 100;
	blc_level = percent;
	serial_puts(SERIAL_COM1, "backlight: Sony SNC, level ");
	serial_putdec(SERIAL_COM1, (unsigned int)level);
	serial_puts(SERIAL_COM1, "/8\n");
	return 0;
}

/* NVIDIA nv4x display device: the panel PWM is PMC bits 20:16, measured
 * against the scale the firmware leaves in bits 4:0.  Only the G72M of the
 * VAIO PCG-7H1M (10DE:01D8) is claimed: the same family in the PCG-7D1M
 * (NV44M, 10DE:0168) has its panel wired to the Sony SNC/EC instead, and
 * taking it over with this register would lose the brightness control it
 * already has.  A machine whose panel really is on the GPU PWM can be added
 * here once that has been verified on hardware. */
static int blc_nv_probe(void)
{
	unsigned int bus, dev, id, cls, bar, v, raw, period;

	for (bus = 0; bus < 256; bus++) {
		for (dev = 0; dev < 32; dev++) {
			id = pci_cfg_read32(bus, dev, 0, 0x00);
			if (id == 0xFFFFFFFFu || (id & 0xFFFFu) != 0x10DEu)
				continue;
			cls = (pci_cfg_read32(bus, dev, 0, 0x08) >> 24) & 0xFFu;
			if (cls != 0x03u)
				continue;
			v = (id >> 16) & 0xFFFFu;
			if (v != NV_DEV_7H1M)
				continue;
			bar = pci_cfg_read32(bus, dev, 0, 0x10);
			if (!bar || (bar & 0xFu) != 0)
				continue;
			blc_nv_mmio = (unsigned char *)ioremap(bar & 0xFFFFFFF0u,
							      0x2000,
							      IOREMAP_MMIO);
			if (!blc_nv_mmio)
				continue;
			v = *(volatile unsigned int *)(blc_nv_mmio +
						       NV_PMC_BACKLIGHT);
			if (v == 0xFFFFFFFFu) {
				blc_nv_mmio = 0;
				continue;
			}
			raw = (v & NV_BACKLIGHT_MASK) >> 16;
			if (raw > NV_BACKLIGHT_MAX)
				raw = NV_BACKLIGHT_MAX;
			period = v & NV_BACKLIGHT_SCALE_MASK;
			if (!period) {
				/* The PWM is off: put back the scale the
				 * firmware normally leaves, or no later level
				 * can take effect. */
				period = NV_BACKLIGHT_SCALE_DEF;
				v |= period;
				*(volatile unsigned int *)
					(blc_nv_mmio + NV_PMC_BACKLIGHT) = v;
				(void)*(volatile unsigned int *)
					(blc_nv_mmio + NV_PMC_BACKLIGHT);
			}
			if (raw > period)
				raw = period;
			blc_kind = BLC_KIND_NV;
			blc_bar = bar & 0xFFFFFFF0u;
			blc_period = period;
			blc_duty = raw;
			blc_present = 1;
			blc_enabled = 1;
			blc_level = (int)((raw * 100u + period / 2) / period);
			if (blc_level < BLC_MIN_PERCENT)
				blc_level = BLC_MIN_PERCENT;
			serial_puts(SERIAL_COM1, "backlight: nv4x PMC, raw ");
			serial_putdec(SERIAL_COM1, raw);
			serial_puts(SERIAL_COM1, "/");
			serial_putdec(SERIAL_COM1, period);
			serial_puts(SERIAL_COM1, "\n");
			return 0;
		}
	}
	return -1;
}

/* Make sure the lazy board probe has run (Intel init already covered the
 * graphics-engine path).  Order: the GPU's own PWM first (a VAIO with a
 * GeForce Go has no Intel display engine and its SNC level is not wired to
 * the panel), then the Sony SNC mailbox. */
static int blc_ensure(void)
{
	if (blc_present)
		return 1;
	if (!blc_probe_tried) {
		blc_probe_tried = 1;
		if (blc_nv_probe() != 0)
			(void)blc_snc_probe();
	}
	return blc_present;
}

int backlight_present(void)
{
	return blc_ensure();
}

int backlight_percent(void)
{
	if (!blc_ensure())
		return -1;
	return blc_level;
}

unsigned int backlight_seq(void)
{
	return blc_seq;
}

void backlight_set_percent(int percent)
{
	unsigned int ctl2, duty;

	if (!blc_ensure())
		return;
	if (percent < BLC_MIN_PERCENT)
		percent = BLC_MIN_PERCENT;
	if (percent > 100)
		percent = 100;
	blc_seq++;

	if (blc_kind == BLC_KIND_NV) {
		unsigned int period = blc_period ? blc_period :
						   NV_BACKLIGHT_SCALE_DEF;
		unsigned int raw = ((unsigned int)percent * period + 50u) / 100u;
		unsigned int v;

		if (raw < 1)
			raw = 1;
		if (raw > period)
			raw = period;
		v = *(volatile unsigned int *)(blc_nv_mmio + NV_PMC_BACKLIGHT);
		if (!(v & NV_BACKLIGHT_SCALE_MASK))
			v |= period;    /* heal a level-only write */
		v = (v & ~NV_BACKLIGHT_MASK) | (raw << 16);
		*(volatile unsigned int *)(blc_nv_mmio + NV_PMC_BACKLIGHT) = v;
		(void)*(volatile unsigned int *)(blc_nv_mmio + NV_PMC_BACKLIGHT);
		blc_level = percent;
		blc_duty = raw;
		return;
	}
	if (blc_kind == BLC_KIND_SNC) {
		int level = (percent * 8 + 50) / 100;

		if (level < 1)
			level = 1;
		if (level > 8)
			level = 8;
		if (snc_brightness_set(level) != 0)
			return;
		blc_level = percent;
		return;
	}

	duty = (blc_period * (unsigned int)percent + 50u) / 100u;
	if (duty > blc_period)
		duty = blc_period;
	if (percent && !duty)
		duty = 1;

	if (!blc_enabled) {
		ctl2 = blc_read(blc_ctl2_reg(blc_pipe));
		blc_write(blc_ctl2_reg(blc_pipe), ctl2 & ~BLM_PWM_ENABLE);
		blc_write(blc_ctl_reg(blc_pipe),
			  (blc_period << 16) | duty);
		(void)blc_read(blc_ctl_reg(blc_pipe));
		blc_write(blc_ctl2_reg(blc_pipe),
			  (ctl2 & ~BLM_PWM_ENABLE) | BLM_PWM_ENABLE);
		(void)blc_read(blc_ctl2_reg(blc_pipe));
		blc_enabled = 1;
	} else {
		blc_write(blc_ctl_reg(blc_pipe),
			  (blc_period << 16) | duty);
		(void)blc_read(blc_ctl_reg(blc_pipe));
	}

	blc_duty = duty;
	blc_level = percent;
}

void backlight_step(int dir)
{
	int level;

	if (!blc_ensure())
		return;
	level = blc_level + (dir > 0 ? BLC_STEP_PERCENT : -BLC_STEP_PERCENT);
	backlight_set_percent(level);
}

int backlight_status(struct backlight_status *out)
{
	unsigned int i;

	if (!out)
		return -1;
	for (i = 0; i < sizeof(*out); i++)
		((unsigned char *)out)[i] = 0;
	if (!blc_ensure())
		return -1;
	out->present = 1;

	out->level = blc_level;
	out->enabled = blc_enabled;
	out->kind = blc_kind;
	if (blc_kind == BLC_KIND_SNC) {
		int raw = snc_brightness_get();

		out->raw_level = raw > 0 ? raw : 0;
	} else if (blc_kind == BLC_KIND_NV && blc_nv_mmio) {
		unsigned int v = *(volatile unsigned int *)(blc_nv_mmio +
							NV_PMC_BACKLIGHT);

		out->raw_level = (int)((v & NV_BACKLIGHT_MASK) >> 16);
		/* Report the scale the register really carries; a PWM left
		 * switched off by a level-only write reads zero. */
		blc_period = v & NV_BACKLIGHT_SCALE_MASK;
		if (!blc_period)
			blc_period = NV_BACKLIGHT_SCALE_DEF;
		blc_duty = (unsigned int)out->raw_level;
	}
	out->pipe = blc_pipe;
	out->period = blc_period;
	out->duty = blc_duty;
	out->bar = blc_bar;
	/* Keep the two pipe snapshots live for the `backlight probe` dump.
	 * The offsets only exist in an Intel display engine's BAR. */
	if (blc_kind == BLC_KIND_VLV || blc_kind == BLC_KIND_PCH) {
		out->ctl2[0] = blc_read(blc_ctl2_reg(0));
		out->ctl2[1] = blc_read(blc_ctl2_reg(1));
		out->ctl[0] = blc_read(blc_ctl_reg(0));
		out->ctl[1] = blc_read(blc_ctl_reg(1));
	}
	return 0;
}
