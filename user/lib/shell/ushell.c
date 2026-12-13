/* Shared shell core: line editor, history, completion, builtins and command
 * execution for the windowed terminal and the telnet server.  The host owns
 * the presentation and supplies keys/output through struct ushell_io. */

#include "ushell.h"
#include "ucmd_lib.h"

#include <string.h>

/* ---- output ---- */

static void emit(struct ushell *sh, const char *s)
{
	if (sh->io->puts) {
		sh->io->puts(sh->ctx, s);
		return;
	}
	while (*s)
		sh->io->putc(sh->ctx, *s++);
}

static void emit_num(struct ushell *sh, unsigned int n)
{
	char b[12];
	unsigned int i = 0;

	if (!n) {
		sh->io->putc(sh->ctx, '0');
		return;
	}
	while (n) {
		b[i++] = (char)('0' + n % 10);
		n /= 10;
	}
	while (i)
		sh->io->putc(sh->ctx, b[--i]);
}

/* ---- input line ---- */

static void show(struct ushell *sh)
{
	sh->io->show_line(sh->ctx, sh->line, sh->len, sh->cur);
}

static void line_clear(struct ushell *sh)
{
	sh->len = 0;
	sh->cur = 0;
	sh->line[0] = '\0';
	show(sh);
}

static void line_insert(struct ushell *sh, unsigned int at,
			const char *s, unsigned int n)
{
	if (at > sh->len)
		at = sh->len;
	if (n > USHELL_LINE_MAX - 1 - sh->len)
		n = USHELL_LINE_MAX - 1 - sh->len;
	if (!n)
		return;
	memmove(sh->line + at + n, sh->line + at, sh->len - at + 1);
	memcpy(sh->line + at, s, n);
	sh->len += n;
	sh->cur = at + n;
}

static void line_delete(struct ushell *sh, unsigned int at)
{
	if (at >= sh->len)
		return;
	memmove(sh->line + at, sh->line + at + 1, sh->len - at);
	sh->len--;
	if (sh->cur > sh->len)
		sh->cur = sh->len;
}

/* ---- history ---- */

static void hist_push(struct ushell *sh)
{
	if (!sh->len)
		return;
	memcpy(sh->hist[sh->hist_next], sh->line, sh->len + 1);
	sh->hist_next = (sh->hist_next + 1) % USHELL_HIST_MAX;
	if (sh->hist_count < USHELL_HIST_MAX)
		sh->hist_count++;
}

static void hist_load(struct ushell *sh, unsigned int up)
{
	unsigned int idx;

	if (!up || up > sh->hist_count)
		return;
	idx = (sh->hist_next + USHELL_HIST_MAX - up) % USHELL_HIST_MAX;
	strlcpy(sh->line, sh->hist[idx], sizeof(sh->line));
	sh->len = (unsigned int)strlen(sh->line);
	sh->cur = sh->len;
	show(sh);
}

/* ---- completion ---- */

struct compl {
	struct ushell *sh;
	unsigned int start;             /* token start in the line */
	char prefix[USHELL_PATH_MAX];   /* token text before the basename */
	unsigned int plen;
	const char *base;
	unsigned int blen;
	char dir[USHELL_PATH_MAX];
	int first_token;
	unsigned int matches;
	char best[USHELL_LINE_MAX];
	unsigned int best_len;
	int best_dir;
	unsigned int col;               /* current print column */
};

static int next_path_dir(const char *path, unsigned int *pos, char *dir,
			 unsigned int cap)
{
	unsigned int i = *pos, n = 0;

	while (path[i] == ':')
		i++;
	if (!path[i])
		return 0;
	while (path[i] && path[i] != ':') {
		if (n + 1 < cap)
			dir[n++] = path[i];
		i++;
	}
	dir[n] = '\0';
	*pos = i;
	return 1;
}

static void disp_name(const struct sys_dirent *d, char *out, unsigned int cap)
{
	unsigned int i;

	if (d->raw_83) {
		u_fat_name(d->name, out, cap);
		return;
	}
	for (i = 0; i + 1 < cap && d->name[i]; i++)
		out[i] = d->name[i];
	out[i] = '\0';
}

static void compl_one(struct compl *c, const char *name, unsigned int n,
		      int is_dir, int print)
{
	if (n < c->blen || strncmp(name, c->base, c->blen) != 0)
		return;
	c->matches++;
	if (print) {
		unsigned int w = (c->sh->io->width ? c->sh->io->width(c->sh->ctx)
						  : 80);

		if (c->col && c->col + c->plen + n + 2 > w) {
			emit(c->sh, "\n");
			c->col = 0;
		}
		if (c->plen) {
			emit(c->sh, c->prefix);
			c->col += c->plen;
		}
		emit(c->sh, name);
		c->col += n;
		emit(c->sh, "  ");
		c->col += 2;
		return;
	}
	if (c->matches == 1) {
		unsigned int room = sizeof(c->best) - 1;
		unsigned int p = c->plen;
		unsigned int cn = n;

		if (p > room)
			p = room;
		if (cn > room - p)
			cn = room - p;
		memcpy(c->best, c->prefix, p);
		memcpy(c->best + p, name, cn);
		c->best[p + cn] = '\0';
		c->best_len = p + cn;
		c->best_dir = is_dir;
	}
}

static void compl_scan(struct compl *c, int print)
{
	struct ushell *sh = c->sh;
	unsigned int i;

	if (!print)
		c->matches = 0;
	if (c->first_token) {
		static const char *const builtins[] = {
			"cd", "pwd", "path", "help", "clear", "ps", "kill",
			"exit"
		};

		for (i = 0; i < sizeof(builtins) / sizeof(builtins[0]); i++)
			compl_one(c, builtins[i],
				  (unsigned int)strlen(builtins[i]), 0, print);
		{
			unsigned int pos = 0;
			char dir[USHELL_PATH_MAX];

			while (next_path_dir(sh->path, &pos, dir,
					     sizeof(dir))) {
				struct sys_dirent d;

				for (i = 0; u_list_dir(dir, i, &d) == 1; i++) {
					char disp[USHELL_PATH_MAX];
					unsigned int n;

					if (d.is_dir)
						continue;
					disp_name(&d, disp, sizeof(disp));
					n = (unsigned int)strnlen(disp,
								  sizeof(disp));
					if (sh->io->denied &&
					    sh->io->denied(sh->ctx, disp))
						continue;
					compl_one(c, disp, n, 0, print);
				}
			}
		}
		return;
	}
	if (c->dir[0] == '/' && c->dir[1] == '\0') {
		struct sys_mount m;

		for (i = 0; u_syscall2(SYS_LIST_MOUNTS, (int)i, (int)&m) == 1;
		     i++) {
			unsigned int n = (unsigned int)strnlen(m.name,
							       sizeof(m.name));

			compl_one(c, m.name, n, 1, print);
		}
		return;
	}
	{
		struct sys_dirent d;

		for (i = 0; u_list_dir(c->dir, i, &d) == 1; i++) {
			char disp[USHELL_PATH_MAX];
			unsigned int n;

			disp_name(&d, disp, sizeof(disp));
			n = (unsigned int)strnlen(disp, sizeof(disp));
			if (!n || (n == 1 && disp[0] == '.') ||
			    (n == 2 && disp[0] == '.' && disp[1] == '.'))
				continue;
			compl_one(c, disp, n, d.is_dir ? 1 : 0, print);
		}
	}
}

static void compl_apply(struct compl *c)
{
	struct ushell *sh = c->sh;
	char out[USHELL_LINE_MAX];
	unsigned int room = USHELL_LINE_MAX - 1 - c->start;
	unsigned int nl = c->best_len;
	unsigned int tail;

	if (!room)
		return;
	if (nl > room - 1)
		nl = room - 1;
	memcpy(out, c->best, nl);
	out[nl] = c->best_dir ? '/' : ' ';
	nl++;
	tail = sh->len - sh->cur;
	if (tail > room - nl)
		tail = room - nl;
	memcpy(out + nl, sh->line + sh->cur, tail);
	nl += tail;
	out[nl] = '\0';
	memcpy(sh->line + c->start, out, nl + 1);
	sh->len = c->start + nl;
	sh->cur = sh->len;
	show(sh);
}

/* Complete the token before the caret.  The first token is a command name
 * (builtins and PATH files); later tokens, and any token with a '/', are
 * paths.  One match is appended, several are listed. */
static void complete(struct ushell *sh)
{
	struct compl c;
	unsigned int start = sh->cur, i, tlen;
	char token[USHELL_LINE_MAX];

	memset(&c, 0, sizeof(c));
	c.sh = sh;
	while (start > 0 && sh->line[start - 1] != ' ')
		start--;
	c.start = start;
	tlen = sh->cur - start;
	if (!tlen)
		return;
	if (tlen >= sizeof(token))
		tlen = sizeof(token) - 1;
	memcpy(token, sh->line + start, tlen);
	token[tlen] = '\0';

	{
		unsigned int slash = tlen;

		for (i = 0; i < tlen; i++)
			if (token[i] == '/')
				slash = i;
		if (slash == tlen) {
			strlcpy(c.dir, ".", sizeof(c.dir));
			c.plen = 0;
			c.prefix[0] = '\0';
			c.base = token;
			c.blen = tlen;
		} else {
			unsigned int p = slash + 1;

			if (p >= sizeof(c.prefix))
				p = sizeof(c.prefix) - 1;
			memcpy(c.prefix, token, p);
			c.prefix[p] = '\0';
			c.plen = p;
			if (slash == 0) {
				strlcpy(c.dir, "/", sizeof(c.dir));
			} else {
				unsigned int d = slash;

				if (d >= sizeof(c.dir))
					d = sizeof(c.dir) - 1;
				memcpy(c.dir, token, d);
				c.dir[d] = '\0';
			}
			c.base = token + slash + 1;
			c.blen = tlen - slash - 1;
		}
	}
	c.first_token = (start == 0) && (c.plen == 0);

	compl_scan(&c, 0);
	if (c.matches == 1) {
		compl_apply(&c);
		return;
	}
	if (c.matches < 2)
		return;

	emit(sh, "\n");
	c.matches = 0;
	c.col = 0;
	compl_scan(&c, 1);
	emit(sh, "\n");
	sh->io->prompt(sh->ctx, sh->cwd);
	show(sh);
}

/* ---- editor ---- */

/* 0 = handled, -1 = ^C abandoned the line, 2 = ^D end of session. */
static int key_edit(struct ushell *sh, int k)
{
	switch (k) {
	case 0x03:
		emit(sh, "^C\n");
		sh->len = 0;
		sh->cur = 0;
		sh->line[0] = '\0';
		return -1;
	case 0x04:
		return sh->io->ctrl_d_eof ? 2 : 0;
	case 0x08:
	case 0x7f:
		if (sh->cur) {
			sh->cur--;
			line_delete(sh, sh->cur);
			show(sh);
		}
		return 0;
	case 0x15:
		line_clear(sh);
		return 0;
	case 0x09:
		complete(sh);
		return 0;
	case USHELL_KEY_UP:
		if (sh->hist_browse < sh->hist_count) {
			sh->hist_browse++;
			hist_load(sh, sh->hist_browse);
		}
		return 0;
	case USHELL_KEY_DOWN:
		if (sh->hist_browse) {
			sh->hist_browse--;
			if (!sh->hist_browse) {
				sh->len = 0;
				sh->cur = 0;
				sh->line[0] = '\0';
				show(sh);
			} else {
				hist_load(sh, sh->hist_browse);
			}
		}
		return 0;
	case USHELL_KEY_LEFT:
		if (sh->cur) {
			sh->cur--;
			show(sh);
		}
		return 0;
	case USHELL_KEY_RIGHT:
		if (sh->cur < sh->len) {
			sh->cur++;
			show(sh);
		}
		return 0;
	case USHELL_KEY_HOME:
		sh->cur = 0;
		show(sh);
		return 0;
	case USHELL_KEY_END:
		sh->cur = sh->len;
		show(sh);
		return 0;
	case USHELL_KEY_DELETE:
		if (sh->cur < sh->len) {
			line_delete(sh, sh->cur);
			show(sh);
		}
		return 0;
	}
	if (k >= 0x20 && k <= 0x7e) {
		char ch = (char)k;

		line_insert(sh, sh->cur, &ch, 1);
		sh->hist_browse = 0;
		show(sh);
	}
	return 0;
}

/* Scroll keys reach the host while a command runs; other keys are typed
 * ahead for the next prompt. */
static void view_hint(struct ushell *sh, int k)
{
	if (k == USHELL_KEY_PAGE_UP || k == USHELL_KEY_PAGE_DOWN ||
	    k == USHELL_KEY_HOME || k == USHELL_KEY_END) {
		if (sh->io->busy_key)
			sh->io->busy_key(sh->ctx, k);
		return;
	}
	if (sh->pb_len < sizeof(sh->pushback) / sizeof(sh->pushback[0]))
		sh->pushback[sh->pb_len++] = k;
}

/* ---- execution ---- */

static int wait_child(struct ushell *sh, int pid, int tty)
{
	for (;;) {
		int rc = sh->io->pump(sh->ctx, pid, tty);

		if (rc == -1) {
			u_kill((unsigned int)pid);
			return -1;
		}
		if (rc == -2)
			return -2;
		if (!u_alive((unsigned int)pid))
			return 0;
		{
			int k = sh->io->getkey(sh->ctx, 0);

			if (k == 0x03) {
				u_kill((unsigned int)pid);
				emit(sh, "^C\n");
			} else if (k > 0) {
				view_hint(sh, k);
			}
		}
		u_sleep_ms(2);
	}
}

static void sh_split(const char *line, char *name, unsigned int name_max,
		     char *args, unsigned int args_max)
{
	unsigned int i = 0, n = 0;

	while (line[i] == ' ')
		i++;
	while (line[i] && line[i] != ' ' && n + 1 < name_max)
		name[n++] = line[i++];
	name[n] = '\0';
	while (line[i] == ' ')
		i++;
	n = 0;
	while (line[i] && n + 1 < args_max)
		args[n++] = line[i++];
	while (n && args[n - 1] == ' ')
		n--;
	args[n] = '\0';
}

static int sh_atoi(const char *s)
{
	int v = 0;

	while (*s == ' ')
		s++;
	while (*s >= '0' && *s <= '9')
		v = v * 10 + (*s++ - '0');
	return v;
}

static void sh_ps(struct ushell *sh)
{
	struct sys_procinfo pi;
	unsigned int i = 0;

	emit(sh, "PID  STATE  W CPU NAME\n");
	while (u_syscall2(SYS_PROCINFO, (int)i, (int)&pi) == 1) {
		emit_num(sh, pi.pid);
		emit(sh, "  ");
		switch (pi.state) {
		case 1: emit(sh, "ready"); break;
		case 2: emit(sh, "run  "); break;
		case 4: emit(sh, "sleep"); break;
		case 5: emit(sh, "block"); break;
		default: emit(sh, "?    "); break;
		}
		emit(sh, "  ");
		emit_num(sh, pi.weight);
		emit(sh, "   ");
		if (pi.cpu != 0xFFFFFFFFu)
			emit_num(sh, pi.cpu);
		else
			sh->io->putc(sh->ctx, '-');
		emit(sh, "   ");
		emit(sh, pi.name);
		emit(sh, "\n");
		i++;
	}
}

static int exec_line(struct ushell *sh)
{
	char name[USHELL_LINE_MAX], args[USHELL_LINE_MAX];
	char path[USHELL_PATH_MAX];
	const char *why;
	int tty, pid, rc, want_help = 0;

	sh_split(sh->line, name, sizeof(name), args, sizeof(args));
	if (!name[0])
		return 0;
	if (!strcmp(name, "exit") || !strcmp(name, "logout") ||
	    !strcmp(name, "quit"))
		return 1;
	if (!strcmp(name, "cd")) {
		if (u_chdir(args[0] ? args : "/") != 0)
			emit(sh, "cd: no such directory\n");
		if (u_getcwd(sh->cwd, sizeof(sh->cwd)) < 0)
			strlcpy(sh->cwd, "/", sizeof(sh->cwd));
		return 0;
	}
	if (!strcmp(name, "pwd")) {
		emit(sh, sh->cwd);
		emit(sh, "\n");
		return 0;
	}
	if (!strcmp(name, "path")) {
		if (!args[0]) {
			emit(sh, sh->path);
			emit(sh, "\n");
		} else {
			strlcpy(sh->path, args, sizeof(sh->path));
		}
		return 0;
	}
	if (!strcmp(name, "clear")) {
		sh->io->clear(sh->ctx);
		return 0;
	}
	if (!strcmp(name, "ps")) {
		sh_ps(sh);
		return 0;
	}
	if (!strcmp(name, "kill")) {
		int p = sh_atoi(args);
		int r = p ? u_kill((unsigned int)p) : -1;

		if (r == -2)
			emit(sh, "kill: init is protected\n");
		else if (r != 0)
			emit(sh, "kill: no such process\n");
		return 0;
	}
	if (!strcmp(name, "help")) {
		want_help = 1;
	} else if (sh->io->denied &&
		   (why = sh->io->denied(sh->ctx, name)) != 0) {
		emit(sh, why);
		emit(sh, "\n");
		return 0;
	}

	tty = sh->io->tty_open(sh->ctx);
	if (tty <= 0) {
		emit(sh, "shell: no tty available\n");
		return 0;
	}
	path[0] = '\0';
	if (name[0] == '/' || (name[0] == '.' && name[1] == '/')) {
		strlcpy(path, name, sizeof(path));
	} else {
		unsigned int pos = 0;
		char dir[USHELL_PATH_MAX];

		while (next_path_dir(sh->path, &pos, dir, sizeof(dir))) {
			char cand[USHELL_PATH_MAX];
			struct sys_stat st;

			strlcpy(cand, dir, sizeof(cand));
			if (cand[0] && cand[strlen(cand) - 1] != '/')
				strlcat(cand, "/", sizeof(cand));
			strlcat(cand, name, sizeof(cand));
			if (u_stat(cand, &st) == 0 && !st.is_dir) {
				strlcpy(path, cand, sizeof(path));
				break;
			}
		}
	}
	pid = path[0] ? u_spawn(path, args, tty, sh->cwd)
		      : u_spawn_kcmd(name, args, tty);
	if (pid == -2) {
		sh->io->tty_close(sh->ctx, tty);
		emit(sh, "not an executable\n");
		return 0;
	}
	if (pid < 0) {
		sh->io->tty_close(sh->ctx, tty);
		emit(sh, "command not found\n");
		return 0;
	}
	rc = wait_child(sh, pid, tty);
	if (rc != -2)
		sh->io->tty_close(sh->ctx, tty);
	if (rc == 0 && want_help && sh->io->help_extra)
		emit(sh, sh->io->help_extra(sh->ctx));
	return rc;
}

/* ---- entry points ---- */

void ushell_init(struct ushell *sh, const struct ushell_io *io, void *ctx)
{
	memset(sh, 0, sizeof(*sh));
	sh->io = io;
	sh->ctx = ctx;
	if (u_getcwd(sh->cwd, sizeof(sh->cwd)) < 0)
		strlcpy(sh->cwd, "/", sizeof(sh->cwd));
	strlcpy(sh->path, USHELL_PATH_DEFAULT, sizeof(sh->path));
}

int ushell_run(struct ushell *sh)
{
	for (;;) {
		int abandoned = 0;

		sh->io->prompt(sh->ctx, sh->cwd);
		line_clear(sh);
		sh->hist_browse = 0;

		for (;;) {
			int k;

			if (sh->pb_len) {
				k = sh->pushback[0];
				memmove(sh->pushback, sh->pushback + 1,
					(sh->pb_len - 1) *
					sizeof(sh->pushback[0]));
				sh->pb_len--;
			} else {
				k = sh->io->getkey(sh->ctx, 100);
			}
			if (k == 0) {
				sh->io->pump(sh->ctx, 0, 0);
				continue;
			}
			if (k < 0)
				return 1;
			if (k == '\n' || k == '\r')
				break;
			k = key_edit(sh, k);
			if (k == -1) {
				abandoned = 1;
				break;
			}
			if (k == 2)
				return 1;
		}
		if (abandoned)
			continue;   /* ^C already ended the line */
		sh->io->putc(sh->ctx, '\n');
		if (!sh->len)
			continue;
		hist_push(sh);
		{
			int r = exec_line(sh);

			if (r == 1)
				return 0;   /* the exit builtin */
			if (r < 0)
				return r;   /* session lost / NIC taken */
		}
	}
}
