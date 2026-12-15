/* Terminal: prompt, datetime (top right), blinking cursor, echo loop, command dispatch.
   Commands are spawned as separate processes for preemptive multitasking. */

#include "io.h"
#include "hotkey.h"
#include "acpi.h"
#include "audio.h"
#include "backlight.h"
#include "ec.h"
#include "gameport.h"
#include "snc.h"
#include "mouse.h"
#include "power.h"
#include "bootcon.h"
#include "dbg.h"
#include "idle.h"
#include "kexec.h"
#include "kmalloc.h"
#include "mm.h"
#include "pcm.h"
#include "process.h"
#include "sys_fs.h"
#include "syscall.h"
#include "terminal.h"
#include "timer.h"
#include "wm.h"

extern void program_reboot_main(void);
extern void program_poweroff_main(const char *arg);
extern void program_display_main(const char *arg);
extern void program_gfxbench_main(void);
extern void program_serial_loop_main(const char *arg);
extern void program_lsusb_main(void);
extern void program_touchpad_main(const char *arg);
extern void program_netdev_main(const char *arg);
extern void program_netmgr_main(const char *arg);
extern void program_format_main(const char *arg);
extern void program_install_main(const char *arg);
extern void program_lspci_main(const char *filter);
extern void program_peek_main(const char *arg);
extern void program_poke_main(const char *arg);



/* ---- Command registry ----
 *
 * One table drives `help` and the privileged kernel commands that the ring-3
 * terminal spawns through SYS_SPAWN_KCMD.  The ring-3 shell owns its own
 * builtins, Tab completion and PATH lookup. */

enum cmd_kind {
	CK_SPAWN = 0,        /* spawn, no arguments */
	CK_SPAWN_ARG,        /* spawn with the raw remainder of the line */
	CK_CUSTOM            /* handled by a cmd_*() handler below */
};

#define CMD_REQARG 0x01  /* the argument must be non-empty */
#define CMD_BUILTIN 0x04 /* handled inline, before the PATH lookup */

struct kcmd {
	const char *name;               /* dispatch token */
	const char *usage;              /* `help` line (and completion name) */
	unsigned char kind;
	unsigned char flags;
	void (*fn)(void);               /* spawned entry, no argument */
	void (*fn_arg)(const char *);   /* spawned entry with an argument */
	const char *fixed;              /* CK_SPAWN: fixed argument, if any */
	int (*custom)(struct term *t, const char *args);
};

/* The terminal's spawn/path helpers are defined later in this file. */

static int cmd_bootlog(struct term *t, const char *args);
static int cmd_seriallog(struct term *t, const char *args);
static int cmd_acpidump(struct term *t, const char *args);
static int cmd_ecdump(struct term *t, const char *args);
static int cmd_dbg(struct term *t, const char *args);
static int cmd_format(struct term *t, const char *args);
static int cmd_install(struct term *t, const char *args);
static int cmd_help(struct term *t, const char *args);
static int cmd_idle(struct term *t, const char *args);
static int cmd_cpufreq(struct term *t, const char *args);
static int cmd_power(struct term *t, const char *args);
static int cmd_kexec(struct term *t, const char *args);
static int cmd_keytest(struct term *t, const char *args);
static int cmd_kill(struct term *t, const char *args);
static int cmd_backlight(struct term *t, const char *args);
static int cmd_parse_hex(const char **pp, unsigned int *out);
static int cmd_pointer(struct term *t, const char *args);
static int cmd_ps(struct term *t, const char *args);
static int cmd_renice(struct term *t, const char *args);
static int cmd_sched(struct term *t, const char *args);
static int cmd_reboot(struct term *t, const char *args);
static int cmd_serial(struct term *t, const char *args);
static int cmd_sound(struct term *t, const char *args);
static int cmd_joystick(struct term *t, const char *args);

/* Table order defines the `help` layout (printed as two columns).  Ring-3
 * commands are not listed here: they are files on the PATH. */
static const struct kcmd cmds[] = {
	{ "help",       "help",                          CK_CUSTOM, CMD_BUILTIN, 0, 0, 0, cmd_help },
	{ "bootlog",    "bootlog",                       CK_CUSTOM, CMD_BUILTIN, 0, 0, 0, cmd_bootlog },
	{ "seriallog",  "seriallog save <path>|show",    CK_CUSTOM, CMD_BUILTIN, 0, 0, 0, cmd_seriallog },
	{ "acpidump",   "acpidump [dir]",                CK_CUSTOM, 0, 0, 0, 0, cmd_acpidump },
	{ "ecdump",     "ecdump [path]",                 CK_CUSTOM, 0, 0, 0, 0, cmd_ecdump },
	{ "reboot",     "reboot",                        CK_CUSTOM, 0, 0, 0, 0, cmd_reboot },
	{ "poweroff",   "poweroff",                      CK_SPAWN_ARG, 0, 0, program_poweroff_main, 0, 0 },
	{ "display",    "display [blit sw|auto]",       CK_SPAWN_ARG, 0, 0, program_display_main, 0, 0 },
	{ "gfxbench",   "gfxbench",                      CK_SPAWN, 0, program_gfxbench_main, 0, 0, 0 },
	{ "backlight",  "backlight [0-100|up|down]",     CK_CUSTOM, 0, 0, 0, 0, cmd_backlight },
	{ "sound",      "sound [info|tone <hz> [s]|volume N|stop|regs]", CK_CUSTOM, 0, 0, 0, 0, cmd_sound },
	{ "joystick",   "joystick [probe|read [n]]",      CK_CUSTOM, 0, 0, 0, 0, cmd_joystick },
	{ "pointer",    "pointer [speed|accel|scroll]", CK_CUSTOM, 0, 0, 0, 0, cmd_pointer },
	{ "keytest",    "keytest",                       CK_CUSTOM, 0, 0, 0, 0, cmd_keytest },
	{ "lsusb",      "lsusb",                         CK_SPAWN, 0, program_lsusb_main, 0, 0, 0 },
	{ "touchpad",   "touchpad [rightclick|tapclick|scroll]", CK_SPAWN_ARG, 0, 0, program_touchpad_main, 0, 0 },
	{ "netdev",     "netdev [name]",                 CK_SPAWN_ARG, 0, 0, program_netdev_main, 0, 0 },
	{ "netmgr",     "netmgr [auto on|off]",          CK_SPAWN_ARG, 0, 0, program_netmgr_main, 0, 0 },
	{ "format",     "format <device> [size] [ext4]",        CK_CUSTOM, 0, 0, 0, 0, cmd_format },
	{ "install",    "install <target> [source|self]", CK_CUSTOM, 0, 0, 0, 0, cmd_install },
	{ "lspci",      "lspci [id]",                    CK_SPAWN_ARG, 0, 0, program_lspci_main, 0, 0 },
	{ "peek",       "peek <addr> [len]",             CK_SPAWN_ARG, 0, 0, program_peek_main, 0, 0 },
	{ "poke",       "poke <addr> <val>",             CK_SPAWN_ARG, CMD_REQARG, 0, program_poke_main, 0, 0 },
	{ "ps",         "ps",                            CK_CUSTOM, 0, 0, 0, 0, cmd_ps },
	{ "sched",      "sched",                         CK_CUSTOM, 0, 0, 0, 0, cmd_sched },
	{ "power",      "power",                         CK_CUSTOM, 0, 0, 0, 0, cmd_power },
	{ "cpufreq",    "cpufreq [auto|min|max|off|n]",  CK_CUSTOM, 0, 0, 0, 0, cmd_cpufreq },
	{ "idle",       "idle [auto|hlt|c2|c1e|c3|c6]",  CK_CUSTOM, 0, 0, 0, 0, cmd_idle },
	{ "renice",     "renice <pid> <weight>",         CK_CUSTOM, CMD_REQARG, 0, 0, 0, cmd_renice },
	{ "kill",       "kill <pid>",                    CK_CUSTOM, 0, 0, 0, 0, cmd_kill },
	{ "kexec",      "kexec",                         CK_CUSTOM, 0, 0, 0, 0, cmd_kexec },
	{ "dbg",        "dbg",                           CK_CUSTOM, 0, 0, 0, 0, cmd_dbg },
	{ "serial",     "serial test",                   CK_CUSTOM, 0, 0, 0, 0, cmd_serial },
};

#define NCMDS (sizeof(cmds) / sizeof(cmds[0]))

/* Find the registry entry whose name matches the first word of the line. */


/* Split the line into the command word and the trimmed remainder. */

/* Dispatch one registry entry.  Returns 1 when the handler already printed the
 * next prompt (clear), 0 otherwise. */

/* `help`: printed as two 32-column columns so it fits the 64-column terminal
 * without scrolling. */
static void help_item_pad(const char *s)
{
	unsigned int n = 0;

	while (s[n]) {
		io_putchar(s[n]);
		n++;
	}
	while (n < 32) {
		io_putchar(' ');
		n++;
	}
}

static void help_print(void)
{
	unsigned int nitems = NCMDS;
	unsigned int half = (nitems + 1) / 2;
	unsigned int k;

	for (k = 0; k < half; k++) {
		if (k + half < nitems) {
			help_item_pad(cmds[k].usage);
			io_putstr(cmds[k + half].usage);
		} else {
			io_putstr(cmds[k].usage);
		}
		io_putchar('\n');
	}
}

/* ---- Command handlers that run inline in the terminal ---- */



/* Save the ACPI tables (DSDT, FADT and up to four SSDTs) for offline
 * analysis (acpidump).  The optional argument is the target directory,
 * default /share. */
static int cmd_acpidump(struct term *t, const char *args)
{
	int n;

	(void)t;
	n = acpi_dump_tables(*args ? args : "/share");
	if (n <= 0)
		io_putstr("acpi: no ACPI tables could be saved\n");
	else if (n > 1)
		io_putstr("acpi: done\n");
	return 0;
}

static char hex_char(unsigned int v)
{
	return "0123456789ABCDEF"[v & 0xF];
}

/* Hex-dump EC RAM 0x00..0xFF through the shared ACPI EC protocol (ecdump).
 * Without an argument the map is only printed; with a path the same text is
 * written to a file, so a serial-less board can hand it to another machine
 * (websrv, or a FAT stick through /data or a USB mount).  Read-only: the
 * ACPI EC read command must never be pointed at registers we have not
 * identified, so a failed read stops the walk instead of retrying. */
static int cmd_ecdump(struct term *t, const char *args)
{
	unsigned char *buf = (unsigned char *)mm_alloc_page();
	unsigned int reg, len = 0;
	int error = 0;

	(void)t;
	if (!buf) {
		io_putstr("ecdump: out of memory\n");
		return 0;
	}
	for (reg = 0; reg < 0x100 && !error; reg += 16) {
		unsigned int i;

		buf[len++] = hex_char(reg >> 4);
		buf[len++] = hex_char(reg);
		buf[len++] = ':';
		buf[len++] = ' ';
		for (i = 0; i < 16; i++) {
			unsigned char v;

			if (ec_read((unsigned char)(reg + i), &v) != 0) {
				error = 1;
				break;
			}
			buf[len++] = hex_char(v >> 4);
			buf[len++] = hex_char(v);
			buf[len++] = ' ';
		}
		buf[len++] = '\n';
	}
	buf[len] = '\0';
	io_putstr((const char *)buf);
	if (*args) {
		if (sys_write_file(args, buf, len) != 0)
			io_putstr("ecdump: write failed\n");
		else {
			io_putstr("ecdump: saved ");
			io_putstr(args);
			io_putchar('\n');
		}
	}
	if (error)
		io_putstr("ecdump: EC read failed (the map above is incomplete)\n");
	mm_free_page((unsigned int)buf);
	return 0;
}

/* Dump the whole boot console text captured by bootcon_puts().  The ring-3
 * terminal keeps scrollback, so no paging is needed; sleep briefly every
 * 512 bytes so the terminal can drain its tty ring while we write. */
static int cmd_bootlog(struct term *t, const char *args)
{
	const char *p;
	unsigned int len, i;

	(void)t;
	p = bootcon_log(&len);
	while (*args == ' ')
		args++;
	if (args[0] == 's' && args[1] == 'a' && args[2] == 'v' &&
	    args[3] == 'e' && (args[4] == ' ' || args[4] == '\0')) {
		const char *path = args + 4;
		int r;

		while (*path == ' ')
			path++;
		if (!*path) {
			io_putstr("bootlog: usage bootlog save <path>\n");
			return 0;
		}
		r = sys_write_file(path, p, len);
		if (r == 0)
			io_putstr("bootlog saved\n");
		else {
			io_putstr("bootlog: save failed (");
			io_puthex((unsigned int)r);
			io_putstr(")\n");
		}
		return 0;
	}

	for (i = 0; i < len; i++) {
		io_putchar(p[i]);
		if ((i & 511u) == 511u)
			process_sleep_ms(1);
	}
	if (bootcon_log_truncated())
		io_putstr("\n[boot log truncated]\n");
	return 0;
}

/* Save the always-on COM1 capture to a file, or print the newest window of
 * it on screen.  On a serial-less board, write it to the USB ESP and read it
 * from Linux after a reboot. */
static int cmd_seriallog(struct term *t, const char *args)
{
	const char *p;
	unsigned int len;

	(void)t;
	p = bootcon_serlog(&len);
	while (*args == ' ')
		args++;
	if (args[0] == 's' && args[1] == 'h' && args[2] == 'o' &&
	    args[3] == 'w' && (args[4] == ' ' || args[4] == '\0')) {
		unsigned int i = 0;

		if (bootcon_serlog_truncated())
			io_putstr("seriallog: [older bytes dropped]\n");
		while (i < len) {
			unsigned int j = i, k;

			while (j < len && p[j] != '\n')
				j++;
			for (k = i; k < j; k++)
				if (p[k] != '\r')
					io_putchar(p[k]);
			io_putchar('\n');
			i = j < len ? j + 1 : j;
		}
		return 0;
	}
	if (!(args[0] == 's' && args[1] == 'a' && args[2] == 'v' &&
	      args[3] == 'e' && (args[4] == ' ' || args[4] == '\0'))) {
		io_putstr("seriallog: usage seriallog save <path>|show\n");
		return 0;
	}
	{
		const char *path = args + 4;
		int r;

		while (*path == ' ')
			path++;
		if (!*path) {
			io_putstr("seriallog: usage seriallog save <path>\n");
			return 0;
		}
		r = sys_write_file(path, p, len);
		if (r == 0)
			io_putstr("seriallog saved\n");
		else {
			io_putstr("seriallog: save failed (");
			io_puthex((unsigned int)r);
			io_putstr(")\n");
		}
	}
	if (bootcon_serlog_truncated())
		io_putstr("seriallog: [older bytes dropped]\n");
	return 0;
}

static int cmd_dbg(struct term *t, const char *args)
{
	(void)t;
	(void)args;
	program_dbg_main();
	return 0;
}

static int cmd_format(struct term *t, const char *args)
{
	(void)t;
	program_format_main(args);
	return 0;
}

static int cmd_install(struct term *t, const char *args)
{
	(void)t;
	program_install_main(args);
	return 0;
}

/* `path` builtin: show or set the command search path. */


/* List the command files found on the search path. */
static void help_print_path(struct term *t)
{
	const char *p = t->path;

	while (*p) {
		char dir[VFS_PATH_MAX];
		unsigned int n = 0, col = 0, i;

		while (*p && *p != ':' && n + 1 < sizeof(dir))
			dir[n++] = *p++;
		dir[n] = '\0';
		if (*p == ':')
			p++;
		if (dir[0] == '\0')
			continue;

		io_putstr(dir);
		io_putstr(":\n");
		for (i = 0; ; i++) {
			struct vfs_dirent d;
			unsigned int len = 0;
			int r = vfs_list_dir(dir, i, &d);

			if (r != 1)
				break;
			if (d.is_dir)
				continue;
			while (d.name[len])
				len++;
			if (col > 0 && col + 2 + len > t->screen.cols) {
				io_putchar('\n');
				col = 0;
			}
			if (col > 0) {
				io_putstr("  ");
				col += 2;
			}
			io_putstr(d.name);
			col += len;
		}
		io_putchar('\n');
	}
}

static int cmd_help(struct term *t, const char *args)
{
	(void)args;
	io_putstr("shell builtins: cd path clear\n");
	help_print();
	help_print_path(t);
	return 0;
}

static int cmd_kexec(struct term *t, const char *args)
{
	(void)t;
	(void)args;
	if (kexec_busy) {
		io_putstr("kexec: already receiving\n");
		return 0;
	}
	kexec_busy = 1;
	if (process_create("kexec", program_kexec_main) < 0) {
		kexec_busy = 0;
		io_putstr("error: too many processes\n");
	}
	return 0;
}

static int cmd_kill(struct term *t, const char *args)
{
	unsigned int pid = 0;
	int has_digit = 0;

	(void)t;
	while (*args >= '0' && *args <= '9') {
		pid = pid * 10 + (unsigned int)(*args - '0');
		args++;
		has_digit = 1;
	}
	while (*args == ' ')
		args++;
	if (!has_digit || *args) {
		io_putstr("kill: usage kill <pid>\n");
		return 0;
	}
	if (process_kill(pid) < 0)
		io_putstr("kill: no such process\n");
	else
		io_putstr("killed\n");
	return 0;
}

static int cmd_ps(struct term *t, const char *args)
{
	(void)t;
	(void)args;
	process_ps();
	return 0;
}

static int cmd_sched(struct term *t, const char *args)
{
	(void)t;
	(void)args;
	sched_print();
	return 0;
}

static int arg_is(const char *args, const char *word)
{
	unsigned int i = 0;

	while (word[i] && args[i] == word[i])
		i++;
	return word[i] == '\0' && args[i] == '\0';
}

/* Match a leading word and hand back the rest (used by commands that take
 * an argument after the keyword). */
static int arg_word(const char *args, const char *word, const char **rest)
{
	unsigned int i = 0;

	while (word[i] && args[i] == word[i])
		i++;
	if (word[i] || (args[i] && args[i] != ' '))
		return 0;
	if (rest)
		*rest = args + i;
	return 1;
}

static int cmd_idle(struct term *t, const char *args)
{
	(void)t;
	if (!args[0] || arg_is(args, "status")) {
		io_putstr("idle ");
		io_putstr(idle_mode_name(idle_mode()));
		if (!idle_mwait_supported()) {
			int ac = power_auto_cstate();

			if (!idle_acpi_cstates())
				io_putstr(" (mwait unsupported)");
			else if (idle_mode() == IDLE_AUTO)
				io_putstr(ac >= 3 ? " (acpi c3)" :
					  ac >= 2 ? " (acpi c2)" : " (hlt)");
			else
				io_putstr(" (acpi c-states)");
		}
		io_putchar('\n');
		return 0;
	}
	if (arg_is(args, "auto")) {
		idle_set_mode(IDLE_AUTO);
		io_putstr("idle auto\n");
		return 0;
	}
	if (arg_is(args, "hlt")) {
		idle_set_mode(IDLE_C1);
		io_putstr("idle hlt\n");
		return 0;
	}
	{
		int mode = -1;

		if (arg_is(args, "c1e"))
			mode = IDLE_C1E;
		else if (arg_is(args, "c2"))
			mode = IDLE_C2;
		else if (arg_is(args, "c3"))
			mode = IDLE_C3;
		else if (arg_is(args, "c6"))
			mode = IDLE_C6;
		else if (arg_is(args, "c3ap"))
			mode = IDLE_C3_AP;
		else if (arg_is(args, "c6ap"))
			mode = IDLE_C6_AP;
		if (mode >= 0) {
			if (idle_set_mode(mode) < 0) {
				io_putstr("idle: not available on this CPU\n");
				return 0;
			}
			io_putstr("idle ");
			io_putstr(idle_mode_name(mode));
			io_putstr(" (test the keyboard; power-cycle if it hangs)\n");
			return 0;
		}
	}
	io_putstr("idle: usage idle [auto|hlt|c2|c1e|c3|c6|c3ap|c6ap]\n");
	return 0;
}

static int cmd_power(struct term *t, const char *args)
{
	(void)t;
	(void)args;
	power_print();
	return 0;
}

static void cmd_put_dec(unsigned int v)
{
	char b[12];
	int i = 0;

	if (!v) {
		io_putchar('0');
		return;
	}
	while (v) {
		b[i++] = (char)('0' + v % 10);
		v /= 10;
	}
	while (i)
		io_putchar(b[--i]);
}

static void cmd_put_hex(unsigned int v, unsigned int digits)
{
	static const char hex[] = "0123456789ABCDEF";

	while (digits) {
		digits--;
		io_putchar(hex[(v >> (digits * 4)) & 0xF]);
	}
}

static const char *cmd_raw_name(unsigned char raw)
{
	switch (raw) {
	case 0x3B: return "F1";
	case 0x3C: return "F2";
	case 0x3D: return "F3";
	case 0x3E: return "F4";
	case 0x3F: return "F5";
	case 0x40: return "F6";
	case 0x41: return "F7";
	case 0x42: return "F8";
	case 0x43: return "F9";
	case 0x44: return "F10";
	case 0x57: return "F11";
	case 0x58: return "F12";
	}
	return 0;
}

static const char *cmd_key_name(int k)
{
	switch (k) {
	case '\n':                 return "Enter";
	case '\t':                 return "Tab";
	case '\b':                 return "Backspace";
	case 0x1B:                 return "Esc";
	case IO_KEY_LEFT:          return "Left";
	case IO_KEY_RIGHT:         return "Right";
	case IO_KEY_UP:            return "Up";
	case IO_KEY_DOWN:          return "Down";
	case IO_KEY_PAGE_UP:       return "PageUp";
	case IO_KEY_PAGE_DOWN:     return "PageDown";
	case IO_KEY_HOME:          return "Home";
	case IO_KEY_END:           return "End";
	case IO_KEY_DELETE:        return "Delete";
	case IO_KEY_CTRL_LEFT:     return "Ctrl+Left";
	case IO_KEY_CTRL_RIGHT:    return "Ctrl+Right";
	case IO_KEY_CTRL_DELETE:   return "Ctrl+Delete";
	case IO_KEY_CTRL_BACKSPACE: return "Ctrl+Backspace";
	}
	return 0;
}

/* Print every raw scancode the decoder sees, including releases, E0
 * prefixes and keys that decode to 0 (the brightness/action keys). */
static int cmd_keytest(struct term *t, const char *args)
{
	struct io_keytap e;

	(void)t;
	(void)args;
	unsigned int hot_seq = 0, hot_seen = 0;
	unsigned char hot_code = 0;

	io_keytap_reset();
	io_putstr("keytest: press keys (Ctrl+C to stop; E0 = prefix)\n");
	io_putstr("keytest: EC hotkeys (the Fn row) appear as 'hotkey NN'\n");
	for (;;) {
		/* Fn keys never reach the keyboard controller: the embedded
		 * controller reports them through its GPE (see hotkey.c). */
		if (hotkey_last(&hot_code, &hot_seq) && hot_seq != hot_seen) {
			hot_seen = hot_seq;
			io_putstr("hotkey 0x");
			cmd_put_hex(hot_code, 2);
			io_putstr(" (EC query _Q");
			cmd_put_hex(hot_code, 2);
			io_putstr(")\n");
		}
		while (io_keytap_read(&e)) {
			const char *name;

			io_putstr("raw ");
			cmd_put_hex(e.raw, 2);
			io_putstr(e.ext ? " ext" : "    ");
			if (e.kind == 2)
				io_putstr(" prefix");
			else if (e.kind == 1)
				io_putstr(" break ");
			else
				io_putstr(" make  ");
			io_putstr(" -> 0x");
			cmd_put_hex((unsigned int)e.key, 4);
			name = e.kind == 0 ? cmd_key_name(e.key) : 0;
			if (name) {
				io_putstr(" (");
				io_putstr(name);
				io_putchar(')');
			} else if (e.kind == 0 && e.key >= 0x20 && e.key <= 0x7E) {
				io_putstr(" '");
				io_putchar((char)e.key);
				io_putstr("'");
			} else if (e.kind == 0 && !e.ext) {
				name = cmd_raw_name(e.raw);
				if (name) {
					io_putstr(" (");
					io_putstr(name);
					io_putchar(')');
				}
			}
			io_putchar('\n');
		}
		process_sleep_ms(20);
	}
	return 0;
}

static void backlight_print(int probe)
{
	struct backlight_status st;

	if (backlight_status(&st) != 0) {
		io_putstr("backlight: no supported panel PWM\n");
		if (probe) {
			snc_debug();
			hotkey_debug();
		}
		return;
	}
	if (probe)
		hotkey_debug();
	io_putstr("backlight: ");
	cmd_put_dec((unsigned int)st.level);
	if (st.kind == 2) {
		io_putstr("% (sony snc, level ");
		cmd_put_dec((unsigned int)st.raw_level);
		io_putstr("/8, ");
		io_putstr(st.enabled ? "enabled" : "disabled");
		io_putstr(")\n");
		return;
	}
	if (st.kind == 3) {
		io_putstr("% (nv4x gpu, raw ");
		cmd_put_dec((unsigned int)st.raw_level);
		io_putstr("/");
		cmd_put_dec(st.period);
		io_putstr(", ");
		io_putstr(st.enabled ? "enabled" : "disabled");
		io_putstr(")\n");
		return;
	}
	if (probe && st.kind == 2) {
		snc_debug();
		return;
	}
	io_putstr("% (pipe ");
	io_putstr(st.pipe ? "B" : "A");
	io_putstr(", period ");
	cmd_put_dec(st.period);
	io_putstr(", duty ");
	cmd_put_dec(st.duty);
	io_putstr(", ");
	io_putstr(st.enabled ? "enabled" : "disabled");
	io_putstr(")\n");
	if (!probe)
		return;
	io_putstr("  bar 0x");
	cmd_put_hex(st.bar, 8);
	io_putstr("\n  ctl2 A=0x");
	cmd_put_hex(st.ctl2[0], 8);
	io_putstr(" B=0x");
	cmd_put_hex(st.ctl2[1], 8);
	io_putstr("\n  ctl  A=0x");
	cmd_put_hex(st.ctl[0], 8);
	io_putstr(" B=0x");
	cmd_put_hex(st.ctl[1], 8);
	io_putchar('\n');
}

static int cmd_backlight(struct term *t, const char *args)
{
	const char *p = args;

	(void)t;
	while (*p == ' ')
		p++;
	if (!*p) {
		backlight_print(0);
		return 0;
	}
	if (arg_is(p, "probe")) {
		backlight_print(1);
		return 0;
	}
	if (arg_is(p, "up")) {
		backlight_step(1);
		backlight_print(0);
		return 0;
	}
	if (arg_is(p, "down")) {
		backlight_step(-1);
		backlight_print(0);
		return 0;
	}
	{
		unsigned int pct = 0;
		int digits = 0;

		while (*p >= '0' && *p <= '9') {
			pct = pct * 10 + (unsigned int)(*p - '0');
			p++;
			digits = 1;
		}
		while (*p == ' ')
			p++;
		if (digits && !*p) {
			backlight_set_percent((int)pct);
			backlight_print(0);
			return 0;
		}
	}
	/* Bring-up: raw SNC commands and EC registers (the panel brightness
	 * path is firmware-specific, so these are how it gets mapped). */
	if (*p == 's' && p[1] == 'n' && p[2] == 'c' && p[3] == ' ') {
		const char *a = p + 4;
		unsigned int cmd = 0, val = 0, out = 0;

		while (*a == ' ')
			a++;
		if (a[0] == 'g' && a[1] == 'e' && a[2] == 't' && a[3] == ' ') {
			a += 4;
			while (*a == ' ')
				a++;
			if (!cmd_parse_hex(&a, &cmd)) {
				io_putstr("backlight: snc get <cmd>\n");
				return 0;
			}
			if (snc_raw(cmd, 0, 0, &out) != 0)
				io_putstr("backlight: snc get failed\n");
			else {
				io_putstr("backlight: snc get 0x");
				cmd_put_hex(cmd, 2);
				io_putstr(" -> 0x");
				cmd_put_hex(out, 8);
				io_putchar('\n');
			}
			return 0;
		}
		if (a[0] == 's' && a[1] == 'e' && a[2] == 't' && a[3] == ' ') {
			a += 4;
			while (*a == ' ')
				a++;
			if (!cmd_parse_hex(&a, &cmd)) {
				io_putstr("backlight: snc set <cmd> <val>\n");
				return 0;
			}
			while (*a == ' ')
				a++;
			val = 0;
			while (*a >= '0' && *a <= '9') {
				val = val * 10 + (unsigned int)(*a - '0');
				a++;
			}
			if (snc_raw(cmd, 1, val, &out) != 0)
				io_putstr("backlight: snc set failed\n");
			else {
				io_putstr("backlight: snc set 0x");
				cmd_put_hex(cmd, 2);
				io_putstr(" -> 0x");
				cmd_put_hex(out, 8);
				io_putchar('\n');
			}
			return 0;
		}
	}
	if (p[0] == 'e' && p[1] == 'c' && p[2] == ' ') {
		const char *a = p + 3;
		unsigned int reg = 0, val = 0;
		unsigned char v;

		while (*a == ' ')
			a++;
		if (!cmd_parse_hex(&a, &reg) || reg > 0xFFu) {
			io_putstr("backlight: ec <reg> [val]  (hex reg, dec val)\n");
			return 0;
		}
		while (*a == ' ')
			a++;
		if (*a) {
			while (*a >= '0' && *a <= '9') {
				val = val * 10 + (unsigned int)(*a - '0');
				a++;
			}
			if (ec_write((unsigned char)reg, (unsigned char)val) != 0) {
				io_putstr("backlight: ec write failed\n");
				return 0;
			}
		}
		if (ec_read((unsigned char)reg, &v) != 0) {
			io_putstr("backlight: ec read failed\n");
			return 0;
		}
		io_putstr("backlight: ec 0x");
		cmd_put_hex(reg, 2);
		io_putstr(" = 0x");
		cmd_put_hex(v, 2);
		io_putchar('\n');
		return 0;
	}
	io_putstr("backlight: usage backlight [0-100|up|down|probe|snc get|set|ec]\n");
	return 0;
}

/* Sound: bring-up and quick checks for the PCM device.  `tone` synthesises a
 * sine through the ring (or the PC speaker) and blocks until it has played,
 * which is how the codec/DMA path is verified on a serial-less board. */
static void joy_put_axis(const struct joystick_state *st, unsigned int i)
{
	if (!(st->present_mask & (1u << i))) {
		io_putchar('-');
		return;
	}
	cmd_put_dec(st->axis_us[i]);
	io_putstr("us");
}

static void joy_print_sample(const struct joystick_state *st)
{
	/* Microsoft SideWinder Standard (part 96679) wiring: X on axis 0,
	 * Y on axis 1, throttle on axis 3 (axis 2 unused), trigger/thumb
	 * buttons on port bits 4/5 -> buttons bits 0/1.  The analog map is
	 * 0x003b (axes 0,1,3 + buttons A,B). */
	io_putstr("joystick: X=");
	joy_put_axis(st, 0);
	io_putstr(" Y=");
	joy_put_axis(st, 1);
	io_putstr(" throttle=");
	joy_put_axis(st, 3);
	io_putstr(" buttons=0x");
	cmd_put_hex(st->buttons, 1);
	io_putstr(" (trigger ");
	cmd_put_dec(st->buttons & 1u);
	io_putstr(", thumb ");
	cmd_put_dec((st->buttons >> 1) & 1u);
	io_putstr(")");
	if (!st->present_mask)
		io_putstr(" (no axis pulses)");
	io_putchar('\n');
}

static int cmd_joystick(struct term *t, const char *args)
{
	struct joystick_state st;
	const char *rest = 0;
	unsigned int count = 1, i;

	(void)t;
	if (gameport_init() != 0 || !gameport_present()) {
		io_putstr("joystick: no gameport\n");
		return 0;
	}
	if (arg_word(args, "read", &rest)) {
		count = 10;
		if (rest) {
			unsigned int v = 0, digits = 0;

			while (*rest == ' ')
				rest++;
			while (*rest >= '0' && *rest <= '9') {
				v = v * 10u + (unsigned int)(*rest++ - '0');
				digits = 1;
			}
			if (digits)
				count = v;
		}
		if (count < 1)
			count = 1;
		if (count > 100)
			count = 100;
	} else if (*args && !arg_is(args, "probe")) {
		io_putstr("joystick: usage joystick [probe|read [n]]\n");
		return 0;
	}
	io_putstr("joystick: gameport 0x");
	cmd_put_hex(gameport_io(), 3);
	io_putchar('\n');
	for (i = 0; i < count; i++) {
		joystick_read(&st);
		joy_print_sample(&st);
		if (i + 1 < count)
			process_sleep_ms(100);
	}
	return 0;
}

static int cmd_sound(struct term *t, const char *args)
{
	struct sys_audio_info info;
	const char *p = args;

	(void)t;
	while (*p == ' ')
		p++;
	if (!*p || arg_is(p, "info")) {
		if (!pcm_info(&info) || !info.caps) {
			io_putstr("sound: no playback device\n");
			return 0;
		}
		io_putstr("sound: ");
		io_putstr(info.name);
		io_putstr((info.caps & SYS_AUDIO_CAP_PCM16) ? " pcm16" : " tone");
		io_putstr(" rate ");
		cmd_put_dec(info.rate);
		io_putstr(" volume ");
		cmd_put_dec(info.volume);
		io_putstr(" ring ");
		cmd_put_dec(info.ring);
		io_putstr(" played ");
		cmd_put_dec(info.played);
		io_putstr(" underruns ");
		cmd_put_dec(info.underruns);
		io_putchar('\n');
		return 0;
	}
	if (arg_is(p, "regs")) {
		if (audio_active() && audio_active()->dump)
			audio_active()->dump();
		else
			io_putstr("sound: no device\n");
		return 0;
	}
	if (arg_is(p, "stop")) {
		pcm_stop(current_proc()->pid);
		io_putstr("sound: stopped\n");
		return 0;
	}
	if (arg_word(p, "volume", &p)) {
		unsigned int pct = 0, digits = 0;

		while (*p == ' ')
			p++;
		while (*p >= '0' && *p <= '9') {
			pct = pct * 10 + (unsigned int)(*p++ - '0');
			digits = 1;
		}
		if (!digits) {
			io_putstr("sound: volume <0-100>\n");
			return 0;
		}
		pct = (unsigned int)pcm_volume((int)pct);
		io_putstr("sound: volume ");
		cmd_put_dec(pct);
		io_putchar('\n');
		return 0;
	}
	if (arg_word(p, "tone", &p)) {
		unsigned int hz = 0, secs = 0, digits = 0, frac = 0, scale = 1;
		int r;

		while (*p == ' ')
			p++;
		while (*p >= '0' && *p <= '9') {
			hz = hz * 10 + (unsigned int)(*p++ - '0');
			digits = 1;
		}
		if (!digits) {
			io_putstr("sound: tone <hz> [seconds]\n");
			return 0;
		}
		digits = 0;
		while (*p == ' ')
			p++;
		while (*p >= '0' && *p <= '9') {
			secs = secs * 10 + (unsigned int)(*p++ - '0');
			digits = 1;
		}
		if (*p == '.') {
			p++;
			while (*p >= '0' && *p <= '9' && scale < 1000) {
				frac = frac * 10 + (unsigned int)(*p++ - '0');
				scale *= 10;
			}
		}
		if (!digits)
			secs = 1;
		{
			unsigned int ms = secs * 1000 + frac * 1000 / scale;

			r = pcm_tone(current_proc()->pid, hz, ms);
		}
		if (r < 0) {
			io_putstr("sound: tone failed\n");
			return 0;
		}
		io_putstr("sound: tone ");
		cmd_put_dec(hz);
		io_putstr(" Hz done\n");
		return 0;
	}
	io_putstr("sound: usage sound [info|tone <hz> [s]|volume N|stop|regs]\n");
	return 0;
}

/* Pointer speed/acceleration/scroll settings: the same struct the Settings
 * app edits, so a serial-less board can be driven from telnetd while the
 * input path is being brought up.  Changes are not persisted. */
static unsigned int pointer_dec(const char **pp)
{
	const char *p = *pp;
	unsigned int v = 0;

	while (*p >= '0' && *p <= '9')
		v = v * 10 + (unsigned int)(*p++ - '0');
	*pp = p;
	return v;
}

static void pointer_print(void)
{
	struct wm_prefs p;
	unsigned int speed, mode;

	if (wm_server_prefs_get(&p) != 0) {
		io_putstr("pointer: no preferences\n");
		return;
	}
	speed = p.ptr_speed ? p.ptr_speed : PTR_SPEED_DEF;
	mode = p.ptr_scroll & 3u;
	io_putstr("pointer: ");
	cmd_put_dec(speed / 16u);
	io_putchar('.');
	cmd_put_dec((speed % 16u) * 10u / 16u);
	io_putstr("x accel ");
	cmd_put_dec(p.ptr_accel);
	io_putstr(" scroll ");
	io_putstr(mode == PTR_SCROLL_TWOFINGER ? "two-finger" : "off");
	io_putstr(p.ptr_scroll & PTR_SCROLL_NATURAL ? " natural" :
						     " traditional");
	io_putchar('\n');
}

static int cmd_pointer(struct term *t, const char *args)
{
	const char *p = args;
	struct wm_prefs prefs;
	unsigned int v;

	(void)t;
	while (*p == ' ')
		p++;
	if (!*p) {
		pointer_print();
		return 0;
	}
	if (wm_server_prefs_get(&prefs) != 0) {
		pointer_print();
		return 0;
	}
	if (arg_word(p, "speed", &p)) {
		while (*p == ' ')
			p++;
		v = pointer_dec(&p);
		if (v < PTR_SPEED_MIN)
			v = PTR_SPEED_MIN;
		if (v > PTR_SPEED_MAX)
			v = PTR_SPEED_MAX;
		prefs.ptr_speed = v;
	} else if (arg_word(p, "accel", &p)) {
		while (*p == ' ')
			p++;
		v = pointer_dec(&p);
		if (v > PTR_ACCEL_MAX)
			v = PTR_ACCEL_MAX;
		prefs.ptr_accel = v;
	} else if (arg_word(p, "scroll", &p)) {
		while (*p == ' ')
			p++;
		if (arg_is(p, "off"))
			prefs.ptr_scroll &= PTR_SCROLL_NATURAL;
		else if (arg_is(p, "two"))
			prefs.ptr_scroll = (prefs.ptr_scroll &
					    PTR_SCROLL_NATURAL) | PTR_SCROLL_TWOFINGER;
		else if (arg_is(p, "natural"))
			prefs.ptr_scroll ^= PTR_SCROLL_NATURAL;
		else {
			io_putstr("pointer: scroll off|two|natural\n");
			return 0;
		}
	} else {
		io_putstr("pointer: [speed <4-48>|accel <0-10>|"
			  "scroll off|two|natural]\n");
		return 0;
	}
	wm_server_prefs_set(&prefs);
	pointer_print();
	return 0;
}

/* Parse a hexadecimal number (optional 0x prefix) and advance the cursor. */
static int cmd_parse_hex(const char **pp, unsigned int *out)
{
	const char *p = *pp;
	unsigned int v = 0, n = 0;

	if (p[0] == '0' && (p[1] == 'x' || p[1] == 'X'))
		p += 2;
	for (;; p++, n++) {
		unsigned int d;

		if (*p >= '0' && *p <= '9')
			d = (unsigned int)(*p - '0');
		else if (*p >= 'a' && *p <= 'f')
			d = (unsigned int)(*p - 'a' + 10);
		else if (*p >= 'A' && *p <= 'F')
			d = (unsigned int)(*p - 'A' + 10);
		else
			break;
		v = (v << 4) | d;
	}
	*pp = p;
	*out = v;
	return n != 0;
}

static int cmd_cpufreq(struct term *t, const char *args)
{
	(void)t;
	power_cpufreq_command(args);
	return 0;
}

static int cmd_renice(struct term *t, const char *args)
{
	unsigned int pid = 0, weight = 0;
	int have_pid = 0, have_weight = 0;

	(void)t;
	while (*args >= '0' && *args <= '9') {
		pid = pid * 10 + (unsigned int)(*args - '0');
		args++;
		have_pid = 1;
	}
	while (*args == ' ')
		args++;
	while (*args >= '0' && *args <= '9') {
		weight = weight * 10 + (unsigned int)(*args - '0');
		args++;
		have_weight = 1;
	}
	while (*args == ' ')
		args++;
	if (!have_pid || !have_weight || *args ||
	    weight < 1 || weight > SCHED_WEIGHT_MAX) {
		io_putstr("renice: usage renice <pid> <1..16>\n");
		return 0;
	}
	if (process_set_weight(pid, weight) < 0)
		io_putstr("renice: no such process\n");
	else
		io_putstr("weight changed\n");
	return 0;
}

static int cmd_reboot(struct term *t, const char *args)
{
	(void)t;
	(void)args;
	program_reboot_main();
	return 0;
}

static int cmd_serial(struct term *t, const char *args)
{
	(void)t;
	if (args[0] == 't' && args[1] == 'e' && args[2] == 's' && args[3] == 't' &&
	    args[4] == '\0') {
		if (process_create_arg("serial_loop", program_serial_loop_main, "test") < 0)
			io_putstr("error: too many processes\n");
	} else {
		io_putstr("serial: usage serial test\n");
	}
	return 0;
}

struct kcmd_ctx {
	char name[16];
	char args[VFS_PATH_MAX];
};

static const struct kcmd *kcmd_find(const char *name)
{
	unsigned int i;

	for (i = 0; i < NCMDS; i++)
		if (cmds[i].name[0] == name[0]) {
			unsigned int j = 0;
			while (cmds[i].name[j] && name[j] && cmds[i].name[j] == name[j])
				j++;
			if (!cmds[i].name[j] && !name[j])
				return &cmds[i];
		}
	return 0;
}

static void kcmd_entry(void *arg)
{
	struct kcmd_ctx *ctx = (struct kcmd_ctx *)arg;
	const struct kcmd *c = kcmd_find(ctx->name);

	if (c) {
		if (c->kind == CK_CUSTOM) {
			struct term *t = (struct term *)mm_alloc_pages(2);
			unsigned int i;

			if (!t) {
				io_putstr("kcmd: out of memory\n");
			} else {
				unsigned char *p = (unsigned char *)t;

				for (i = 0; i < 2 * PAGE_SIZE; i++)
					p[i] = 0;
				/* Kernel-command output has no cell screen; help uses
				 * this width to lay out its columns on the tty. */
				t->screen.cols = 64;
				t->screen.rows = 32;
				for (i = 0; i + 1 < sizeof(t->cwd) &&
					    current_proc()->cwd[i]; i++)
					t->cwd[i] = current_proc()->cwd[i];
				t->cwd[i] = '\0';
				{
					const char *def = "/ramfs/bin";
					for (i = 0; def[i] && i + 1 < sizeof(t->path); i++)
						t->path[i] = def[i];
					t->path[i] = '\0';
				}
				c->custom(t, ctx->args);
				mm_free_page((unsigned int)t);
				mm_free_page((unsigned int)t + PAGE_SIZE);
			}
		} else if (c->kind == CK_SPAWN) {
			if (c->fixed)
				c->fn_arg(c->fixed);
			else
				c->fn();
		} else if (c->kind == CK_SPAWN_ARG) {
			c->fn_arg(ctx->args);
		}
	} else {
		io_putstr(ctx->name);
		io_putstr(": no such kernel command\n");
	}
	kfree(ctx);
	process_exit();
}

int term_kcmd_spawn(const char *name, const char *args, unsigned int tty)
{
	const struct kcmd *c = kcmd_find(name);
	struct kcmd_ctx *ctx;
	unsigned int i;
	int pid;

	if (!c || ((c->flags & CMD_BUILTIN) && c->custom != cmd_help &&
		   c->custom != cmd_bootlog &&
		   c->custom != cmd_seriallog))
		return -1;
	ctx = (struct kcmd_ctx *)kmalloc(sizeof(*ctx));
	if (!ctx)
		return -1;
	for (i = 0; i + 1 < sizeof(ctx->name) && name[i]; i++)
		ctx->name[i] = name[i];
	ctx->name[i] = '\0';
	for (i = 0; i + 1 < sizeof(ctx->args) && args[i]; i++)
		ctx->args[i] = args[i];
	ctx->args[i] = '\0';
	pid = process_create_ptr("kcmd", kcmd_entry, ctx);
	if (pid < 0) {
		kfree(ctx);
		return -1;
	}
	if (tty)
		process_set_tty((unsigned int)pid, (int)tty);
	return pid;
}

