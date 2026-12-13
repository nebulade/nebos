/* telnetd: a plain TCP command shell.
 *
 * The TCP stack stays in the kernel (tcp.c/sys_net.c).  This command listens
 * on port 23 as a *shared* listener: it does not take the raw NIC lease, so
 * the browser, curl, DHCP and the netkexec watcher keep working while it is
 * up.  A packet-level command that needs the receiver closes every listener
 * -- the session too -- and this loop re-listens after that raw owner
 * released the NIC.  websrv is no longer such a command (it is a shared
 * listener too), but starting a second one here would just wait for port
 * 8080, so it stays refused.
 *
 * The protocol is raw lines with minimal telnet IAC handling: telnetd offers
 * IAC WILL ECHO at connect and redraws the edited line itself, so a stock
 * telnet client turns off its own tty echo (which printed a literal ^M for
 * the CR of an empty line).  `telnetd 23 raw` skips the offer for nc/scripts,
 * but the line is still echoed and the caret placed (IAC SB NAWS supplies the
 * width when the client sends it).  One command per line and output converted
 * from LF to CRLF; IAC sequences are filtered so they never reach the line
 * editor.
 *
 * The editor is the shared shell core (user/lib/shell/ushell.c, see
 * ushell.h): telnetd supplies the socket/IAC/CRLF layer, the deny lists and a
 * private tty per command, and the shell supplies Tab completion, history,
 * caret editing, the builtins and PATH dispatch.  ESC sequences are decoded
 * here into the shell's key codes.  A command's output is streamed from its
 * tty ring to the socket; Ctrl-C (0x03) while it runs kills its subtree.
 * There is no stdin (NebOS ttys are output-only), so interactive full-screen
 * commands and GUI apps are refused; this is a command shell.
 *
 * No authentication: this is a trusted-LAN management service, like websrv.
 * It holds local-equivalent privileges (format, install, reboot, ...).
 */

#include "ucmd_lib.h"
#include "ushell.h"

#include <string.h>

#define PORT_DEFAULT   23u
#define IO_CHUNK       1024u
#define ACCEPT_SLEEP   25u

/* Input bytes stealed ahead (typed while a command ran, or a burst the
 * client sent in one segment). */
static unsigned char inbuf[128];
static unsigned int in_len, in_pos;
/* A CRLF client sends "\r\n"; the CR ends the line, so the LF of the next
 * read must be swallowed instead of producing an empty command. */
static int swallow_lf;

static unsigned char outbuf[2 * IO_CHUNK];
static unsigned int out_len;
static int last_was_cr;
static int last_was_nl;
/* telnetd 23 raw: no IAC WILL ECHO, so nc/scripts see no protocol bytes. */
static int raw_mode;

struct tn_ctx {
	char cwd[USHELL_PATH_MAX];
	unsigned int last_input;    /* u_ticks_ms() of the last input byte */
	unsigned int last_len, last_cur;
	int busy;                   /* a command runs: no idle timeout */
	int fresh;                  /* the prompt was just written */
};

#define TN_IDLE_MS (15u * 60u * 1000u)
#define TN_WIDTH   80u

/* Commands that would open a window on the physical screen or block on the
 * local keyboard/serial.  Everything else is reachable. */
static const char *const denied_ui[] = {
	"dbg", "keytest", "edit", "top",
	"files", "textedit", "browser", "gallery", "view", "chat",
	"settings", "netmenu", "disks", "process", "bootscan",
	"clock", "colors", "settime", "wm", "term",
	0
};

/* Packet-level commands take the raw NIC receiver, which would close this
 * session (and eat its frames) mid-command.  Run them from the local
 * terminal.  websrv is a shared listener now, but a second instance would
 * just wait for port 8080 (the autostarted service owns it), so it stays
 * refused here. */
static const char *const denied_net[] = {
	"ping", "host", "netrecv", "netsend", "pong", "netloop",
	"websrv", "netreset", "dhcp",
	0
};

/* ---- output ---- */

static int send_bytes(const void *p, unsigned int n)
{
	return u_tcp_srv_send(p, n);
}

/* Send text with LF turned into CRLF.  A raw socket has no ONLCR, so without
 * this every line of command output staircases on the client's terminal.
 * Returns 0 or the negative TCP error (-4: a raw command took the NIC). */
static int send_text(const char *p, unsigned int n)
{
	unsigned int i;
	int r;

	for (i = 0; i < n; i++) {
		char c = p[i];

		if (c == '\n' && !last_was_cr)
			outbuf[out_len++] = '\r';
		outbuf[out_len++] = c;
		last_was_cr = (c == '\r');
		last_was_nl = (c == '\n');
		if (out_len >= sizeof(outbuf) - 2) {
			r = send_bytes(outbuf, out_len);
			if (r < 0)
				return r;
			out_len = 0;
		}
	}
	if (out_len) {
		r = send_bytes(outbuf, out_len);
		if (r < 0)
			return r;
		out_len = 0;
	}
	return 0;
}

static int send_str(const char *s)
{
	return send_text(s, (unsigned int)strlen(s));
}

/* ---- input ---- */

/* Telnet option bytes.  At connect we offer to echo (IAC WILL ECHO): a stock
 * telnet client then turns off its own tty echo, which is what printed the
 * literal "^M" when the terminal echoed the CR of an empty line.  We echo the
 * edited line ourselves in every mode, so `nc`/`raw` sessions see the line
 * and the caret as well; a client that keeps its local echo just gets its
 * character overdrawn by the next redraw of the whole line.  IAC DO NAWS
 * asks for the window width, which the caret placement uses.  Incoming
 * option sequences are always filtered so they never reach the line editor
 * (IAC DO SUPPRESS-GO-AHEAD contains 0x03, which looks like Ctrl-C). */
#define IAC       0xFF
#define IAC_SE    0xF0
#define IAC_SB    0xFA
#define IAC_WILL  0xFB
#define IAC_WONT  0xFC
#define IAC_DO    0xFD
#define IAC_ECHO  0x01
#define IAC_SGA   0x03
#define IAC_NAWS  0x1F
#define IAC_DONT  0xFE

static int iac_state;
static unsigned char iac_verb;
/* 1 when the client accepted our IAC WILL ECHO (incremental echo then). */
static int server_echo;
/* Client window width from IAC SB NAWS, 80 until the client says otherwise. */
static unsigned int client_cols = 80;
/* SB option and its first data bytes (NAWS is four: width and height). */
static unsigned char sb_opt;
static unsigned char sb_data[4];
static unsigned int sb_len;

static void send_iac(unsigned char verb, unsigned char option)
{
	unsigned char b[3];

	b[0] = IAC;
	b[1] = verb;
	b[2] = option;
	send_bytes(b, 3);
}

/* Offer server echo and go-ahead suppression.  Compliant clients reply
 * IAC DO ECHO and stop echoing locally. */
static void negotiate_start(void)
{
	server_echo = 0;
	client_cols = 80;
	send_iac(IAC_WILL, IAC_ECHO);
	send_iac(IAC_WILL, IAC_SGA);
	send_iac(IAC_DO, IAC_SGA);
	send_iac(IAC_DO, IAC_NAWS);
}

/* One raw byte, waiting up to `timeout_ms` for it.  Returns the byte, -1 on
 * timeout, -2 when the peer closed/reset the connection, -4 when a raw
 * command took the NIC (the listener is gone until it finishes). */
static int raw_byte(int timeout_ms)
{
	int r;

	if (in_pos < in_len)
		return inbuf[in_pos++];
	r = u_tcp_srv_recv(inbuf, sizeof(inbuf) - 1, (unsigned int)timeout_ms);
	if (r == -1)
		return -1;
	if (r == 0)
		return -2;
	if (r < 0)
		return r;
	in_len = (unsigned int)r;
	in_pos = 0;
	return inbuf[in_pos++];
}

/* One application byte: IAC commands/subnegotiations are consumed (and the
 * client's option offers answered), never returned. */
static int tn_app_byte(int timeout_ms)
{
	for (;;) {
		int c = raw_byte(timeout_ms);

		if (c < 0)
			return c;
		switch (iac_state) {
		case 0:
			if (c == IAC) {
				iac_state = 1;
				continue;
			}
			return c;
		case 1:                 /* after IAC */
			if (c == IAC) {     /* escaped 0xFF */
				iac_state = 0;
				return IAC;
			}
			if (c == 0xF4) {    /* IAC IP: interrupt as Ctrl-C */
				iac_state = 0;
				return 0x03;
			}
			if (c == IAC_WILL || c == IAC_WONT ||
			    c == IAC_DO || c == IAC_DONT) {
				iac_verb = (unsigned char)c;
				iac_state = 2;
				continue;
			}
			if (c == IAC_SB) {
				iac_state = 3;
				sb_opt = 0;
				sb_len = 0;
				continue;
			}
			iac_state = 0;      /* NOP, GA, DM, AYT, SE, ... */
			continue;
		case 2:                 /* option of WILL/WONT/DO/DONT */
			iac_state = 0;
			if (iac_verb == IAC_WILL) {
				/* The client offers an option (e.g. ECHO
				 * for local echo): accept it. */
				send_iac(IAC_DO, (unsigned char)c);
				if (c == IAC_ECHO)
					server_echo = 0;
			} else if (iac_verb == IAC_DO) {
				if (c == IAC_ECHO) {
					/* Accepted our echo offer. */
					server_echo = 1;
					send_iac(IAC_WILL, (unsigned char)c);
				} else if (c == IAC_SGA) {
					send_iac(IAC_WILL, (unsigned char)c);
				} else {
					send_iac(IAC_WONT, (unsigned char)c);
				}
			} else if (c == IAC_ECHO) {
				/* WONT/DONT ECHO: the client keeps or
				 * drops local echo; we do not echo. */
				server_echo = 0;
			}
			continue;
		case 3:                 /* inside IAC SB ... */
			if (c == IAC) {
				iac_state = 4;
				continue;
			}
			if (!sb_len)
				sb_opt = (unsigned char)c;
			else if (sb_opt == IAC_NAWS && sb_len - 1 < sizeof(sb_data))
				sb_data[sb_len - 1] = (unsigned char)c;
			sb_len++;
			continue;
		case 4:                 /* after IAC inside SB */
			if (c == IAC_SE) {
				if (sb_opt == IAC_NAWS && sb_len >= 3) {
					unsigned int w = ((unsigned int)sb_data[0] << 8) |
							 sb_data[1];

					if (w >= 20 && w <= 500)
						client_cols = w;
				}
				iac_state = 0;
				continue;
			}
			iac_state = 3;      /* escaped 0xFF data */
			continue;
		}
		iac_state = 0;
	}
}

/* ---- command execution ---- */

static int in_list(const char *name, const char *const *list)
{
	unsigned int i;

	for (i = 0; list[i]; i++)
		if (strcmp(name, list[i]) == 0)
			return 1;
	return 0;
}

/* ---- session ---- */

/* ---- Shared shell host ---- */

/* One key: telnet IAC bytes are consumed by tn_app_byte, CRLF is normalised,
 * and ESC [ / ESC O sequences are mapped to the shell's key codes. */
static int tn_esc(void)
{
	int c = raw_byte(40);
	int num = 0;

	if (c != '[' && c != 'O')
		return 0;
	for (;;) {
		c = raw_byte(40);
		if (c < 0)
			return 0;
		if (c >= '0' && c <= '9') {
			num = num * 10 + (c - '0');
			continue;
		}
		if (c == ';') {
			num = 0;
			continue;
		}
		break;
	}
	switch (c) {
	case 'A': return USHELL_KEY_UP;
	case 'B': return USHELL_KEY_DOWN;
	case 'C': return USHELL_KEY_RIGHT;
	case 'D': return USHELL_KEY_LEFT;
	case 'H': return USHELL_KEY_HOME;
	case 'F': return USHELL_KEY_END;
	case '~':
		switch (num) {
		case 1:
		case 7:
			return USHELL_KEY_HOME;
		case 4:
		case 8:
			return USHELL_KEY_END;
		case 3:
			return USHELL_KEY_DELETE;
		}
		return 0;
	}
	return 0;
}

static int tn_getkey(void *ctx, unsigned int timeout_ms)
{
	struct tn_ctx *c = ctx;

	for (;;) {
		int b = tn_app_byte((int)timeout_ms);

		if (b == -1) {
			if (!c->busy &&
			    (unsigned int)(u_ticks_ms() - c->last_input) >=
				    TN_IDLE_MS) {
				send_str("\r\nidle timeout\r\n");
				return -1;
			}
			return 0;
		}
		if (b < 0)
			return -1;
		c->last_input = u_ticks_ms();
		if (b == '\n' && swallow_lf) {
			swallow_lf = 0;
			continue;
		}
		if (b == '\r' || b == '\n') {
			swallow_lf = (b == '\r');
			return '\n';
		}
		if (b == 0x1b)
			return tn_esc();
		if (b == 0x7f || b == 0x08)
			return 0x7f;
		return b;
	}
}

static void tn_putc(void *ctx, char ch)
{
	(void)ctx;
	send_text(&ch, 1);
}

static void tn_puts(void *ctx, const char *s)
{
	(void)ctx;
	send_str(s);
}

static void tn_prompt(void *ctx, const char *cwd)
{
	struct tn_ctx *c = ctx;

	strlcpy(c->cwd, cwd, sizeof(c->cwd));
	c->busy = 0;
	c->last_len = 0;
	c->last_cur = 0;
	c->fresh = 1;
	send_str("[");
	send_str(cwd);
	send_str("]> ");
}

/* One unsigned decimal, for the escape sequences below (no stdio here). */
static void tn_send_num(unsigned int n)
{
	char b[8];
	unsigned int i = 0;

	if (!n) {
		send_bytes("0", 1);
		return;
	}
	while (n) {
		b[i++] = (char)('0' + n % 10);
		n /= 10;
	}
	while (i)
		send_bytes(&b[--i], 1);
}

/* Move the client's cursor from the end of the written line back to the
 * caret.  It assumes the line wraps at the NAWS width (80 without it).  After
 * writing the text the cursor sits on the last character's cell, so the row
 * is that character's row, not the next one (terminals defer the wrap). */
static void tn_cursor_to(const struct tn_ctx *c, unsigned int cur,
			 unsigned int n)
{
	unsigned int w = client_cols ? client_cols : TN_WIDTH;
	unsigned int plen = (unsigned int)strlen(c->cwd) + 4; /* "[" cwd "]> " */
	unsigned int er = n ? (plen + n - 1) / w : 0;
	unsigned int tr = (plen + cur) / w;
	unsigned int tc = (plen + cur) % w;

	if (er > tr) {
		send_str("\x1b[");
		tn_send_num(er - tr);
		send_bytes("A", 1);
	}
	if (tc) {
		send_str("\x1b[");
		tn_send_num(tc + 1);
		send_bytes("G", 1);
	} else {
		send_bytes("\r", 1);
	}
}

static void tn_show_line(void *ctx, const char *b, unsigned int n,
			 unsigned int cur)
{
	struct tn_ctx *c = ctx;

	/* The shell clears the line right after the prompt was written. */
	if (c->fresh && n == 0) {
		c->fresh = 0;
		return;
	}
	c->fresh = 0;
	/* The line is echoed in every mode: `nc` and `raw` clients see it too.
	 * A client that accepted WILL ECHO gets only the appended character;
	 * one that kept its local echo is overdrawn by the full redraw. */
	if (server_echo && n == c->last_len + 1 && cur == n &&
	    c->last_cur == c->last_len) {
		char ch = b[n - 1];

		send_bytes(&ch, 1);
	} else {
		send_str("\r[");
		send_str(c->cwd);
		send_str("]> ");
		send_text(b, n);
		send_str("\x1b[J");
	}
	c->last_len = n;
	c->last_cur = cur;
	if (cur < n)
		tn_cursor_to(c, cur, n);
}

static void tn_clear(void *ctx)
{
	(void)ctx;
	send_str("\x1b[2J\x1b[H");
}

static int tn_pump(void *ctx, int pid, int tty)
{
	struct tn_ctx *c = ctx;
	unsigned char buf[IO_CHUNK];

	c->busy = pid > 0;
	if (tty <= 0)
		return 0;
	for (;;) {
		int n = u_tty_read(tty, (char *)buf, sizeof(buf));

		if (n > 0) {
			int e = send_text((char *)buf, (unsigned int)n);

			if (e == -4)
				return -2;
			if (e < 0)
				return -1;
			continue;
		}
		if (!u_alive((unsigned int)pid)) {
			while ((n = u_tty_read(tty, (char *)buf,
					       sizeof(buf))) > 0)
				if (send_text((char *)buf,
					      (unsigned int)n) < 0)
					return -1;
		}
		break;
	}
	return 0;
}

static void tn_busy_key(void *ctx, int k)
{
	(void)ctx;
	(void)k;
}

static const char *tn_denied(void *ctx, const char *name)
{
	(void)ctx;
	if (in_list(name, denied_ui))
		return "telnetd: not available here (it needs the local "
		       "screen or keyboard)";
	if (in_list(name, denied_net))
		return "telnetd: not available here (it takes the NIC "
		       "exclusively; use the local terminal)";
	return 0;
}

static const char *tn_help_extra(void *ctx)
{
	(void)ctx;
	return "builtins: cd pwd path help clear ps kill exit\r\n"
	       "commands run from the PATH (/ramfs/bin:/share/bin), then the\r\n"
	       "kernel command registry (format and install need -y: their\r\n"
	       "prompt reads the local keyboard).\r\n"
	       "Windows (files, textedit, browser, ...) are not available here.\r\n"
	       "Packet-level net commands (ping, host, dhcp) need the NIC\r\n"
	       "exclusively: run them from the local terminal.\r\n";
}

static int tn_tty_open(void *ctx)
{
	(void)ctx;
	return u_tty_alloc();
}

static void tn_tty_close(void *ctx, int tty)
{
	(void)ctx;
	u_tty_close(tty);
}

static unsigned int tn_width(void *ctx)
{
	(void)ctx;
	return TN_WIDTH;
}

static const struct ushell_io tn_io = {
	.getkey = tn_getkey,
	.putc = tn_putc,
	.puts = tn_puts,
	.show_line = tn_show_line,
	.prompt = tn_prompt,
	.clear = tn_clear,
	.pump = tn_pump,
	.busy_key = tn_busy_key,
	.denied = tn_denied,
	.help_extra = tn_help_extra,
	.tty_open = tn_tty_open,
	.tty_close = tn_tty_close,
	.width = tn_width,
	.ctrl_d_eof = 1,
};

static int session(void)
{
	static struct ushell sh;
	static struct tn_ctx ctx;
	int r;

	in_len = in_pos = 0;
	swallow_lf = 0;
	iac_state = 0;
	sb_len = 0;
	client_cols = TN_WIDTH;
	memset(&ctx, 0, sizeof(ctx));
	ctx.last_input = u_ticks_ms();
	if (!raw_mode)
		negotiate_start();
	send_str("\r\nNebOS telnetd\r\n");
	send_str("No authentication; one session at a time.  Type 'help'.\r\n\r\n");
	ushell_init(&sh, &tn_io, &ctx);
	r = ushell_run(&sh);
	if (r == 0)
		send_str("bye\r\n");
	return 0;
}

/* ---- listener ---- */

static int listen_until_ready(unsigned int port)
{
	for (;;) {
		if (u_tcp_listen(port) == 0)
			return 0;
		/* The NIC probe has not run yet or a raw command owns the
		 * receiver (websrv, ping, ...). */
		u_sleep_ms(500);
	}
}

void _start(const char *arg)
{
	unsigned int port = PORT_DEFAULT;
	unsigned int i = 0;

	if (arg) {
		while (*arg == ' ')
			arg++;
		if (arg[0] >= '0' && arg[0] <= '9') {
			unsigned int v = 0;

			while (arg[i] >= '0' && arg[i] <= '9') {
				v = v * 10 + (unsigned int)(arg[i] - '0');
				i++;
			}
			if (v > 0 && v <= 65535)
				port = v;
		}
		while (arg[i] == ' ')
			i++;
		if (arg[i] == 'r' && arg[i + 1] == 'a' && arg[i + 2] == 'w' &&
		    (arg[i + 3] == '\0' || arg[i + 3] == ' '))
			raw_mode = 1;
	}

	u_puts("telnetd: no authentication, listening on port ");
	u_putdec(port);
	u_puts("\n");
	listen_until_ready(port);

	for (;;) {
		int r = u_tcp_accept(port);

		if (r > 0) {
			session();
			u_tcp_srv_close();
			/* The closed connection lingers briefly so a late
			 * FIN/ACK is absorbed; give the slot a moment. */
			u_sleep_ms(100);
			continue;
		}
		if (r == -4) {
			/* A raw command took the receiver; come back when
			 * it is done. */
			u_puts("telnetd: NIC taken by a raw command\n");
			listen_until_ready(port);
			continue;
		}
		if (r == -2) {
			/* The listener was replaced or lost. */
			u_sleep_ms(250);
			listen_until_ready(port);
			continue;
		}
		u_sleep_ms(ACCEPT_SLEEP);
	}
}
