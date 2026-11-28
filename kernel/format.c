/* format command: create a fresh FAT or ext4-lite filesystem on a device.
 * Usage: format <device> [size] [ext4]   (size: 100mb, 1gb, ...;
 * binary units; ext4 selects the ext4-lite formatter instead of FAT). */

#include "blkdev.h"
#include "extformat.h"
#include "fatformat.h"
#include "io.h"
#include "process.h"
#include "sched.h"
#include "vga.h"
#include "vfs.h"

static void list_devices(void)
{
	unsigned int i;
	io_putstr("devices:");
	for (i = 0; i < blk_dev_count; i++) {
		io_putchar(' ');
		io_putstr(blk_devs[i].name);
	}
	io_putchar('\n');
}

/* Parse a size such as 100mb or 1gb into 512-byte sectors.  Units are
 * binary (1mb = 1024 * 1024 bytes); a bare number means MiB.  Returns 0,
 * -1 for bad syntax, -2 for too large, -3 for zero. */
static int parse_size(const char *s, unsigned int *out)
{
	unsigned long long v = 0, sectors;
	unsigned int i = 0, shift = 2;   /* MiB */
	int c;

	while (s[i] == ' ')
		i++;
	if (s[i] < '0' || s[i] > '9')
		return -1;
	while (s[i] >= '0' && s[i] <= '9') {
		if (v > 429496729ULL)
			return -2;
		v = v * 10 + (unsigned int)(s[i] - '0');
		i++;
	}
	if (v > 0xFFFFFFFFULL)
		return -2;
	while (s[i] == ' ')
		i++;
	if (s[i]) {
		c = s[i];
		if (c >= 'A' && c <= 'Z')
			c += 'a' - 'A';
		if (c == 'k')
			shift = 1;
		else if (c == 'm')
			shift = 2;
		else if (c == 'g')
			shift = 3;
		else if (c == 't')
			shift = 4;
		else
			return -1;
		i++;
		c = s[i];
		if (c >= 'A' && c <= 'Z')
			c += 'a' - 'A';
		if (c == 'b')
			i++;
	}
	while (s[i] == ' ')
		i++;
	if (s[i])
		return -1;
	if (v == 0)
		return -3;
	sectors = v << (shift * 10 - 9);
	if (sectors > 0xFFFFFFFFULL)
		return -2;
	*out = (unsigned int)sectors;
	return 0;
}

/* Show a sector limit in the friendliest exact unit. */
static void print_size(unsigned int sectors)
{
	if (sectors == 0) {
		io_putstr("0 sectors");
	} else if (sectors % 0x80000000u == 0) {   /* 1 TiB */
		format_putdec(sectors >> 31);
		io_putstr(" TiB");
	} else if (sectors % 0x200000u == 0) {     /* 1 GiB */
		format_putdec(sectors >> 21);
		io_putstr(" GiB");
	} else if (sectors % 2048 == 0) {
		format_putdec(sectors / 2048);
		io_putstr(" MiB");
	} else if (sectors % 2 == 0) {
		format_putdec(sectors / 2);
		io_putstr(" KiB");
	} else {
		format_putdec(sectors);
		io_putstr(" sectors");
	}
}

static int fmt_tok_eq(const char *a, const char *b)
{
	unsigned int i = 0;

	while (a[i] && b[i] && a[i] == b[i])
		i++;
	return a[i] == '\0' && b[i] == '\0';
}

void program_format_main(const char *arg)
{
	blk_dev_t *d;
	char name[16];
	const char *p;
	unsigned int i = 0, j, limit = 0;
	int k, r, yes = 0, ext = 0, have_size = 0;

	if (format_busy && process_is_alive(format_owner_pid)) {
		io_putstr("format: another format is in progress\n");
		return;
	}
	format_target[0] = '\0';
	format_busy = 0;
	if (!arg) {
		io_putstr("format: usage format <device> [size] [ext4]\n");
		list_devices();
		return;
	}

	while (arg[i] == ' ')
		i++;
	/* `-y` skips the prompt: the `disks` app confirms in its own dialog
	 * and runs the command on a private tty with no keyboard. */
	if (arg[i] == '-' && arg[i + 1] == 'y' &&
	    (arg[i + 2] == ' ' || !arg[i + 2])) {
		yes = 1;
		i += 2;
		while (arg[i] == ' ')
			i++;
	}
	j = 0;
	while (arg[i] && arg[i] != ' ' && j < sizeof(name) - 1)
		name[j++] = arg[i++];
	name[j] = '\0';

	if (name[0] == '\0') {
		io_putstr("format: usage format <device> [size] [ext4]\n");
		list_devices();
		return;
	}

	p = arg + i;
	for (;;) {
		char tok[24];
		unsigned int tl = 0;

		while (*p == ' ')
			p++;
		if (!*p)
			break;
		while (*p && *p != ' ' && tl + 1 < sizeof(tok))
			tok[tl++] = *p++;
		tok[tl] = '\0';
		if (fmt_tok_eq(tok, "ext4")) {
			ext = 1;
			continue;
		}
		if (have_size) {
			io_putstr("format: unexpected '");
			io_putstr(tok);
			io_putstr("'\n");
			return;
		}
		r = parse_size(tok, &limit);
		if (r == -1) {
			io_putstr("format: bad size '");
			io_putstr(tok);
			io_putstr("' (use e.g. 100mb or 1gb)\n");
			return;
		}
		if (r == -2) {
			io_putstr("format: size is too large\n");
			return;
		}
		if (r == -3) {
			io_putstr("format: size must be greater than zero\n");
			return;
		}
		have_size = 1;
	}
	d = blk_find(name);
	if (!d) {
		io_putstr("format: unknown device '");
		io_putstr(name);
		io_putstr("'\n");
		list_devices();
		return;
	}

	if (d->kind != BLK_FLOPPY && !d->present) {
		io_putstr("format: ");
		io_putstr(d->name);
		io_putstr(": not present\n");
		return;
	}

	if (d->kind == BLK_FLOPPY && ext) {
		io_putstr("format: ext4 needs a real disk, not a floppy\n");
		return;
	}
	if (d->kind == BLK_FLOPPY && limit) {
		io_putstr("format: a floppy is always the full 1440 KiB\n");
		return;
	}

	/* Reject a bad limit before the destructive confirmation prompt. */
	if (d->kind != BLK_FLOPPY && limit) {
		unsigned int avail = (d->total_sectors > 2048)
			? d->total_sectors - 2048 : 0;

		if (limit > avail) {
			io_putstr("format: ");
			print_size(limit);
			io_putstr(" does not fit on ");
			io_putstr(d->name);
			io_putstr(" (");
			print_size(avail);
			io_putstr(" available)\n");
			return;
		}
	}

	io_putstr("format ");
	io_putstr(d->name);
	if (limit) {
		io_putstr(" (");
		print_size(limit);
		io_putstr(")");
	} else {
		io_putstr(" (whole disk)");
	}
	if (ext)
		io_putstr(" ext4");
	io_putstr("? this destroys all data (y/n) ");
	if (yes) {
		io_putstr("y\n");
		goto confirmed;
	}
	vga_fb_flush();

	/* Keep the WM from draining the keyboard ring while we poll for the
	 * confirmation (works for PS/2 and USB keyboards alike). */
	io_set_raw_keyboard(1);
	for (;;) {
		k = io_poll_key_with_hw();
		if (k == 'y' || k == 'Y')
			break;
		if (k == 'n' || k == 'N') {
			io_set_raw_keyboard(0);
			io_putstr("aborted\n");
			return;
		}
		/* This kernel command holds the BKL.  Sleep briefly so the
		 * kworker can poll USB HID and the terminal can render the
		 * confirmation prompt; otherwise a USB-only keyboard deadlocks
		 * here. */
		process_sleep_ms(10);
	}
	io_set_raw_keyboard(0);
	io_putchar('\n');

confirmed:
	io_putstr("formatting ");
	io_putstr(d->name);
	io_putstr("...\n");
	vga_fb_flush();

	/* Other filesystem syscalls wait while this device is half-written.
	 * Mounts on another disk stay usable (format_target_matches). */
	format_owner_pid = current_proc()->pid;
	{
		unsigned int ti = 0;

		while (d->name[ti] && ti + 1 < sizeof(format_target)) {
			format_target[ti] = d->name[ti];
			ti++;
		}
		format_target[ti] = '\0';
	}
	format_busy = 1;
	/* The raw-sector loop does not touch shared kernel state (format_busy
	 * keeps users of this device off it; the block driver owns the
	 * controller).  Release the BKL for its duration: a kernel command
	 * otherwise holds it for its whole lifetime, and a long format starves
	 * every ring-3 process (the WM stops compositing, the terminal stops
	 * draining) even though it prints progress.  The flush and the remount
	 * stay outside it too: they read the fresh filesystem from a USB disk
	 * and a stalled transfer must not freeze every syscall. */
	bkl_unlock();
	r = ext ? ext_format_limited(d, limit) : fat_format_limited(d, limit);
	if (r != 0) {
		format_target[0] = '\0';
		format_busy = 0;
		/* kcmd_entry()'s kfree() and the exit path expect the kernel
		 * thread to own the BKL again. */
		bkl_lock();
		io_putstr("format: failed\n");
		return;
	}
	/* Make the drive commit the new metadata before the remount reads it
	 * back (some IDE/SATA bridges acknowledge PIO writes before the data
	 * reaches the medium). */
	{
		int fr = blk_flush(d);

		if (fr != 0)
			io_putstr("format: cache flush failed; remount may be stale\n");
	}

	/* Remount only the formatted device; a full vfs_mount_all() would probe
	 * every disk again and was a second large stall.  format_busy keeps
	 * users of this device out (they sleep in fs_format_wait_mount()).
	 * The mount table itself is rebuilt behind vfs_scan_busy: operations
	 * on another disk may now run during the format, so they must not
	 * resolve through a half-updated table. */
	vfs_scan_owner_pid = current_proc()->pid;
	vfs_scan_busy = 1;
	vfs_remount_device(d);
	vfs_scan_busy = 0;
	format_target[0] = '\0';
	format_busy = 0;

	/* Back to the kernel-thread convention before returning to
	 * kcmd_entry() (kfree) and process_exit(). */
	bkl_lock();
	io_putstr("done\n");
}
