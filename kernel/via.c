/* VIA UniChrome / Chrome9 2D engine backend.
 *
 * Register semantics follow the Linux viafb hw_bitblt_1 path
 * (drivers/video/fbdev/via/accel.c and viafbdev.c): BAR0 is the framebuffer
 * and BAR1 the engine MMIO block.  The 2D engine addresses VRAM by byte
 * offset and takes the destination/source positions separately, so surfaces
 * are just offsets in the framebuffer aperture.  Both pitches must be
 * 128-bit (16-byte) aligned: an 8-byte-aligned pitch makes the engine shift
 * odd scan lines horizontally.
 * Everything is polled; a bounded wait disables the backend if the engine
 * never goes idle, leaving the software path in charge.
 */

#include "via.h"
#include "blit.h"
#include "pci.h"
#include "paging.h"
#include "serial.h"
#include "mm.h"
#include "vga.h"

#define VIA_VENDOR_ID 0x1106

/* Engine registers (hw_bitblt_1 layout). */
#define VIA_REG_GECMD       0x000
#define VIA_REG_GEMODE      0x004
#define VIA_REG_SRCPOS      0x008
#define VIA_REG_DSTPOS      0x00C
#define VIA_REG_DIMENSION   0x010
#define VIA_REG_FGCOLOR     0x018
#define VIA_REG_SRCBASE     0x030
#define VIA_REG_DSTBASE     0x034
#define VIA_REG_PITCH       0x038
#define VIA_REG_STATUS      0x400

#define VIA_PITCH_ENABLE    0x80000000u
#define VIA_GEM_16BPP       0x00000100u
#define VIA_GEM_32BPP       0x00000300u

#define VIA_GEC_BLT         0x00000001u
#define VIA_GEC_FIXCOLOR    0x00002000u
#define VIA_GEC_DECY        0x00004000u
#define VIA_GEC_DECX        0x00008000u
#define VIA_GEC_ROP_SRCCOPY 0xCC000000u

#define VIA_STATUS_BUSY     (0x00000080u | 0x00000002u | 0x00000001u)

struct via_chip {
	unsigned int id;
	const char *name;
};

static const struct via_chip via_chips[] = {
	{ 0x3122, "CLE266" },
	{ 0x7205, "K400" },
	{ 0x3108, "K800" },
	{ 0x3118, "PM800/CN400" },
	{ 0x3344, "CN700" },
	{ 0x3157, "CX700" },
	{ 0x3225, "CN750" },
	{ 0x3230, "K8M890" },
	{ 0x3343, "P4M890" },
	{ 0x3371, "P4M900" },
	{ 0x3205, "CN400/KM400" },
	{ 0, 0 }
};

static volatile unsigned int *via_mmio;
static unsigned int via_vram_bytes;
static unsigned int via_lfb_off;
static unsigned int via_next_off;
static int via_ready;
static int via_logged_busy;
static unsigned int via_alloc_limit;

/* Free list for VRAM surfaces.  Page-allocated so the kernel image does not
 * carry another table; the 16 MB window after the display limits surfaces
 * to about a handful of live windows. */
#define VIA_FREE_MAX 128
struct via_free_block {
	unsigned int off;
	unsigned int bytes;
};
static struct via_free_block *via_free_blocks;
static unsigned int via_free_count;

static const char *via_chip_name(unsigned int id)
{
	unsigned int i;

	for (i = 0; via_chips[i].name; i++)
		if (via_chips[i].id == id)
			return via_chips[i].name;
	return 0;
}

static unsigned int mmio_read(unsigned int reg)
{
	return via_mmio[reg >> 2];
}

static void mmio_write(unsigned int reg, unsigned int v)
{
	via_mmio[reg >> 2] = v;
}

static int via_wait_idle(void)
{
	unsigned int i;

	/* Give the engine a few I/O cycles to latch a command written just
	 * before this call (a status read can otherwise still see the old
	 * idle state). */
	for (i = 0; i < 4; i++)
		(void)port_inb(0x80);
	for (i = 0; i < 4000000u; i++) {
		unsigned int st = mmio_read(VIA_REG_STATUS);

		/* Idle is both the empty-queue flag and no busy bit.  Waiting
		 * for the queue flag catches a command that has been written
		 * but not yet started; busy bits alone can read 0 for a few
		 * cycles right after the GECMD write. */
		if ((st & 0x00020000u) && !(st & VIA_STATUS_BUSY))
			return 0;
	}
	if (!via_logged_busy) {
		via_logged_busy = 1;
		serial_puts(SERIAL_COM1, "via: 2D engine timeout, using software\n");
	}
	via_ready = 0;
	return -1;
}

void via_init(unsigned int bus, unsigned int dev, unsigned int device_id)
{
	unsigned int bar0, bar1, lfb, vram_kb, eng_base, eng_phys, cmd;
	const char *name;

	via_mmio = 0;
	via_ready = 0;
	via_logged_busy = 0;
	via_free_count = 0;
	if (!via_chip_name(device_id))
		return;
	cmd = pci_cfg_read16(bus, dev, 0, 0x04);
	if (!(cmd & 0x0002))
		pci_cfg_write16(bus, dev, 0, 0x04, (unsigned short)(cmd | 2));
	bar0 = pci_cfg_read32(bus, dev, 0, 0x10);
	bar1 = pci_cfg_read32(bus, dev, 0, 0x14);
	if ((bar0 & 1) || (bar1 & 1) || !(bar0 & 0xFFFFFFF0u) ||
	    !(bar1 & 0xFFFFFFF0u)) {
		serial_puts(SERIAL_COM1, "via: missing MMIO/framebuffer BAR\n");
		return;
	}
	bar0 &= 0xFFFFFFF0u;
	eng_base = bar1 & 0xFFFFFFF0u;
	cmd = pci_cfg_read16(bus, dev, 0, 0x04);
	eng_phys = eng_base & ~0xFFFu;
	via_mmio = (volatile unsigned int *)ioremap(eng_phys, 0x2000,
						    IOREMAP_MMIO);
	if (!via_mmio) {
		serial_puts(SERIAL_COM1, "via: cannot map 2D engine\n");
		return;
	}
	via_mmio = (volatile unsigned int *)((unsigned char *)via_mmio +
					     (eng_base - eng_phys));
	/* Make sure the register block is decoded, not a floating bus. */
	if (mmio_read(VIA_REG_STATUS) == 0xFFFFFFFFu) {
		serial_puts(SERIAL_COM1, "via: 2D engine did not answer\n");
		via_mmio = 0;
		return;
	}

	lfb = vga_fb_lfb_phys();
	via_lfb_off = (bar0 && lfb >= bar0) ? lfb - bar0 : 0;
	vram_kb = vga_fb_vram_kb();
	via_vram_bytes = vram_kb * 1024u;
	if (!via_vram_bytes)
		via_vram_bytes = 16u << 20;
	if (!via_wait_idle()) {
		unsigned int vq, vq_end, vq_high, vq_len, start_low, end_low;
		unsigned int i, alt;

		/* Reset the 2D engine/command regulator like Linux viafb
		 * viafb_reset_engine(): the VBE BIOS leaves the engine in a
		 * state where the register block ignores BLT commands. */
		for (i = 0; i <= 0x40; i += 4)
			mmio_write(i, 0);
		alt = (device_id == 0x3230 || device_id == 0x3371);
		if (alt) {
			mmio_write(0x41C, 0x00100000);
			mmio_write(0x420, 0x680A0000);
			mmio_write(0x420, 0x02000000);
		} else {
			mmio_write(0x43C, 0x00100000);
			mmio_write(0x440, 0x00000000);
			mmio_write(0x440, 0x00333004);
			mmio_write(0x440, 0x60000000);
			mmio_write(0x440, 0x61000000);
			mmio_write(0x440, 0x62000000);
			mmio_write(0x440, 0x63000000);
			mmio_write(0x440, 0x64000000);
			mmio_write(0x440, 0x7D000000);
			mmio_write(0x43C, 0xFE020000);
			mmio_write(0x440, 0x00000000);
		}
		/* Reserve the tail of VRAM for the virtual queue (256 KB). */
		if (via_vram_bytes > 0x48000u) {
			vq = (via_vram_bytes - 0x40000u - 0x8000u) & ~7u;
			via_alloc_limit = vq;
		} else {
			vq = 0;
			via_alloc_limit = via_vram_bytes;
		}
		vq_end = vq + 0x40000u - 1;
		vq_high = 0x52000000u | ((vq >> 24) & 0xFF) |
			  ((vq_end >> 24) & 0xFF) << 8;
		vq_len = 0x53000000u | (0x40000u >> 3);
		start_low = 0x50000000u | (vq & 0xFFFFFFu);
		end_low = 0x51000000u | (vq_end & 0xFFFFFFu);
		if (alt) {
			start_low |= 0x20000000u;
			end_low |= 0x20000000u;
			vq_high |= 0x20000000u;
			vq_len |= 0x20000000u;
			mmio_write(0x41C, 0x00100000);
			mmio_write(0x420, vq_high);
			mmio_write(0x420, start_low);
			mmio_write(0x420, end_low);
			mmio_write(0x420, vq_len);
			mmio_write(0x420, 0x74301001);
			mmio_write(0x420, 0x00000000);
		} else {
			mmio_write(0x43C, 0x00FE0000);
			mmio_write(0x440, 0x080003FE);
			mmio_write(0x440, 0x0A00027C);
			mmio_write(0x440, 0x0B000260);
			mmio_write(0x440, 0x0C000274);
			mmio_write(0x440, 0x0D000264);
			mmio_write(0x440, 0x0E000000);
			mmio_write(0x440, 0x0F000020);
			mmio_write(0x440, 0x1000027E);
			mmio_write(0x440, 0x110002FE);
			mmio_write(0x440, 0x200F0060);
			mmio_write(0x440, 0x00000006);
			mmio_write(0x440, 0x40008C0F);
			mmio_write(0x440, 0x44000000);
			mmio_write(0x440, 0x45080C04);
			mmio_write(0x440, 0x46800408);
			mmio_write(0x440, vq_high);
			mmio_write(0x440, start_low);
			mmio_write(0x440, end_low);
			mmio_write(0x440, vq_len);
		}
		(void)via_wait_idle();
		via_ready = 1;
		vga_screen_set_vram_offset(via_lfb_off);
		via_next_off = via_lfb_off +
			((vga_fb_pitch() * vga_fb_height() + 15u) & ~15u);
		name = via_chip_name(device_id);
		serial_puts(SERIAL_COM1, "via: 2D engine ");
		serial_puts(SERIAL_COM1, name ? name : "?");
		serial_puts(SERIAL_COM1, " at ");
		serial_puthex(SERIAL_COM1, eng_base);
		serial_puts(SERIAL_COM1, "\n");
	}
}

int via_available(void)
{
	return via_ready;
}

static int via_set_bpp(unsigned int bpp)
{
	unsigned int mode;

	if (bpp == 16)
		mode = VIA_GEM_16BPP;
	else if (bpp == 32)
		mode = VIA_GEM_32BPP;
	else
		return -1;
	mode |= mmio_read(VIA_REG_GEMODE) & 0xFFFFFCFCu;
	mmio_write(VIA_REG_GEMODE, mode);
	return 0;
}

static int via_check_pitch(unsigned int pitch)
{
	if (!pitch || (pitch & 15u) || pitch > 0x3FF8u)
		return -1;
	return 0;
}

static int coord_bad(unsigned int x, unsigned int y,
		     unsigned int w, unsigned int h)
{
	return x > 4095 || y > 4095 || w > 4096 || h > 4096 ||
	       x + w > 4096 || y + h > 4096;
}

int via_fill_surface(const struct surface *t, unsigned int x,
		     unsigned int y, unsigned int w, unsigned int h,
		     unsigned int rgb)
{
	unsigned int bpp, pitch, fg, dst;
	unsigned int r = (rgb >> 16) & 0xFF;
	unsigned int g = (rgb >> 8) & 0xFF;
	unsigned int b = rgb & 0xFF;

	if (!via_ready || !t || !t->vram || !t->px || !w || !h)
		return -1;
	bpp = t->bpp;
	if (bpp != 16 && bpp != 32)
		return -1;
	pitch = t->pitch;
	if (via_check_pitch(pitch) != 0)
		return -1;
	if (coord_bad(x, y, w, h))
		return -1;
	dst = t->vram_off;
	if (dst & 0xE0000007u)
		return -1;
	if ((unsigned long)dst + (unsigned long)(y + h) * pitch > via_vram_bytes)
		return -1;
	if (via_wait_idle() != 0)
		return -1;
	if (bpp == 16)
		fg = ((r >> 3) << 11) | ((g >> 2) << 5) | (b >> 3);
	else
		fg = ((unsigned int)t->alpha << 24) | (r << 16) |
		     (g << 8) | b;
	if (via_set_bpp(bpp) != 0)
		return -1;
	mmio_write(VIA_REG_DSTPOS, x | (y << 16));
	mmio_write(VIA_REG_DIMENSION, (w - 1) | ((h - 1) << 16));
	mmio_write(VIA_REG_FGCOLOR, fg);
	mmio_write(VIA_REG_PITCH, VIA_PITCH_ENABLE |
				   (pitch << 13));
	mmio_write(VIA_REG_DSTBASE, dst >> 3);
	mmio_write(VIA_REG_GECMD, (0xF0u << 24) | VIA_GEC_FIXCOLOR |
				  VIA_GEC_BLT);
	return via_wait_idle();
}

int via_copy_rect(const struct surface *dt, unsigned int dx,
		  unsigned int dy, const struct surface *st,
		  unsigned int sx, unsigned int sy,
		  unsigned int w, unsigned int h)
{
	unsigned int bpp, dp, sp, dst, src, cmd;

	if (!via_ready || !dt || !st || !dt->vram || !st->vram ||
	    !dt->px || !st->px || !w || !h || dt->bpp != st->bpp)
		return -1;
	bpp = dt->bpp;
	if (bpp != 16 && bpp != 32)
		return -1;
	dp = dt->pitch;
	sp = st->pitch;
	if (via_check_pitch(dp) != 0 || via_check_pitch(sp) != 0)
		return -1;
	if (coord_bad(dx, dy, w, h) || coord_bad(sx, sy, w, h))
		return -1;
	dst = dt->vram_off;
	src = st->vram_off;
	if ((dst & 0xE0000007u) || (src & 0xE0000007u))
		return -1;
	if ((unsigned long)dst + (unsigned long)(dy + h) * dp > via_vram_bytes ||
	    (unsigned long)src + (unsigned long)(sy + h) * sp > via_vram_bytes)
		return -1;
	if (via_wait_idle() != 0)
		return -1;
	cmd = VIA_GEC_ROP_SRCCOPY | VIA_GEC_BLT;
	if (dt == st) {
		if (sx < dx) {
			cmd |= VIA_GEC_DECX;
			sx += w - 1;
			dx += w - 1;
		}
		if (sy < dy) {
			cmd |= VIA_GEC_DECY;
			sy += h - 1;
			dy += h - 1;
		}
		if (coord_bad(sx, sy, 1, 1) || coord_bad(dx, dy, 1, 1))
			return -1;
	}
	if (via_set_bpp(bpp) != 0)
		return -1;
	mmio_write(VIA_REG_SRCPOS, sx | (sy << 16));
	mmio_write(VIA_REG_DSTPOS, dx | (dy << 16));
	mmio_write(VIA_REG_DIMENSION, (w - 1) | ((h - 1) << 16));
	mmio_write(VIA_REG_PITCH, VIA_PITCH_ENABLE |
				   (sp >> 3) | (dp << 13));
	mmio_write(VIA_REG_SRCBASE, src >> 3);
	mmio_write(VIA_REG_DSTBASE, dst >> 3);
	mmio_write(VIA_REG_GECMD, cmd);
	return via_wait_idle();
}


/* ---- blit_hw hooks ------------------------------------------------------- */

static unsigned int via_vram_alloc(unsigned int w, unsigned int h,
				   unsigned int bpp, unsigned int pitch,
				   unsigned int bytes)
{
	unsigned int off, need, i, spare;

	(void)w; (void)h; (void)bpp;
	if (!via_ready || via_check_pitch(pitch) != 0)
		return 0;
	if (!via_free_blocks)
		via_free_blocks = (struct via_free_block *)mm_alloc_page();
	need = (bytes + 0xFFFu) & ~0xFFFu;
	if (via_free_blocks) {
		for (i = 0; i < via_free_count; i++) {
			struct via_free_block *b = &via_free_blocks[i];

			if (b->bytes < need)
				continue;
			off = b->off;
			spare = b->bytes - need;
			if (spare >= 0x1000u) {
				b->off += need;
				b->bytes = spare;
			} else {
				for (; i + 1 < via_free_count; i++)
					via_free_blocks[i] = via_free_blocks[i + 1];
				via_free_count--;
			}
			return off;
		}
	}
	off = (via_next_off + 0xFFFu) & ~0xFFFu;
	if (off > 0xE0000000u || bytes > 0x1000000u ||
	    off + need > via_alloc_limit || off < via_lfb_off ||
	    off - via_lfb_off + need > (16u << 20))
		return 0;
	via_next_off = off + need;
	return off;
}

static void via_vram_free(unsigned int off, unsigned int bytes)
{
	unsigned int need = (bytes + 0xFFFu) & ~0xFFFu;

	if (!off || !need)
		return;
	if (off + need == via_next_off) {
		via_next_off = off;
		/* Reclaim a tail block sitting in the free list next to it. */
		if (via_free_blocks) {
			unsigned int i = 0;

			while (i < via_free_count) {
				struct via_free_block *b = &via_free_blocks[i];

				if (b->off + b->bytes == via_next_off) {
					via_next_off = b->off;
					for (; i + 1 < via_free_count; i++)
						via_free_blocks[i] =
							via_free_blocks[i + 1];
					via_free_count--;
					i = 0;
					continue;
				}
				i++;
			}
		}
		return;
	}
	if (via_free_blocks && via_free_count < VIA_FREE_MAX) {
		via_free_blocks[via_free_count].off = off;
		via_free_blocks[via_free_count].bytes = need;
		via_free_count++;
	}
}

static const struct blit_hw via_hw = {
	"via",
	BLIT_CAP_VRAM_FILL | BLIT_CAP_VRAM_COPY | BLIT_CAP_VRAM_SURFACE |
	BLIT_CAP_VRAM_WINDOWS,
	16,
	via_vram_alloc,
	via_vram_free,
	via_fill_surface,
	via_copy_rect,
};

const struct blit_hw *via_blit_hw(void)
{
	return via_ready ? &via_hw : 0;
}
