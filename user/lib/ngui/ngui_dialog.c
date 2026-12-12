/* ngui_dialog.c: dialog windows for ngui apps.
 *
 * A dialog is a second (third, fourth) canvas window of the calling process,
 * created with WIN_F_DIALOG and transient for the app's window: the kernel
 * centres it on the parent and the WM stacks it above the parent.  A modal
 * one (WIN_F_MODAL) blocks the parent's input in the kernel.  Each dialog has
 * its own struct ngui bound to its window through ngui.win_select, so the
 * whole widget set works in it.  See ngui.h for the caller contract. */

#include "ngui.h"
#include "ucmd_lib.h"

#define DLG_PAD      18
#define DLG_BTN_H    NGUI_BUTTON_H
#define DLG_BTN_W    84
#define DLG_BTN_GAP  8
#define DLG_MSG_W    420

static unsigned int dl_len(const char *s)
{
	unsigned int n = 0;

	while (s && s[n])
		n++;
	return n;
}

int ngui_dialog_open(struct ngui_dialog *d, struct ngui *parent, int w,
		     int h, const char *title, int flags)
{
	struct win_info wi;
	unsigned int sw = 0, sh = 0;
	int pid;

	if (!d || !parent || w <= 0 || h <= 0)
		return -1;
	if (d->open)
		ngui_dialog_close(d);
	pid = parent->win_id;
	if (pid < 0) {
		/* The parent has not run ngui_begin() yet: it is the primary
		 * window (the implicit-window calls always fall back to it). */
		if (u_win_info(&wi) != 0)
			return -1;
		pid = (int)wi.id;
	}
	if (u_screen_size(&sw, &sh) == 0) {
		if (w > (int)sw - 16)
			w = (int)sw - 16;
		if (h > (int)sh - WM_BAR_H - WM_TITLE_H - 16)
			h = (int)sh - WM_BAR_H - WM_TITLE_H - 16;
	}
	if (w < 120)
		w = 120;
	if (h < 60)
		h = 60;
	if (u_win_create_dialog((unsigned int)w, (unsigned int)h, title,
				(flags & NGUI_DIALOG_MODAL) ? WIN_F_MODAL : 0,
				(unsigned int)pid, &wi) != 0)
		return -1;
	ngui_init(&d->ui, (unsigned short *)wi.fb, (int)wi.width,
		  (int)wi.height);
	/* Share the parent's look: the faces live in the process-wide ufont
	 * arena, so the dialog must not attach its own copies. */
	d->ui.theme = parent->theme;
	d->ui.font = parent->font;
	d->ui.font_bold = parent->font_bold;
	d->ui.font_italic = parent->font_italic;
	d->ui.font_bold_italic = parent->font_bold_italic;
	d->ui.font_mono = parent->font_mono;
	d->ui.font_px = parent->font_px;
	d->ui.win_id = (int)wi.id;
	d->ui.win_select = (int)wi.id;
	d->win = (int)wi.id;
	d->open = 1;
	d->modal = (flags & NGUI_DIALOG_MODAL) ? 1 : 0;
	d->drawing = 0;
	d->close_requested = 0;
	return 0;
}

void ngui_dialog_close(struct ngui_dialog *d)
{
	if (!d || !d->open)
		return;
	if (u_win_select(d->win) == 0)
		u_win_close();
	u_win_select(-1);
	ngui_release(&d->ui);
	d->open = 0;
	d->drawing = 0;
	d->close_requested = 0;
	d->ui.win_select = -1;
}

int ngui_dialog_begin(struct ngui_dialog *d)
{
	int r;

	if (!d || !d->open)
		return 0;
	r = ngui_begin(&d->ui);
	if (d->ui.close_requested) {
		d->ui.close_requested = 0;
		d->close_requested = 1;
		r = 1;
	}
	d->drawing = r;
	return r;
}

void ngui_dialog_end(struct ngui_dialog *d)
{
	if (!d || !d->open)
		return;
	ngui_end_ex(&d->ui, d->drawing);
	d->drawing = 0;
}

struct ngui_rect ngui_dialog_body(struct ngui_dialog *d)
{
	struct ngui *ui = &d->ui;
	struct ngui_rect r = { 0, 0, ui->w, ui->h };

	ngui_fill_rect(ui, r, ui->theme.bg);
	ngui_inset(&r, DLG_PAD);
	r.h -= DLG_BTN_H + 12;
	if (r.h < 0)
		r.h = 0;
	return r;
}

/* An ngui_button drawn with a different set of fills (the default and the
 * destructive action), without a second button implementation. */
static int dl_button(struct ngui *ui, unsigned int id, struct ngui_rect r,
		     const char *label, int style)
{
	struct ngui_theme saved = ui->theme;
	int fired;

	if (style == 1) {
		ui->theme.button = ui->theme.selection;
		ui->theme.button_hot = ui->theme.accent;
		ui->theme.button_down = ui->theme.accent;
	} else if (style == 2) {
		ui->theme.button = NGUI_RGB(150, 52, 58);
		ui->theme.button_hot = NGUI_RGB(186, 66, 72);
		ui->theme.button_down = NGUI_RGB(120, 40, 46);
	}
	fired = ngui_button(ui, id, r, label);
	ui->theme = saved;
	return fired;
}

int ngui_dialog_buttons_ex(struct ngui_dialog *d, unsigned int id_base,
			   const char *const *labels, int n, int def,
			   int destructive)
{
	struct ngui *ui = &d->ui;
	int widths[8];
	int i, x, y, total = 0, result = NGUI_DIALOG_NONE;
	int k;

	if (n > 8)
		n = 8;
	for (i = 0; i < n; i++) {
		int tw = (int)ngui_text_width_ui(ui, labels[i]) + 28;

		widths[i] = tw > DLG_BTN_W ? tw : DLG_BTN_W;
		total += widths[i] + (i ? DLG_BTN_GAP : 0);
	}
	x = ui->w - DLG_PAD - total;
	if (x < DLG_PAD)
		x = DLG_PAD;
	y = ui->h - DLG_PAD - DLG_BTN_H;
	for (i = 0; i < n; i++) {
		struct ngui_rect r = { x, y, widths[i], DLG_BTN_H };
		int style = i == destructive ? 2 : (i == def ? 1 : 0);

		if (dl_button(ui, id_base + (unsigned int)i, r, labels[i],
			      style))
			result = i;
		x += widths[i] + DLG_BTN_GAP;
	}
	if (result != NGUI_DIALOG_NONE)
		return result;
	if (d->close_requested) {
		d->close_requested = 0;
		return NGUI_DIALOG_CANCEL;
	}
	/* The body widgets have taken their keys; drain the rest, or one
	 * unused key at the head of the ring would hide every later Esc. */
	while ((k = ngui_key(ui)) != 0) {
		if (k == NGUI_KEY_ESC)
			return NGUI_DIALOG_CANCEL;
		if ((k == '\n' || k == '\r') && def >= 0 && def < n)
			return def;
	}
	return NGUI_DIALOG_NONE;
}

int ngui_dialog_buttons(struct ngui_dialog *d, unsigned int id_base,
			const char *const *labels, int n, int def)
{
	return ngui_dialog_buttons_ex(d, id_base, labels, n, def, -1);
}

/* Greedy word wrap at the UI font.  A word wider than the line is broken
 * where it overflows. */
int ngui_text_wrap(struct ngui *ui, struct ngui_rect r, const char *s,
		   unsigned short color, int draw)
{
	int px = ui->font_px;
	int lh = ngui_text_line_height(ui, px, 0) + 3;
	int y = r.y;
	unsigned int len = dl_len(s), pos = 0;

	while (pos < len) {
		unsigned int start = pos, end = pos, best = pos;
		int fitted = 0;

		/* A paragraph break. */
		if (s[pos] == '\n') {
			y += lh / 2;
			pos++;
			continue;
		}
		for (;;) {
			unsigned int e = end;

			while (e < len && s[e] != ' ' && s[e] != '\n')
				e++;
			if ((int)ngui_text_width_px(ui, s + start, e - start,
						     px, 0, 0, 0) > r.w) {
				if (!fitted) {
					/* Break inside a long word. */
					best = start + 1;
					while (best < e &&
					       (int)ngui_text_width_px(ui,
						s + start, best + 1 - start,
						px, 0, 0, 0) <= r.w)
						best++;
				}
				break;
			}
			best = e;
			fitted = 1;
			if (e >= len || s[e] == '\n')
				break;
			end = e + 1;
		}
		if (draw)
			ngui_text_n(ui, r.x, y, s + start, best - start, color);
		y += lh;
		pos = best;
		while (pos < len && s[pos] == ' ')
			pos++;
		if (pos < len && s[pos] == '\n')
			pos++;
	}
	return y - r.y;
}

int ngui_dialog_open_message(struct ngui_dialog *d, struct ngui *parent,
			     const char *title, const struct ngui_message *m,
			     int flags)
{
	struct ngui_rect r = { 0, 0, DLG_MSG_W - 2 * DLG_PAD, 1000 };
	int h = DLG_PAD;

	if (!m)
		return -1;
	if (m->heading)
		h += ngui_text_line_height(parent, parent->font_px + 2, 0) + 8;
	if (m->text)
		h += ngui_text_wrap(parent, r, m->text, 0, 0);
	h += 12 + DLG_BTN_H + DLG_PAD;
	return ngui_dialog_open(d, parent, DLG_MSG_W, h, title, flags);
}

int ngui_dialog_message(struct ngui_dialog *d, const struct ngui_message *m)
{
	int result = NGUI_DIALOG_NONE;

	if (!d || !m || !d->open)
		return NGUI_DIALOG_NONE;
	if (ngui_dialog_begin(d)) {
		struct ngui *ui = &d->ui;
		struct ngui_rect b = ngui_dialog_body(d);

		if (m->heading) {
			int px = ui->font_px + 2;

			ngui_text_px(ui, b.x, b.y, m->heading,
				     dl_len(m->heading), ui->theme.text, px,
				     1, 0, 0);
			b.y += ngui_text_line_height(ui, px, 0) + 8;
		}
		if (m->text)
			ngui_text_wrap(ui, b, m->text,
				       m->heading ? ui->theme.text_dim :
						    ui->theme.text, 1);
		result = ngui_dialog_buttons_ex(d, 0x7F00u, m->buttons,
						m->nbuttons, m->def,
						m->destructive);
	}
	ngui_dialog_end(d);
	return result;
}
