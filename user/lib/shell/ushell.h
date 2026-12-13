/* Shared shell core for the windowed terminal and the telnet server.
 *
 * ushell owns the input line, cursor, history, completion, the builtins and
 * command execution.  A host supplies input keys and an output sink through
 * struct ushell_io; it keeps its own presentation (canvas rows, TCP socket).
 */
#ifndef USHELL_H
#define USHELL_H

/* The line buffer caps the command name plus its single argument string. */
#define USHELL_LINE_MAX 512
#define USHELL_HIST_MAX 16
/* Must match VFS_PATH_MAX (kernel/vfs.h): hosts keep no kernel headers. */
#define USHELL_PATH_MAX 256
#define USHELL_PATH_DEFAULT "/ramfs/bin:/share/bin"

/* Keys above ASCII, mirrored from the kernel's IO_KEY_* so that telnetd does
 * not have to include kernel headers. */
#define USHELL_KEY_LEFT        0x100
#define USHELL_KEY_RIGHT       0x101
#define USHELL_KEY_UP          0x102
#define USHELL_KEY_DOWN        0x103
#define USHELL_KEY_PAGE_UP     0x104
#define USHELL_KEY_PAGE_DOWN   0x105
#define USHELL_KEY_HOME        0x106
#define USHELL_KEY_END         0x107
#define USHELL_KEY_DELETE      0x108

struct ushell;

struct ushell_io {
	/* Block up to timeout_ms for one key.  Returns 0 on timeout, a byte or
	 * USHELL_KEY_*, and -1 when the session is gone. */
	int (*getkey)(void *ctx, unsigned int timeout_ms);
	void (*putc)(void *ctx, char c);
	/* Optional; putc is used when NULL. */
	void (*puts)(void *ctx, const char *s);
	/* Redraw the editable line; cur is the caret index (0..len). */
	void (*show_line)(void *ctx, const char *line, unsigned int len,
			  unsigned int cur);
	/* Write the prompt for cwd and anchor the host's line origin. */
	void (*prompt)(void *ctx, const char *cwd);
	/* Clear screen/scrollback (the `clear` builtin). */
	void (*clear)(void *ctx);
	/* Deliver a child's output and let the host render.  pid/tty are 0 for
	 * an idle tick with no child.  Returns 0, -1 session gone (the shell
	 * kills the child) or -2 the NIC was taken (the child owns it: the
	 * host keeps the tty and the shell stops). */
	int (*pump)(void *ctx, int pid, int tty);
	/* A scroll key that arrived while a child ran; optional. */
	void (*busy_key)(void *ctx, int key);
	/* Why `name` may not run here, or NULL.  Also filters completion. */
	const char *(*denied)(void *ctx, const char *name);
	/* Text printed after the kernel `help` child exits; optional. */
	const char *(*help_extra)(void *ctx);
	/* The tty a command's output goes to (term: its own, telnetd: a
	 * private SYS_TTY_ALLOC).  tty_open <= 0 aborts the command. */
	int (*tty_open)(void *ctx);
	void (*tty_close)(void *ctx, int tty);
	/* Columns for the completion list. */
	unsigned int (*width)(void *ctx);
	/* 1: ^D ends the session (telnetd). */
	int ctrl_d_eof;
};

struct ushell {
	const struct ushell_io *io;
	void *ctx;
	char line[USHELL_LINE_MAX];
	unsigned int len, cur;
	char hist[USHELL_HIST_MAX][USHELL_LINE_MAX];
	unsigned int hist_count, hist_next, hist_browse;
	char cwd[USHELL_PATH_MAX];
	char path[USHELL_PATH_MAX];
	int pushback[8];
	unsigned int pb_len;
};

/* Loads the process cwd, the default PATH and clears the history. */
void ushell_init(struct ushell *sh, const struct ushell_io *io, void *ctx);

/* Prompt/read/execute/wait until the session ends.  Returns 0 for the `exit`
 * builtin, 1 for EOF/^D or a closed session, -2 when a command took the NIC
 * (the caller must not kill it). */
int ushell_run(struct ushell *sh);

#endif /* USHELL_H */
