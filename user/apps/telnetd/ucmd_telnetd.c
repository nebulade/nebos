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
 * IAC WILL ECHO at connect and echoes the accepted input itself, so a stock
 * telnet client turns off its own tty echo (which printed a literal ^M for
 * the CR of an empty line).  `telnetd 23 raw` skips the offer for nc/scripts.
 * One command per line and output converted from LF to CRLF; IAC sequences
 * are filtered so they never reach the line editor.
 *
 * A command runs on a private tty: the shell spawns it from /ramfs/bin,
 * /share/bin or a path (else the kernel command registry) and streams the
 * tty ring to the socket.  Ctrl-C (0x03) while it runs kills its subtree.
 * There is no stdin (NebOS ttys are output-only), so interactive full-screen
 * commands and GUI apps are refused; this is a command shell.
 *
 * No authentication: this is a trusted-LAN management service, like websrv.
 * It holds local-equivalent privileges (format, install, reboot, ...).
 */

#include "ucmd_lib.h"

#define PORT_DEFAULT   23u
#define LINE_MAX       512u
#define NAME_MAX       64u
#define PATH_MAX       256u
#define IO_CHUNK       1024u
#define RECV_MS        20u
#define ACCEPT_SLEEP   25u
#define CHILD_SLEEP    2u
#define IDLE_TIMEOUT_MS (15u * 60u * 1000u)

/* Input bytes stealed ahead (typed while a command ran, or a burst the
 * client sent in one segment). */
static unsigned char inbuf[128];
static unsigned int in_len, in_pos;
/* A CRLF client sends "\r\n"; the CR ends the line, so the LF of the next
 * read must be swallowed instead of producing an empty command. */
static int swallow_lf;

static char cmd_line[LINE_MAX];
static char cmd_name[NAME_MAX];
static char cmd_args[PATH_MAX];
static char pathbuf[PATH_MAX];
static char cwd[PATH_MAX];
static unsigned char outbuf[2 * IO_CHUNK];
static unsigned int out_len;
static int last_was_cr;
static int last_was_nl;
/* telnetd 23 raw: no IAC WILL ECHO, so nc/scripts see no protocol bytes. */
static int raw_mode;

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

/* ---- string helpers ---- */

static unsigned int s_len(const char *s)
{
	unsigned int n = 0;

	while (s[n])
		n++;
	return n;
}

static int s_eq(const char *a, const char *b)
{
	unsigned int i = 0;

	while (a[i] && b[i] && a[i] == b[i])
		i++;
	return a[i] == '\0' && b[i] == '\0';
}

static void s_copy(char *dst, unsigned int max, const char *src)
{
	unsigned int i;

	for (i = 0; src[i] && i + 1 < max; i++)
		dst[i] = src[i];
	dst[i] = '\0';
}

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
	return send_text(s, s_len(s));
}

/* ---- input ---- */

/* Telnet option bytes.  At connect we offer to echo (IAC WILL ECHO): a stock
 * telnet client then turns off its own tty echo, which is what printed the
 * literal "^M" when the terminal echoed the CR of an empty line.  We echo the
 * accepted bytes ourselves.  A client that refuses keeps local echo, and
 * `telnetd 23 raw` skips the offer for `nc`/script use (the 3-byte IAC
 * prefixes otherwise appear in nc's output).  Incoming option sequences are
 * always filtered so they never reach the line editor (IAC DO
 * SUPPRESS-GO-AHEAD contains 0x03, which looks like Ctrl-C). */
#define IAC       0xFF
#define IAC_SE    0xF0
#define IAC_SB    0xFA
#define IAC_WILL  0xFB
#define IAC_WONT  0xFC
#define IAC_DO    0xFD
#define IAC_ECHO  0x01
#define IAC_SGA   0x03
#define IAC_DONT  0xFE

static int iac_state;
static unsigned char iac_verb;
/* 1 when the client accepted our IAC WILL ECHO and this side must echo. */
static int server_echo;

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
	send_iac(IAC_WILL, IAC_ECHO);
	send_iac(IAC_WILL, IAC_SGA);
	send_iac(IAC_DO, IAC_SGA);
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
static int get_byte(int timeout_ms)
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
			continue;
		case 4:                 /* after IAC inside SB */
			if (c == IAC_SE) {
				iac_state = 0;
				continue;
			}
			iac_state = 3;      /* escaped 0xFF data */
			continue;
		}
		iac_state = 0;
	}
}

/* Look at the next byte without consuming it (-1 none yet, -2 closed, -4
 * the listener was taken over). */
static int peek_byte(void)
{
	int r;

	if (in_pos < in_len)
		return inbuf[in_pos];
	r = u_tcp_srv_recv(inbuf, sizeof(inbuf) - 1, 0);
	if (r == -1)
		return -1;
	if (r == 0)
		return -2;
	if (r < 0)
		return r;
	in_len = (unsigned int)r;
	in_pos = 0;
	return inbuf[in_pos];
}

static void drop_byte(void)
{
	if (in_pos < in_len)
		in_pos++;
}

static void print_prompt(void)
{
	send_str("[");
	send_str(cwd);
	send_str("]> ");
}

/* Echo one accepted input byte when the client accepted our IAC WILL ECHO. */
static void echo_input(int c, int had_text)
{
	if (!server_echo)
		return;
	if (c == '\r' || c == '\n') {
		send_bytes("\r\n", 2);
	} else if (c == 0x08 || c == 0x7f) {
		if (had_text)
			send_bytes("\b \b", 3);
	} else if (c == 0x15) {
		send_bytes("\r\x1b[K", 4);
		print_prompt();
	} else if (c >= 0x20) {
		char b = (char)c;

		send_bytes(&b, 1);
	}
}

/* Read one line into cmd_line.  Returns the length, or -1 when the session
 * ended (peer closed, reset or idle timeout).  ^C at the prompt cancels the
 * line; ^D ends the session. */
static int read_line(void)
{
	unsigned int n = 0;
	unsigned int deadline = u_ticks_ms() + IDLE_TIMEOUT_MS;

	for (;;) {
		int c = get_byte((int)RECV_MS);

		if (c == -1) {
			if ((int)(u_ticks_ms() - deadline) >= 0) {
				send_str("\r\nidle timeout\r\n");
				return -1;
			}
			continue;
		}
		if (c < 0)
			return -1;
		deadline = u_ticks_ms() + IDLE_TIMEOUT_MS;
		if (c == '\n' && swallow_lf) {
			swallow_lf = 0;
			continue;
		}
		if (c == '\r' || c == '\n') {
			swallow_lf = (c == '\r');
			echo_input(c, 0);
			cmd_line[n] = '\0';
			return (int)n;
		}
		if (c == 0x08 || c == 0x7f) {
			if (n) {
				n--;
				echo_input(c, 1);
			}
			continue;
		}
		if (c == 0x15) {          /* ^U */
			n = 0;
			echo_input(0x15, 0);
			continue;
		}
		if (c == 0x03) {          /* ^C */
			send_str("^C\r\n");
			cmd_line[0] = '\0';
			return 0;
		}
		if (c == 0x04)            /* ^D */
			return -1;
		if (c >= 0x20 && n + 1 < LINE_MAX) {
			cmd_line[n++] = (char)c;
			echo_input(c, 0);
		}
	}
}

/* ---- command execution ---- */

static int in_list(const char *name, const char *const *list)
{
	unsigned int i;

	for (i = 0; list[i]; i++)
		if (s_eq(name, list[i]))
			return 1;
	return 0;
}

static int stat_file(const char *path)
{
	struct sys_stat st;

	return u_stat(path, &st) == 0 && !st.is_dir;
}

static void usage(void)
{
	send_str("builtins: cd [dir], pwd, clear, help, exit\r\n");
	send_str("commands run from /ramfs/bin and /share/bin, then the kernel\r\n");
	send_str("command registry (format and install need -y: their prompt\r\n");
	send_str("reads the local keyboard).  Ctrl-C stops a running command.\r\n");
	send_str("Windows (files, textedit, browser, ...) are not available here.\r\n");
	send_str("Packet-level net commands (ping, host, dhcp) need the\r\n");
	send_str("NIC exclusively: run them from the local terminal.\r\n");
}

/* Stream a child's output until it exits.  Returns 0 done, -1 the session is
 * gone (the child is killed so a blocked tty writer cannot linger), -2 a raw
 * command took the NIC (the child is left running: it owns the receiver now
 * and its output cannot be delivered). */
static int pump_child(int pid, int tty)
{
	unsigned char buf[IO_CHUNK];

	for (;;) {
		int n = u_tty_read(tty, (char *)buf, sizeof(buf));

		if (n > 0) {
			int e = send_text((char *)buf, (unsigned int)n);

			if (e == -4)
				return -2;
			if (e < 0) {
				u_kill(pid);
				return -1;
			}
			continue;
		}
		if (!u_alive(pid)) {
			/* Drain what the command wrote before it exited. */
			while ((n = u_tty_read(tty, (char *)buf,
					       sizeof(buf))) > 0)
				if (send_text((char *)buf,
					      (unsigned int)n) < 0)
					break;
			break;
		}

		/* Typed-ahead input: only Ctrl-C acts now, everything else
		 * stays queued for the next prompt. */
		{
			int c = peek_byte();

			if (c == -4)
				return -2;
			if (c == -2) {
				u_kill(pid);
				return -1;
			}
			if (c == 0x03) {
				drop_byte();
				u_kill(pid);
				send_str("^C\r\n");
			}
		}
		u_sleep_ms(CHILD_SLEEP);
	}
	return 0;
}

/* Run one command.  Returns 1 to keep the session, 0 to end it. */
static int run_command(const char *line)
{
	const char *p = line;
	unsigned int i;
	int pid, tty;

	while (*p == ' ' || *p == '\t')
		p++;
	if (!*p)
		return 1;

	for (i = 0; i + 1 < NAME_MAX && p[i] && p[i] != ' ' && p[i] != '\t'; i++)
		cmd_name[i] = p[i];
	cmd_name[i] = '\0';
	while (p[i] == ' ' || p[i] == '\t')
		i++;
	s_copy(cmd_args, sizeof(cmd_args), p + i);

	/* Builtins handled in the session itself. */
	if (s_eq(cmd_name, "exit") || s_eq(cmd_name, "logout") ||
	    s_eq(cmd_name, "quit")) {
		send_str("bye\r\n");
		return 0;
	}
	if (s_eq(cmd_name, "help") || s_eq(cmd_name, "?")) {
		usage();
		return 1;
	}
	if (s_eq(cmd_name, "pwd")) {
		send_str(cwd);
		send_str("\r\n");
		return 1;
	}
	if (s_eq(cmd_name, "clear")) {
		send_str("\x1b[2J\x1b[H");
		return 1;
	}
	if (s_eq(cmd_name, "cd")) {
		const char *dir = cmd_args[0] ? cmd_args : "/";

		if (u_chdir(dir) != 0) {
			send_str("cd: no such directory\r\n");
			return 1;
		}
		if (u_getcwd(cwd, sizeof(cwd)) < 0)
			s_copy(cwd, sizeof(cwd), "/");
		return 1;
	}

	if (in_list(cmd_name, denied_ui)) {
		send_str("telnetd: not available here (it needs the local\r\n");
		send_str("screen or keyboard)\r\n");
		return 1;
	}
	if (in_list(cmd_name, denied_net)) {
		send_str("telnetd: not available here (it takes the NIC\r\n");
		send_str("exclusively; use the local terminal)\r\n");
		return 1;
	}

	/* A command with a slash is a path; otherwise look in the PATH dirs
	 * first so a packed command shadows a kernel one, like the local
	 * terminal. */
	pathbuf[0] = '\0';
	if (cmd_name[0] == '/' || (cmd_name[0] == '.' && cmd_name[1] == '/')) {
		if (stat_file(cmd_name))
			s_copy(pathbuf, sizeof(pathbuf), cmd_name);
	} else {
		s_copy(pathbuf, sizeof(pathbuf), "/ramfs/bin/");
		s_copy(pathbuf + s_len(pathbuf), sizeof(pathbuf) - s_len(pathbuf),
		       cmd_name);
		if (!stat_file(pathbuf)) {
			s_copy(pathbuf, sizeof(pathbuf), "/share/bin/");
			s_copy(pathbuf + s_len(pathbuf),
			       sizeof(pathbuf) - s_len(pathbuf), cmd_name);
			if (!stat_file(pathbuf))
				pathbuf[0] = '\0';
		}
	}

	tty = u_tty_alloc();
	if (tty <= 0) {
		send_str("telnetd: no tty available\r\n");
		return 1;
	}

	if (pathbuf[0]) {
		pid = u_spawn(pathbuf, cmd_args[0] ? cmd_args : "", tty, cwd);
		if (pid < 0) {
			u_tty_close(tty);
			send_str("telnetd: cannot start ");
			send_str(pathbuf);
			send_str("\r\n");
			return 1;
		}
	} else {
		pid = u_spawn_kcmd(cmd_name, cmd_args, tty);
		if (pid < 0) {
			u_tty_close(tty);
			send_str("telnetd: command not found: ");
			send_str(cmd_name);
			send_str("\r\n");
			return 1;
		}
	}

	{
		int r = pump_child(pid, tty);

		/* A child left running after a raw-command takeover keeps its
		 * tty: closing it here could hand the id to the next command
		 * while the old child still writes to it. */
		if (r != -2)
			u_tty_close(tty);
		if (!last_was_nl)
			send_str("\r\n");
		return r == 0;
	}
}

/* ---- session ---- */

static int session(void)
{
	in_len = in_pos = 0;
	swallow_lf = 0;
	iac_state = 0;
	if (!raw_mode)
		negotiate_start();
	send_str("\r\nNebOS telnetd\r\n");
	send_str("No authentication; one session at a time.  Type 'help'.\r\n\r\n");
	if (u_getcwd(cwd, sizeof(cwd)) < 0)
		s_copy(cwd, sizeof(cwd), "/");

	for (;;) {
		int n;

		print_prompt();
		n = read_line();
		if (n < 0)
			return 0;
		if (n == 0)
			continue;
		if (!run_command(cmd_line))
			return 0;
	}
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
