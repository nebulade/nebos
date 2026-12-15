/* ngui: immediate-mode widgets for RGB565 canvas windows.  See ngui.h. */

#include "ngui.h"
#include "div255.h"
#include "ucmd_lib.h"
#include "font_8x16.h"
#include "ufont.h"
#include "ngui_blit.h"
#include <stdlib.h>
#include <string.h>

const struct ngui_theme ngui_theme_dark = {
	.bg          = NGUI_RGB(24, 28, 40),
	.panel       = NGUI_RGB(38, 43, 58),
	.panel_alt   = NGUI_RGB(50, 56, 74),
	.border      = NGUI_RGB(92, 99, 124),
	.text        = NGUI_RGB(228, 230, 240),
	.text_dim    = NGUI_RGB(145, 151, 170),
	.accent      = NGUI_RGB(84, 132, 224),
	.selection   = NGUI_RGB(54, 92, 166),
	.button      = NGUI_RGB(54, 61, 80),
	.button_hot  = NGUI_RGB(70, 81, 108),
	.button_down = NGUI_RGB(48, 112, 204),
	.icon_folder = NGUI_RGB(238, 198, 88),
	.icon_file   = NGUI_RGB(204, 210, 226),
	.icon_disk   = NGUI_RGB(112, 174, 232),
	.error       = NGUI_RGB(238, 116, 116),
	.success     = NGUI_RGB(110, 210, 130),
	.warning     = NGUI_RGB(238, 198, 88),
};

static unsigned int slen(const char *s)
{
	unsigned int n = 0;

	while (s && s[n])
		n++;
	return n;
}

static void scopy(char *dst, const char *src, unsigned int cap)
{
	unsigned int i = 0;

	if (!cap)
		return;
	while (src && src[i] && i + 1 < cap) {
		dst[i] = src[i];
		i++;
	}
	dst[i] = '\0';
}

static int rect_empty(const struct ngui_rect *r)
{
	return r->w <= 0 || r->h <= 0;
}

static int rect_intersect(const struct ngui_rect *a, const struct ngui_rect *b,
			  struct ngui_rect *out)
{
	int x0 = a->x > b->x ? a->x : b->x;
	int y0 = a->y > b->y ? a->y : b->y;
	int x1 = a->x + a->w < b->x + b->w ? a->x + a->w : b->x + b->w;
	int y1 = a->y + a->h < b->y + b->h ? a->y + a->h : b->y + b->h;

	out->x = x0;
	out->y = y0;
	out->w = x1 - x0;
	out->h = y1 - y0;
	return !rect_empty(out);
}

static struct ngui_rect rect_make(int x, int y, int w, int h)
{
	struct ngui_rect r;

	r.x = x;
	r.y = y;
	r.w = w;
	r.h = h;
	return r;
}

int ngui_rect_contains(const struct ngui_rect *r, int x, int y)
{
	return x >= r->x && y >= r->y && x < r->x + r->w && y < r->y + r->h;
}

void ngui_init(struct ngui *ui, unsigned short *fb, int w, int h)
{
	unsigned int i;

	for (i = 0; i < sizeof(*ui); i++)
		((unsigned char *)ui)[i] = 0;
	ui->px = fb;
	ui->w = w;
	ui->h = h;
	ui->theme = ngui_theme_dark;
	ui->font_px = 14;
	ui->nclip = 0;
	ui->dirty = 1;
	ui->caret_on = 1;
	ui->last_blink = u_ticks_ms();
	ui->motion_ms = ui->last_blink;
	ui->last_mouse_x = -1;
	ui->last_mouse_y = -1;
	ui->win_id = -1;
	ui->win_select = -1;
}

void ngui_font_attach(struct ngui *ui)
{
	if (!ui || ui->font)
		return;
	ui->font_px = 14;
	ui->font = ufont_face_open_path("/ramfs/fonts/sans.ttf");
	if (!ui->font)
		return;
	ui->font_bold = ufont_face_open_path("/ramfs/fonts/sans-b.ttf");
	ui->font_italic = ufont_face_open_path("/ramfs/fonts/sans-i.ttf");
	ui->font_bold_italic = ufont_face_open_path("/ramfs/fonts/sans-bi.ttf");
	ui->font_mono = ufont_face_open_path("/ramfs/fonts/mono.ttf");
	if (!ui->font_bold)
		ui->font_bold = ui->font;
	if (!ui->font_italic)
		ui->font_italic = ui->font;
	if (!ui->font_bold_italic)
		ui->font_bold_italic = ui->font_bold;
}

void ngui_release(struct ngui *ui)
{
	if (!ui)
		return;
	free(ui->prev);
	ui->prev = 0;
	ui->prev_w = ui->prev_h = 0;
	ui->prev_valid = 0;
}

void ngui_font_detach(struct ngui *ui)
{
	if (!ui)
		return;
	ngui_release(ui);
	ngui_sprite_reset();
	ui->font = 0;
	ui->font_bold = 0;
	ui->font_italic = 0;
	ui->font_bold_italic = 0;
	ui->font_mono = 0;
	ui->font_emoji = 0;
	ui->emoji_loaded = 0;
	ufont_reset();
}

/* Emoji fallback is opened on first use so apps that never draw UTF-8 text
 * do not pay for it.  ufont_face_open_path() may clear the glyph cache, which
 * is safe here: callers never keep a glyph pointer across this call. */
static struct ufont_face *ngui_emoji_face(struct ngui *ui)
{
	if (!ui)
		return 0;
	if (!ui->emoji_loaded) {
		ui->emoji_loaded = 1;
		ui->font_emoji = ufont_face_open_path("/ramfs/fonts/emoji.ttf");
	}
	return ui->font_emoji;
}

void ngui_invalidate(struct ngui *ui)
{
	ui->dirty = 1;
}

void ngui_damage_rect(struct ngui *ui, struct ngui_rect r)
{
	if (!ui || r.w <= 0 || r.h <= 0)
		return;
	if (ui->frame_dmg_n < 0)
		return;
	if (ui->frame_dmg_n >= NGUI_FRAME_DMG_MAX) {
		ui->frame_dmg_n = -1;
		return;
	}
	ui->frame_dmg[ui->frame_dmg_n++] = r;
}

/* Arm the earliest tick at which an animated widget needs the next frame.
 * ngui_begin() turns a due deadline into `want`, so a window with no input
 * still redraws just often enough for the animation and stays idle
 * otherwise. */
static void ngui_anim_at(struct ngui *ui, unsigned int at)
{
	if (!ui->anim_at || (int)(at - ui->anim_at) < 0)
		ui->anim_at = at;
}

/* The open dropdown popup is painted by ngui_end_ex(), after every widget. */
static void dropdown_paint(struct ngui *ui, struct ngui_dropdown *d);

void ngui_set_focus(struct ngui *ui, unsigned int id)
{
	if (ui->focus != id) {
		ui->focus = id;
		ui->last_blink = u_ticks_ms();
		ui->caret_on = 1;
		ui->dirty = 1;
	}
}

unsigned int ngui_focus(struct ngui *ui)
{
	return ui->focus;
}

static void key_push(struct ngui *ui, int k)
{
	unsigned int next = (ui->key_head + 1) % 32;

	if (next == ui->key_tail)
		return;
	ui->keys[ui->key_head] = k;
	ui->key_head = next;
}

int ngui_key_peek(struct ngui *ui)
{
	if (ui->key_tail == ui->key_head)
		return 0;
	return ui->keys[ui->key_tail];
}

int ngui_key(struct ngui *ui)
{
	int k = ngui_key_peek(ui);

	if (!k)
		return 0;
	ui->key_tail = (ui->key_tail + 1) % 32;
	return k;
}

int ngui_begin(struct ngui *ui)
{
	struct win_info wi;
	struct win_pointer wp;
	struct win_scroll ws;
	struct win_event ev;
	unsigned int now;
	unsigned int motion_interval, hot_interval;
	int want = ui->dirty;
	int other = want ? 1 : 0;
	int motion = 0;
	int i, k;

	ui->dirty = 0;
	ui->frame_dmg_n = 0;
	ui->frame_motion_only = 0;
	ui->pressed = ui->released = 0;
	ui->right_pressed = ui->right_released = 0;
	ui->clicked = 0;
	ui->focus_claimed = 0;
	ui->hot = 0;
	ui->dropdown = 0;

	/* A dialog's ngui talks to its own window; every other caller of the
	 * implicit-window syscalls keeps the primary window. */
	if (ui->win_select >= 0 && u_win_select(ui->win_select) != 0)
		return 0;   /* the window is gone: never poll the primary's input */

	if (u_win_info(&wi) == 0) {
		ui->win_id = (int)wi.id;
		if (wi.width != (unsigned int)ui->w ||
		    wi.height != (unsigned int)ui->h) {
			if (u_win_ack_resize() == 0) {
				/* The kernel hands us a new (zeroed) back
				 * buffer after an ack; the damage shadow no
				 * longer describes it. */
				ngui_release(ui);
				ui->px = (unsigned short *)wi.fb;
				ui->w = (int)wi.width;
				ui->h = (int)wi.height;
			}
			want = 1;
			other = 1;
		} else if (wi.fb && wi.fb != (void *)ui->px) {
			ngui_release(ui);
			ui->px = (unsigned short *)wi.fb;
			want = 1;
			other = 1;
		}
	}

	if (u_win_pointer(&wp) == 0) {
		ui->mouse_x = wp.x;
		ui->mouse_y = wp.y;
		ui->buttons = wp.buttons;
		ui->inside = wp.inside ? 1 : 0;
		ui->focused = wp.focused ? 1 : 0;
	} else {
		ui->mouse_x = ui->mouse_y = 0;
		ui->buttons = 0;
		ui->inside = 0;
		ui->focused = 0;
	}

	if (u_win_scroll(&ws) == 1) {
		ui->scroll_x = ws.dx;
		ui->scroll_y = ws.dy;
		if (ws.dx || ws.dy) {
			want = 1;
			other = 1;
		}
	} else {
		ui->scroll_x = ui->scroll_y = 0;
	}

	for (i = 0; i < 16; i++) {
		int r = u_win_event(&ev);

		if (r != 1)
			break;
		if (ev.type == WIN_EV_POINTER_DOWN) {
			unsigned int b = ev.button ? ev.button : ev.buttons;

			if (b & 1) {
				ui->pressed |= 1;
				ui->press_x = ev.x;
				ui->press_y = ev.y;
				ui->clicked = 1;
			}
			if (b & 2) {
				ui->right_pressed |= 1;
				ui->right_press_x = ev.x;
				ui->right_press_y = ev.y;
			}
		} else if (ev.type == WIN_EV_CLOSE) {
			ui->close_requested = 1;
			want = 1;
			other = 1;
		} else if (ev.type == WIN_EV_POINTER_UP) {
			unsigned int b = ev.button ? ev.button :
				(~ev.buttons & 3);

			if (b & 1) {
				ui->released |= 1;
				ui->release_x = ev.x;
				ui->release_y = ev.y;
			}
			if (b & 2) {
				ui->right_released |= 1;
				ui->right_release_x = ev.x;
				ui->right_release_y = ev.y;
			}
		}
	}

	for (i = 0; i < 32; i++) {
		k = u_key_poll();
		if (!k)
			break;
		key_push(ui, k);
		want = 1;
		other = 1;
	}
	if (ui->win_select >= 0)
		u_win_select(-1);

	now = u_ticks_ms();
	/* A full frame on a slow CPU can cost far more than the poll
	 * interval; stretch the hover repaint interval by the measured frame
	 * cost so a sweep across widgets cannot saturate the machine. */
	motion_interval = NGUI_MOTION_REDRAW_MS + ui->frame_ms * 2;
	if (motion_interval > NGUI_MOTION_REDRAW_MAX_MS)
		motion_interval = NGUI_MOTION_REDRAW_MAX_MS;
	hot_interval = motion_interval * 2;
	if (hot_interval > NGUI_MOTION_REDRAW_MAX_MS)
		hot_interval = NGUI_MOTION_REDRAW_MAX_MS;
	if (ui->anim_at && (int)(now - ui->anim_at) >= 0) {
		ui->anim_at = 0;
		want = 1;
		other = 1;
	}
	if (ui->focus) {
		if (now - ui->last_blink >= 500) {
			ui->last_blink = now;
			ui->caret_on = !ui->caret_on;
			want = 1;
			other = 1;
		}
	} else {
		ui->caret_on = 1;
	}

	/* Press events reach only the window holding the pointer capture, so
	 * `held` marks a drag that this window owns. */
	if (ui->pressed || ui->right_pressed)
		ui->held = 1;
	if (!(ui->buttons & 3))
		ui->held = 0;

	if (ui->inside != ui->last_inside) {
		want = 1;
		motion = 1;
		ui->motion_pending = 0;
		ui->motion_ms = now;
	} else if ((ui->inside || ui->held) &&
		   (ui->mouse_x != ui->last_mouse_x ||
		    ui->mouse_y != ui->last_mouse_y)) {
		/* Hover feedback needs a repaint, but not one per mouse
		 * report.  While the pointer stays inside the region painted
		 * as hovered last frame the highlight usually cannot change
		 * (it is often a large inert page/list body), so use a longer
		 * interval there -- but never skip it entirely: a container
		 * can hold interactive widgets, and moving onto one must still
		 * draw its hover.  A held button is a drag, which stays at
		 * full rate. */
		if (ui->buttons || ui->held) {
			ui->motion_ms = now;
			ui->motion_pending = 0;
			want = 1;
			motion = 1;
		} else if (ui->inside && ui->hot_painted_valid &&
			   ngui_rect_contains(&ui->hot_painted,
					      ui->mouse_x, ui->mouse_y)) {
			ui->motion_pending = 1;
			if ((unsigned int)(now - ui->motion_ms) >=
			    hot_interval) {
				ui->motion_ms = now;
				ui->motion_pending = 0;
				want = 1;
				motion = 1;
			}
		} else {
			ui->motion_pending = 1;
			if ((unsigned int)(now - ui->motion_ms) >=
			    motion_interval) {
				ui->motion_ms = now;
				ui->motion_pending = 0;
				want = 1;
				motion = 1;
			}
		}
	} else if (ui->motion_pending &&
		   (unsigned int)(now - ui->motion_ms) >= motion_interval) {
		ui->motion_ms = now;
		ui->motion_pending = 0;
		want = 1;
		motion = 1;
	}
	if (ui->focused != ui->last_focused) {
		want = 1;
		other = 1;
	}
	ui->last_mouse_x = ui->mouse_x;
	ui->last_mouse_y = ui->mouse_y;
	ui->last_inside = ui->inside;
	ui->last_focused = ui->focused;

	if (ui->pressed || ui->released || ui->right_pressed ||
	    ui->right_released) {
		want = 1;
		other = 1;
	}
	if (want)
		ui->motion_pending = 0;
	ui->frame_motion_only = want && !other && motion &&
				!ui->buttons && !ui->held;
	/* The widgets of the frame record the regions they paint hovered;
	 * whatever stays unrecorded keeps the old repaint-on-motion
	 * behaviour.  Reset for every call, not only a requested frame: an
	 * app may draw anyway (redraw_now()), and the frame cost needs a
	 * start time in either case. */
	ui->hot_region_valid = 0;
	ui->frame_t0 = now;
	ui->cursor_frame = want;
	if (want)
		ui->cursor = CURSOR_DEFAULT;
	return want;
}

void ngui_set_cursor(struct ngui *ui, int shape)
{
	ui->cursor = shape;
}

void ngui_hot_rect(struct ngui *ui, struct ngui_rect r)
{
	if (!ui->inside || !ngui_rect_contains(&r, ui->mouse_x, ui->mouse_y))
		return;
	if (ui->nclip > 0 &&
	    !ngui_rect_contains(&ui->clip[ui->nclip - 1], ui->mouse_x,
				ui->mouse_y))
		return;
	ui->hot_region = r;
	ui->hot_region_valid = 1;
}

int ngui_cursor_rect(struct ngui *ui, struct ngui_rect r, int shape)
{
	if (!ui->inside || !ngui_rect_contains(&r, ui->mouse_x, ui->mouse_y))
		return 0;
	if (ui->nclip > 0 &&
	    !ngui_rect_contains(&ui->clip[ui->nclip - 1], ui->mouse_x,
				ui->mouse_y))
		return 0;
	ui->cursor = shape;
	ngui_hot_rect(ui, r);
	return 1;
}

/* Allocate (or grow) the damage shadow to the current canvas size. */
static int ngui_shadow_alloc(struct ngui *ui)
{
	size_t bytes;

	if (ui->prev && ui->prev_w == (unsigned int)ui->w &&
	    ui->prev_h == (unsigned int)ui->h)
		return 1;
	free(ui->prev);
	ui->prev = 0;
	ui->prev_w = ui->prev_h = 0;
	ui->prev_valid = 0;
	if (ui->w <= 0 || ui->h <= 0)
		return 0;
	bytes = (size_t)ui->w * (size_t)ui->h * 2u;
	ui->prev = (unsigned short *)malloc(bytes);
	if (!ui->prev)
		return 0;
	ui->prev_w = (unsigned int)ui->w;
	ui->prev_h = (unsigned int)ui->h;
	return 1;
}

static void ngui_shadow_copy(struct ngui *ui, int x, int y, int w, int h)
{
	int row;

	for (row = y; row < y + h; row++) {
		unsigned short *d = ui->prev + (unsigned long)row * ui->w + x;
		const unsigned short *s = ui->px + (unsigned long)row * ui->w + x;
		unsigned int bytes = (unsigned int)w * 2u;

#if defined(__i386__)
		if ((((unsigned long)d | (unsigned long)s) & 3u) == 0 &&
		    (bytes & 3u) == 0) {
			unsigned int n = bytes >> 2;

			__asm__ volatile ("cld; rep movsl"
					  : "+D"(d), "+c"(n), "+S"(s)
					  :
					  : "memory");
			continue;
		}
#endif
		memcpy(d, s, bytes);
	}
}

/* Publish the frame.  With a shadow we present only the bounding rectangle
 * of the pixels that actually changed: a hover, a caret blink or a
 * scrollbar step then costs a small copy and composite instead of the whole
 * window.  Without memory for the shadow, fall back to the full canvas. */
static void ngui_present_frame(struct ngui *ui)
{
	struct ngui_rect d;

	if (ui->frame_full) {
		/* Scrolling shifts most of the visible pane: presenting the
		 * whole canvas is cheaper than a full-window pixel diff plus
		 * a second shadow copy, especially with a VRAM window canvas
		 * the WM composites with the 2D engine.  The shadow is stale
		 * now; the next non-scroll frame refreshes it in one pass. */
		if (u_win_present() != 0)
			ui->dirty = 1;
		ui->prev_valid = 0;
		return;
	}
	if (!ngui_shadow_alloc(ui)) {
		if (u_win_present() != 0)
			ui->dirty = 1;
		return;
	}
	if (!ui->prev_valid) {
		if (u_win_present() != 0) {
			ui->dirty = 1;
			return;
		}
		ngui_shadow_copy(ui, 0, 0, ui->w, ui->h);
		ui->prev_valid = 1;
		return;
	}
	if (ui->frame_dmg_n > 0) {
		int i;

		for (i = 0; i < ui->frame_dmg_n; i++) {
			struct ngui_rect r = ui->frame_dmg[i];

			if (r.x < 0) {
				r.w += r.x;
				r.x = 0;
			}
			if (r.y < 0) {
				r.h += r.y;
				r.y = 0;
			}
			if (r.x + r.w > ui->w)
				r.w = ui->w - r.x;
			if (r.y + r.h > ui->h)
				r.h = ui->h - r.y;
			if (r.w <= 0 || r.h <= 0)
				continue;
			if (u_win_present_rect(r.x, r.y, (unsigned int)r.w,
					       (unsigned int)r.h) != 0) {
				ui->dirty = 1;
				ui->prev_valid = 0;
				return;
			}
			ngui_shadow_copy(ui, r.x, r.y, r.w, r.h);
		}
		return;
	}
	if (!ngui_diff_rect(ui->px, ui->prev, ui->w, ui->h, &d))
		return;
	if (u_win_present_rect(d.x, d.y, (unsigned int)d.w,
			       (unsigned int)d.h) != 0) {
		ui->dirty = 1;
		ui->prev_valid = 0;
		return;
	}
	ngui_shadow_copy(ui, d.x, d.y, d.w, d.h);
}

void ngui_end_ex(struct ngui *ui, int present)
{
	int drawn;

	if (ui->win_select >= 0 && u_win_select(ui->win_select) != 0)
		present = 0, ui->cursor_frame = 0;
	/* Only a frame that reached the screen sets the hover record; an app
	 * that polled without drawing keeps the previous one.  (A frame drawn
	 * without ngui_begin() returning 1, like redraw_now(), still counts.) */
	drawn = present;
	/* The open dropdown popup belongs above every widget, so it is
	 * painted now rather than where the control sits in the draw order. */
	{
		int had_dropdown = ui->dropdown && ui->dropdown->open;

		if (had_dropdown)
			dropdown_paint(ui, ui->dropdown);
		ui->dropdown = 0;
		/* A popup paints outside the app's rectangles. */
		if (had_dropdown)
			ui->frame_dmg_n = 0;
	}
	if (present)
		ngui_present_frame(ui);
	/* Only a redrawn frame has evaluated every widget's hover state. */
	if (ui->cursor_frame && ui->cursor != ui->cursor_sent &&
	    u_win_set_cursor(ui->cursor) == 0)
		ui->cursor_sent = ui->cursor;
	if (ui->win_select >= 0)
		u_win_select(-1);
	ui->cursor_frame = 0;
	/* Commit the frame: the region painted as hovered under the pointer
	 * (motion inside it needs no repaint) and what the frame cost, which
	 * sets the hover repaint interval of the next frames. */
	if (drawn) {
		unsigned int dt = u_ticks_ms() - ui->frame_t0;

		ui->hot_painted = ui->hot_region;
		ui->hot_painted_valid = ui->hot_region_valid;
		if (dt > 1000)
			dt = 1000;
		ui->frame_ms = (ui->frame_ms * 3 + dt) / 4;
	}

	if (ui->clicked && !ui->focus_claimed)
		ui->focus = 0;
	/* Only the release edge ends a press.  The sampled button state is not
	 * synchronized with the event queue: it can read 0 for a frame before
	 * the release event is delivered.  Clearing active on "!buttons" made
	 * clicks fire only when the two happened to land in the same frame. */
	if (ui->released)
		ui->active = 0;

	ui->frame_full = 0;
	ui->frame_dmg_n = 0;
	ui->pressed = ui->released = 0;
	ui->clicked = 0;
	ui->focus_claimed = 0;
	ui->press_x = ui->press_y = 0;
	ui->release_x = ui->release_y = 0;
}

void ngui_end(struct ngui *ui)
{
	ngui_end_ex(ui, 1);
}

struct ngui_rect ngui_cut_top(struct ngui_rect *r, int h)
{
	struct ngui_rect out = *r;

	if (h < 0)
		h = 0;
	if (h > r->h)
		h = r->h;
	out.h = h;
	r->y += h;
	r->h -= h;
	return out;
}

struct ngui_rect ngui_cut_bottom(struct ngui_rect *r, int h)
{
	struct ngui_rect out = *r;

	if (h < 0)
		h = 0;
	if (h > r->h)
		h = r->h;
	out.y = r->y + r->h - h;
	out.h = h;
	r->h -= h;
	return out;
}

struct ngui_rect ngui_cut_left(struct ngui_rect *r, int w)
{
	struct ngui_rect out = *r;

	if (w < 0)
		w = 0;
	if (w > r->w)
		w = r->w;
	out.w = w;
	r->x += w;
	r->w -= w;
	return out;
}

struct ngui_rect ngui_cut_right(struct ngui_rect *r, int w)
{
	struct ngui_rect out = *r;

	if (w < 0)
		w = 0;
	if (w > r->w)
		w = r->w;
	out.x = r->x + r->w - w;
	out.w = w;
	r->w -= w;
	return out;
}

void ngui_inset(struct ngui_rect *r, int n)
{
	r->x += n;
	r->y += n;
	r->w -= n * 2;
	r->h -= n * 2;
	if (r->w < 0)
		r->w = 0;
	if (r->h < 0)
		r->h = 0;
}

void ngui_push_clip(struct ngui *ui, struct ngui_rect r)
{
	struct ngui_rect out;
	struct ngui_rect canvas;

	if (ui->nclip >= NGUI_CLIP_MAX)
		return;
	canvas = rect_make(0, 0, ui->w, ui->h);
	if (!rect_intersect(&r, &canvas, &out))
		out = rect_make(0, 0, 0, 0);
	if (ui->nclip > 0) {
		struct ngui_rect clipped = out;

		if (!rect_intersect(&clipped, &ui->clip[ui->nclip - 1], &out))
			out = rect_make(0, 0, 0, 0);
	}
	ui->clip[ui->nclip++] = out;
}

void ngui_pop_clip(struct ngui *ui)
{
	if (ui->nclip > 0)
		ui->nclip--;
}

static int pixel_visible(struct ngui *ui, int x, int y)
{
	struct ngui_rect *c;

	if (x < 0 || y < 0 || x >= ui->w || y >= ui->h)
		return 0;
	if (ui->nclip <= 0)
		return 1;
	c = &ui->clip[ui->nclip - 1];
	return x >= c->x && y >= c->y &&
	       x < c->x + c->w && y < c->y + c->h;
}

void ngui_fill_rect(struct ngui *ui, struct ngui_rect r, unsigned short color)
{
	struct ngui_rect canvas;
	int y;

	if (rect_empty(&r))
		return;
	/* Fast path: a rectangle already inside the canvas and with no clip
	 * needs no intersection work at all. */
	if (r.x >= 0 && r.y >= 0 && r.x + r.w <= ui->w && r.y + r.h <= ui->h &&
	    ui->nclip <= 0) {
		for (y = r.y; y < r.y + r.h; y++)
			ngui_fill_span(ui->px + y * ui->w + r.x, r.w, color);
		return;
	}
	canvas = rect_make(0, 0, ui->w, ui->h);
	if (!rect_intersect(&r, &canvas, &r))
		return;
	if (ui->nclip > 0 &&
	    !rect_intersect(&r, &ui->clip[ui->nclip - 1], &r))
		return;
	for (y = r.y; y < r.y + r.h; y++)
		ngui_fill_span(ui->px + y * ui->w + r.x, r.w, color);
}

void ngui_frame(struct ngui *ui, struct ngui_rect r, unsigned short color)
{
	if (r.w <= 0 || r.h <= 0)
		return;
	ngui_fill_rect(ui, rect_make(r.x, r.y, r.w, 1), color);
	ngui_fill_rect(ui, rect_make(r.x, r.y + r.h - 1, r.w, 1), color);
	if (r.h > 2) {
		ngui_fill_rect(ui, rect_make(r.x, r.y + 1, 1, r.h - 2), color);
		ngui_fill_rect(ui, rect_make(r.x + r.w - 1, r.y + 1, 1,
					     r.h - 2), color);
	}
}

/* Brighten (step > 0) or darken (step < 0) an RGB565 color for the
 * one-pixel bevel.  Green has six bits, red and blue five, so the green
 * component moves twice as far to keep the shade visually even. */
static unsigned short shade565(unsigned short c, int step)
{
	int r = (int)((c >> 11) & 0x1F) + step;
	int g = (int)((c >> 5) & 0x3F) + step * 2;
	int b = (int)(c & 0x1F) + step;

	if (r < 0)
		r = 0;
	if (r > 0x1F)
		r = 0x1F;
	if (g < 0)
		g = 0;
	if (g > 0x3F)
		g = 0x3F;
	if (b < 0)
		b = 0;
	if (b > 0x1F)
		b = 0x1F;
	return (unsigned short)((r << 11) | (g << 5) | b);
}

/* Blend an RGB565 colour toward white; t is 0 (unchanged) .. 256 (white).
 * The progress shimmer uses it for the soft highlight band. */
static unsigned short lighten565(unsigned short c, int t)
{
	int r = (int)((c >> 11) & 0x1F);
	int g = (int)((c >> 5) & 0x3F);
	int b = (int)(c & 0x1F);

	r += ((0x1F - r) * t) >> 8;
	g += ((0x3F - g) * t) >> 8;
	b += ((0x1F - b) * t) >> 8;
	return (unsigned short)((r << 11) | (g << 5) | b);
}

/* A one-pixel two-tone edge: `tl` along the top and left, `br` along the
 * bottom and right.  A raised widget lights its top/left and shades its
 * bottom/right; an inset one (a text field) swaps the tones. */
static void bevel_rect(struct ngui *ui, struct ngui_rect r,
		       unsigned short tl, unsigned short br)
{
	if (r.w <= 0 || r.h <= 0)
		return;
	ngui_fill_rect(ui, rect_make(r.x, r.y, r.w, 1), tl);
	ngui_fill_rect(ui, rect_make(r.x, r.y + r.h - 1, r.w, 1), br);
	if (r.h > 2) {
		ngui_fill_rect(ui, rect_make(r.x, r.y + 1, 1, r.h - 2), tl);
		ngui_fill_rect(ui, rect_make(r.x + r.w - 1, r.y + 1, 1,
					     r.h - 2), br);
	}
}

/* Raised button edge: lit on the top/left, shaded on the bottom/right.  A
 * pressed button inverts the bevel, so it reads as pushed in.  The hovered
 * button keeps its accent on the lit edge. */
static void button_bevel(struct ngui *ui, struct ngui_rect r,
			 unsigned short bg, int hot, int down)
{
	if (down)
		bevel_rect(ui, r, shade565(bg, -4), shade565(bg, 4));
	else if (hot)
		bevel_rect(ui, r, ui->theme.accent, shade565(bg, -4));
	else
		bevel_rect(ui, r, shade565(bg, 4), shade565(bg, -4));
}

static int ngui_isqrt(int v)
{
	int r = 0, bit = 1 << 30;

	if (v <= 0)
		return 0;
	/* Classic shift-and-subtract sqrt: bit must be the highest power
	 * of four that fits in v, and each step consumes two bits. */
	while (bit > v)
		bit >>= 2;
	while (bit) {
		if (v >= r + bit) {
			v -= r + bit;
			r = (r >> 1) + bit;
		} else {
			r >>= 1;
		}
		bit >>= 2;
	}
	return r;
}

/* ---- antialiased rounded rectangles ------------------------------------
 *
 * Each pixel row is sampled with AA_SUBS sub-scanlines.  The corner circle
 * gives the continuous edge position in eighths of a pixel, and a pixel's
 * coverage is the overlap of its one-pixel span with the shape, averaged
 * over the sub-scanlines.  Partial pixels blend their colour over the
 * canvas, so a rounded edge fades out instead of stepping. */
#define AA_SUBS 4
#define AA_FULL (AA_SUBS * 8)

/* Horizontal distance in eighths from a corner circle's centre to its arc
 * at sub-scanline y8 (eighths from the rect top), or -1 in the straight
 * part between the corners.  rad is the corner radius, h8 the height. */
static int round_dx8(int rad, int y8, int h8)
{
	int dy8, m;

	if (rad <= 0)
		return -1;
	if (y8 < rad * 8)
		dy8 = rad * 8 - y8;
	else if (y8 >= h8 - rad * 8)
		dy8 = y8 - (h8 - rad * 8);
	else
		return -1;
	m = 64 * rad * rad - dy8 * dy8;
	if (m < 0)
		m = 0;
	return ngui_isqrt(m);
}

/* Blend one pixel with coverage cov (0..AA_FULL). */
static void aa_pixel(struct ngui *ui, int x, int y, unsigned short color,
		     int cov)
{
	unsigned short *p;
	unsigned short d;
	int dr, dg, db, sr, sg, sb;

	if (cov <= 0)
		return;
	p = ui->px + y * ui->w + x;
	if (cov >= AA_FULL) {
		*p = color;
		return;
	}
	sr = color >> 11;
	sg = (color >> 5) & 63;
	sb = color & 31;
	d = *p;
	dr = d >> 11;
	dg = (d >> 5) & 63;
	db = d & 31;
	dr += ((sr - dr) * cov + AA_FULL / 2) / AA_FULL;
	dg += ((sg - dg) * cov + AA_FULL / 2) / AA_FULL;
	db += ((sb - db) * cov + AA_FULL / 2) / AA_FULL;
	*p = (unsigned short)((dr << 11) | (dg << 5) | db);
}

/* Corner radius active on this row of the rect (0 between corners). */
static int row_radius(int yy, int h, int top, int bottom)
{
	if (yy < top)
		return top;
	if (yy >= h - bottom)
		return bottom;
	return 0;
}

static void ngui_clip_bounds(struct ngui *ui, int *cx, int *cy,
			     int *cw, int *ch);

/* Fill one row of a rounded rect between its corner edges.  vx0/vx1 are
 * the rect-local visible columns. */
static void round_row_fill(struct ngui *ui, const struct ngui_rect *r,
			   int yy, int lr, int rr, unsigned short color,
			   int vx0, int vx1)
{
	int s, x, lmin, lmax, rmin, rmax, solid0, solid1;
	int xl[AA_SUBS], xr[AA_SUBS];
	int h8 = r->h * 8;

	if (lr <= 0 && rr <= 0) {
		if (vx1 > vx0)
			ngui_fill_span(ui->px + (r->y + yy) * ui->w +
				       r->x + vx0, vx1 - vx0, color);
		return;
	}
	for (s = 0; s < AA_SUBS; s++) {
		int y8 = yy * 8 + 2 * s + 1;
		int d = round_dx8(lr, y8, h8);

		xl[s] = d < 0 ? 0 : lr * 8 - d;
		d = round_dx8(rr, y8, h8);
		xr[s] = d < 0 ? r->w * 8 : (r->w - rr) * 8 + d;
	}
	lmin = lmax = xl[0];
	rmin = rmax = xr[0];
	for (s = 1; s < AA_SUBS; s++) {
		if (xl[s] < lmin) lmin = xl[s];
		if (xl[s] > lmax) lmax = xl[s];
		if (xr[s] < rmin) rmin = xr[s];
		if (xr[s] > rmax) rmax = xr[s];
	}
	solid0 = (lmax + 7) >> 3;
	solid1 = rmin >> 3;
	if (solid1 > solid0) {
		int a = solid0 > vx0 ? solid0 : vx0;
		int b = solid1 < vx1 ? solid1 : vx1;

		if (b > a)
			ngui_fill_span(ui->px + (r->y + yy) * ui->w +
				       r->x + a, b - a, color);
	}
	for (x = lmin >> 3; x < solid0; x++) {
		int cov = 0;

		if (x < vx0 || x >= vx1)
			continue;
		for (s = 0; s < AA_SUBS; s++) {
			int o = (x + 1) * 8 - xl[s];

			if (o > 8)
				o = 8;
			if (o > 0)
				cov += o;
		}
		aa_pixel(ui, r->x + x, r->y + yy, color, cov);
	}
	for (x = rmin >> 3; x < ((rmax + 7) >> 3); x++) {
		int cov = 0;

		if (x < vx0 || x >= vx1)
			continue;
		for (s = 0; s < AA_SUBS; s++) {
			int o = xr[s] - x * 8;

			if (o > 8)
				o = 8;
			if (o > 0)
				cov += o;
		}
		aa_pixel(ui, r->x + x, r->y + yy, color, cov);
	}
}

/* One side stripe of a rounded frame on one row.  The stripe follows the
 * outer corner edge and is `t` pixels wide, so its inner edge is the outer
 * edge shifted inward by t. */
static void round_side_fill(struct ngui *ui, const struct ngui_rect *r,
			    int yy, int rad, int t, int left,
			    unsigned short color, int vx0, int vx1)
{
	int s, x, emin, emax, a, b, solid0, solid1;
	int e[AA_SUBS];
	int h8 = r->h * 8;

	for (s = 0; s < AA_SUBS; s++) {
		int d = round_dx8(rad, yy * 8 + 2 * s + 1, h8);

		if (left)
			e[s] = d < 0 ? 0 : rad * 8 - d;
		else
			e[s] = d < 0 ? r->w * 8 :
				      (r->w - rad) * 8 + d;
	}
	emin = emax = e[0];
	for (s = 1; s < AA_SUBS; s++) {
		if (e[s] < emin) emin = e[s];
		if (e[s] > emax) emax = e[s];
	}
	if (left) {
		solid0 = (emax + 7) >> 3;
		solid1 = (emin + 8 * t) >> 3;
		a = emin >> 3;
		b = (emax + 8 * t + 7) >> 3;
	} else {
		solid0 = emax <= 8 * t ? 0 : (emax - 8 * t + 7) >> 3;
		solid1 = emin >> 3;
		a = emin <= 8 * t ? 0 : (emin - 8 * t) >> 3;
		b = (emax + 7) >> 3;
	}
	if (solid1 > solid0) {
		int x0 = solid0 > vx0 ? solid0 : vx0;
		int x1 = solid1 < vx1 ? solid1 : vx1;

		if (x1 > x0)
			ngui_fill_span(ui->px + (r->y + yy) * ui->w +
				       r->x + x0, x1 - x0, color);
	}
	if (a < vx0) a = vx0;
	if (b > vx1) b = vx1;
	for (x = a; x < b; x++) {
		int cov = 0;

		if (x >= solid0 && x < solid1)
			continue;
		for (s = 0; s < AA_SUBS; s++) {
			int outer, inner;

			if (left) {
				outer = (x + 1) * 8 - e[s];
				inner = (x + 1) * 8 - (e[s] + 8 * t);
			} else {
				outer = e[s] - x * 8;
				inner = (e[s] - 8 * t) - x * 8;
			}
			if (outer > 8) outer = 8;
			if (outer > 0) cov += outer;
			if (inner > 8) inner = 8;
			if (inner > 0) cov -= inner;
		}
		aa_pixel(ui, r->x + x, r->y + yy, color, cov);
	}
}

void ngui_fill_round_rect(struct ngui *ui, struct ngui_rect r,
			  int tl, int tr, int br, int bl,
			  unsigned short color)
{
	int y, half, cx, cy, cw, ch, vx0, vx1;

	if (rect_empty(&r))
		return;
	half = r.w < r.h ? r.w / 2 : r.h / 2;
	if (tl > half) tl = half;
	if (tr > half) tr = half;
	if (br > half) br = half;
	if (bl > half) bl = half;
	if (tl <= 0 && tr <= 0 && br <= 0 && bl <= 0) {
		ngui_fill_rect(ui, r, color);
		return;
	}
	ngui_clip_bounds(ui, &cx, &cy, &cw, &ch);
	if (cw <= 0 || ch <= 0)
		return;
	vx0 = cx - r.x;
	vx1 = cx + cw - r.x;
	if (vx0 < 0) vx0 = 0;
	if (vx1 > r.w) vx1 = r.w;
	if (vx0 >= vx1)
		return;
	y = cy > r.y ? cy : r.y;
	for (; y < r.y + r.h && y < cy + ch; y++) {
		int yy = y - r.y;

		round_row_fill(ui, &r, yy, row_radius(yy, r.h, tl, bl),
			       row_radius(yy, r.h, tr, br), color, vx0, vx1);
	}
}

int ngui_round_coverage(struct ngui_rect r, int tl, int tr, int br, int bl,
			int x, int y)
{
	int half, xx, yy, lr, rr, s, cov = 0, h8;

	if (x < r.x || y < r.y || x >= r.x + r.w || y >= r.y + r.h)
		return 0;
	if (r.w <= 0 || r.h <= 0)
		return 0;
	half = r.w < r.h ? r.w / 2 : r.h / 2;
	if (tl > half) tl = half;
	if (tr > half) tr = half;
	if (br > half) br = half;
	if (bl > half) bl = half;
	if (tl <= 0 && tr <= 0 && br <= 0 && bl <= 0)
		return AA_FULL;
	xx = x - r.x;
	yy = y - r.y;
	lr = row_radius(yy, r.h, tl, bl);
	rr = row_radius(yy, r.h, tr, br);
	if (xx >= lr && xx < r.w - rr)
		return AA_FULL;
	for (s = 0; s < AA_SUBS; s++) {
		int y8 = yy * 8 + 2 * s + 1;
		int d = round_dx8(lr, y8, h8 = r.h * 8);
		int xl = d < 0 ? 0 : lr * 8 - d;
		int xr;
		int a, b;

		d = round_dx8(rr, y8, h8);
		xr = d < 0 ? r.w * 8 : (r.w - rr) * 8 + d;
		a = xx * 8;
		if (a < xl)
			a = xl;
		b = (xx + 1) * 8;
		if (b > xr)
			b = xr;
		if (b > a)
			cov += b - a;
	}
	return cov;
}

void ngui_frame_round(struct ngui *ui, struct ngui_rect r,
		      int tl, int tr, int br, int bl, int thickness,
		      unsigned short color)
{
	int y, half, cx, cy, cw, ch, vx0, vx1;

	if (rect_empty(&r))
		return;
	if (thickness < 1)
		thickness = 1;
	half = r.w < r.h ? r.w / 2 : r.h / 2;
	if (tl > half) tl = half;
	if (tr > half) tr = half;
	if (br > half) br = half;
	if (bl > half) bl = half;
	if (tl <= 0 && tr <= 0 && br <= 0 && bl <= 0) {
		ngui_frame(ui, r, color);
		return;
	}
	ngui_clip_bounds(ui, &cx, &cy, &cw, &ch);
	if (cw <= 0 || ch <= 0)
		return;
	vx0 = cx - r.x;
	vx1 = cx + cw - r.x;
	if (vx0 < 0) vx0 = 0;
	if (vx1 > r.w) vx1 = r.w;
	if (vx0 >= vx1)
		return;
	y = cy > r.y ? cy : r.y;
	for (; y < r.y + r.h && y < cy + ch; y++) {
		int yy = y - r.y;
		int lr = row_radius(yy, r.h, tl, bl);
		int rr = row_radius(yy, r.h, tr, br);

		if (yy < thickness || yy >= r.h - thickness) {
			round_row_fill(ui, &r, yy, lr, rr, color, vx0, vx1);
		} else {
			round_side_fill(ui, &r, yy, lr, thickness, 1, color,
					vx0, vx1);
			round_side_fill(ui, &r, yy, rr, thickness, 0, color,
					vx0, vx1);
		}
	}
}

static void ngui_pixel(struct ngui *ui, int x, int y, unsigned short color)
{
	if (pixel_visible(ui, x, y))
		ui->px[y * ui->w + x] = color;
}

void ngui_line(struct ngui *ui, int x0, int y0, int x1, int y1,
	       unsigned short color)
{
	int dx = x1 - x0;
	int dy = y1 - y0;
	int sx = dx < 0 ? -1 : 1;
	int sy = dy < 0 ? -1 : 1;
	int err, e2;

	if (dx < 0)
		dx = -dx;
	if (dy < 0)
		dy = -dy;
	dy = -dy;
	err = dx + dy;
	for (;;) {
		ngui_pixel(ui, x0, y0, color);
		if (x0 == x1 && y0 == y1)
			break;
		e2 = err * 2;
		if (e2 >= dy) {
			err += dy;
			x0 += sx;
		}
		if (e2 <= dx) {
			err += dx;
			y0 += sy;
		}
	}
}

static void ngui_bitmap_glyph(struct ngui *ui, int x, int y, unsigned char c,
			      unsigned short color, int scale, int bold)
{
	const unsigned char *g = &font_8x16[(unsigned int)c * FONT_8X16_ROWS];
	int row, col, sx, sy;

	if (scale < 1)
		scale = 1;
	for (row = 0; row < FONT_8X16_ROWS; row++) {
		unsigned char bits = g[row];

		if (!bits)
			continue;
		for (col = 0; col < 8; col++) {
			if (!(bits & (0x80u >> col)))
				continue;
			for (sy = 0; sy < scale; sy++) {
				for (sx = 0; sx < scale; sx++) {
					ngui_pixel(ui,
						   x + col * scale + sx +
							(bold && scale == 1 ? 1 : 0),
						   y + row * scale + sy,
						   color);
				}
			}
			if (bold && scale > 1)
				ngui_pixel(ui, x + col * scale + scale,
					   y + row * scale, color);
		}
	}
}

static struct ufont_face *ngui_face(struct ngui *ui, int bold, int italic,
				    int mono)
{
	struct ufont_face *f;

	if (!ui)
		return 0;
	if (mono && ui->font_mono)
		f = ui->font_mono;
	else if (bold && italic)
		f = ui->font_bold_italic;
	else if (bold)
		f = ui->font_bold;
	else if (italic)
		f = ui->font_italic;
	else
		f = ui->font;
	if (!f)
		f = ui->font;
	return f;
}

static void ngui_clip_bounds(struct ngui *ui, int *cx, int *cy,
			     int *cw, int *ch)
{
	struct ngui_rect r = { 0, 0, ui->w, ui->h };
	int i;

	for (i = 0; i < ui->nclip; i++) {
		struct ngui_rect out;

		if (!rect_intersect(&r, &ui->clip[i], &out)) {
			r.w = r.h = 0;
			break;
		}
		r = out;
	}
	*cx = r.x;
	*cy = r.y;
	*cw = r.w;
	*ch = r.h;
}

int ngui_text_ascent_face(struct ngui *ui, struct ufont_face *face, int px,
			  int mono)
{
	struct ufont_face *f = face ? face : ngui_face(ui, 0, 0, mono);
	struct ufont_metrics m;

	if (f) {
		ufont_metrics(f, px, &m);
		return m.ascent;
	}
	return 16 * (px >= 24 ? 2 : 1);
}

int ngui_text_ascent(struct ngui *ui, int px, int mono)
{
	return ngui_text_ascent_face(ui, 0, px, mono);
}

int ngui_text_line_height_face(struct ngui *ui, struct ufont_face *face,
			       int px, int mono)
{
	struct ufont_face *f = face ? face : ngui_face(ui, 0, 0, mono);
	struct ufont_metrics m;

	if (f) {
		ufont_metrics(f, px, &m);
		return m.line_height;
	}
	return 16 * (px >= 24 ? 2 : 1);
}

int ngui_text_line_height(struct ngui *ui, int px, int mono)
{
	return ngui_text_line_height_face(ui, 0, px, mono);
}

unsigned int ngui_text_width_face(struct ngui *ui, struct ufont_face *face,
				  const char *s, unsigned int n, int px,
				  int bold, int italic, int mono)
{
	struct ufont_face *f = face ? face : ngui_face(ui, bold, italic, mono);
	int scale;

	if (f)
		return (unsigned int)ufont_text_width(f, px, s, (int)n, 0);
	scale = px >= 24 ? 2 : 1;
	return n * 8u * (unsigned int)scale;
}

unsigned int ngui_text_width_px(struct ngui *ui, const char *s, unsigned int n,
				int px, int bold, int italic, int mono)
{
	return ngui_text_width_face(ui, 0, s, n, px, bold, italic, mono);
}

unsigned int ngui_text_width_ui(struct ngui *ui, const char *s)
{
	return ngui_text_width_px(ui, s, slen(s),
				  ui ? ui->font_px : 14, 0, 0, 0);
}

unsigned int ngui_text_width(const char *s)
{
	return slen(s) * 8;
}

unsigned int ngui_text_width_n(const char *s, unsigned int n, int scale)
{
	(void)s;
	if (scale < 1)
		scale = 1;
	return n * 8u * (unsigned int)scale;
}

static void ngui_text_px_common(struct ngui *ui, struct ufont_face *face,
				int x, int y, const char *s, unsigned int n,
				unsigned short color, int px, int bold,
				int italic, int mono)
{
	struct ufont_face *f = face ? face : ngui_face(ui, bold, italic, mono);
	int scale, i, pen = 0, ascent;
	int cx, cy, cw, ch;

	if (!ui || !ui->px || !s)
		return;
	if (!f) {
		scale = px >= 24 ? 2 : 1;
		for (i = 0; i < (int)n && s[i]; i++)
			ngui_bitmap_glyph(ui, x + i * 8 * scale, y,
					  (unsigned char)s[i], color,
					  scale, bold);
		return;
	}
	ascent = ngui_text_ascent_face(ui, face, px, mono);
	ngui_clip_bounds(ui, &cx, &cy, &cw, &ch);
	for (i = 0; i < (int)n && s[i]; i++) {
		const struct ufont_glyph *g =
			ufont_glyph(f, px, (unsigned char)s[i]);

		if (!g) {
			pen += 8 << 6;
			continue;
		}
		ufont_blit_rgb565(ui->px, ui->w, ui->h,
				  x + (pen >> 6), y + ascent, g, color,
				  cx, cy, cw, ch);
		pen += g->advance;
	}
}

void ngui_text_px(struct ngui *ui, int x, int y, const char *s,
		  unsigned int n, unsigned short color, int px, int bold,
		  int italic, int mono)
{
	ngui_text_px_common(ui, 0, x, y, s, n, color, px, bold, italic, mono);
}

/* ---- UTF-8 text with an emoji fallback face --------------------------- */

static int utf8_skip_cp(unsigned int cp)
{
	return cp == 0x200B || cp == 0x200C || cp == 0x200D ||
	       cp == 0xFE0E || cp == 0xFE0F;
}

/* Advance of one codepoint in 26.6 pixels, choosing the primary face, then
 * the lazily loaded emoji face, then '?'. */
static int ngui_utf8_advance(struct ngui *ui, struct ufont_face *f,
			     int px, unsigned int cp)
{
	struct ufont_face *emoji;

	if (utf8_skip_cp(cp) || !f)
		return 0;
	if (ufont_has_glyph(f, cp))
		return ufont_advance_cp(f, px, cp);
	emoji = ngui_emoji_face(ui);
	if (emoji && ufont_has_glyph(emoji, cp))
		return ufont_advance_cp(emoji, px, cp);
	return ufont_advance_cp(f, px, '?');
}

unsigned int ngui_text_width_face_utf8(struct ngui *ui,
				       struct ufont_face *face,
				       const char *s, unsigned int n,
				       int px, int bold, int italic,
				       int mono)
{
	struct ufont_face *f = face ? face : ngui_face(ui, bold, italic, mono);
	int i = 0, total = 0;

	if (!f)
		return n * 8u * (px >= 24 ? 2u : 1u);
	{
		unsigned int prev = 0;
		int have_prev = 0;

		while (i < (int)n) {
			unsigned int cp = ufont_utf8_next(s, &i, (int)n);

			if (have_prev && cp != 0 && prev != 0)
				total += ufont_kerning_cp(f, px, prev, cp);
			total += ngui_utf8_advance(ui, f, px, cp);
			prev = cp;
			have_prev = 1;
		}
	}
	return (unsigned int)((total + 32) >> 6);
}

static const struct ufont_glyph *ngui_utf8_glyph(struct ngui *ui,
						 struct ufont_face *f,
						 int px, unsigned int cp,
						 struct ufont_face **used)
{
	struct ufont_face *emoji;
	const struct ufont_glyph *g;

	*used = f;
	if (utf8_skip_cp(cp) || !f)
		return 0;
	if (ufont_has_glyph(f, cp)) {
		g = ufont_glyph(f, px, cp);
		if (g)
			return g;
	}
	emoji = ngui_emoji_face(ui);
	if (emoji && ufont_has_glyph(emoji, cp)) {
		g = ufont_glyph(emoji, px, cp);
		if (g) {
			*used = emoji;
			return g;
		}
	}
	*used = f;
	return ufont_glyph(f, px, '?');
}

static void ngui_text_px_utf8_common_ex(struct ngui *ui,
					struct ufont_face *face,
					int x, int y, const char *s,
					unsigned int n, unsigned short color,
					int px, int bold, int italic,
					int mono, int embolden)
{
	struct ufont_face *f = face ? face : ngui_face(ui, bold, italic, mono);
	int i = 0, pen = 0, ascent;
	int cx, cy, cw, ch;

	if (!ui || !ui->px || !s)
		return;
	if (!f) {
		ngui_text_px_common(ui, face, x, y, s, n, color, px, bold,
				    italic, mono);
		return;
	}
	ascent = ngui_text_ascent_face(ui, face, px, mono);
	ngui_clip_bounds(ui, &cx, &cy, &cw, &ch);
	{
		unsigned int prev = 0;
		int have_prev = 0;

		while (i < (int)n) {
			unsigned int cp = ufont_utf8_next(s, &i, (int)n);
			struct ufont_face *used;
			const struct ufont_glyph *g;

			if (utf8_skip_cp(cp))
				continue;
			if (have_prev && cp != 0 && prev != 0)
				pen += ufont_kerning_cp(f, px, prev, cp);
			g = ngui_utf8_glyph(ui, f, px, cp, &used);
			if (!g) {
				pen += 8 << 6;
				prev = cp;
				have_prev = 1;
				continue;
			}
			ufont_blit_rgb565(ui->px, ui->w, ui->h,
					  x + (pen >> 6), y + ascent, g, color,
					  cx, cy, cw, ch);
			if (embolden)
				ufont_blit_rgb565(ui->px, ui->w, ui->h,
						  x + (pen >> 6) + 1, y + ascent, g,
						  color, cx, cy, cw, ch);
			pen += g->advance;
			prev = cp;
			have_prev = 1;
		}
	}
}

static void ngui_text_px_utf8_common(struct ngui *ui, struct ufont_face *face,
				     int x, int y, const char *s,
				     unsigned int n, unsigned short color,
				     int px, int bold, int italic, int mono)
{
	ngui_text_px_utf8_common_ex(ui, face, x, y, s, n, color, px, bold,
				    italic, mono, 0);
}

void ngui_text_px_face_utf8(struct ngui *ui, struct ufont_face *face,
			    int x, int y, const char *s, unsigned int n,
			    unsigned short color, int px, int bold,
			    int italic, int mono)
{
	ngui_text_px_utf8_common(ui, face, x, y, s, n, color, px, bold,
				 italic, mono);
}

/* Face-aware UTF-8 draw with optional CSS synthetic bold (embolden): used
 * when a 600/700 request matched a face lighter than 600, as Chrome does
 * for a family that ships only 400/500. */
void ngui_text_px_face_utf8_ex(struct ngui *ui, struct ufont_face *face,
			       int x, int y, const char *s, unsigned int n,
			       unsigned short color, int px, int bold,
			       int italic, int mono, int embolden)
{
	ngui_text_px_utf8_common_ex(ui, face, x, y, s, n, color, px, bold,
				    italic, mono, embolden);
}

void ngui_text_n_utf8(struct ngui *ui, int x, int y, const char *s,
		      unsigned int n, unsigned short color)
{
	ngui_text_px_utf8_common(ui, 0, x, y, s, n, color,
				 ui ? ui->font_px : 14, 0, 0, 0);
}

void ngui_text_utf8(struct ngui *ui, int x, int y, const char *s,
		    unsigned short color)
{
	ngui_text_n_utf8(ui, x, y, s, s ? slen(s) : 0, color);
}

unsigned int ngui_text_width_utf8(struct ngui *ui, const char *s)
{
	return ngui_text_width_face_utf8(ui, 0, s, s ? slen(s) : 0,
					 ui ? ui->font_px : 14, 0, 0, 0);
}

void ngui_text_ellipsis_utf8(struct ngui *ui, struct ngui_rect r,
			     int x, int y, const char *s,
			     unsigned short color)
{
	unsigned int n = s ? slen(s) : 0;
	unsigned int best = 0;
	int i = 0;
	struct ufont_face *f;
	int avail = r.x + r.w - x;
	int dots, px;

	if (!ui || !s)
		return;
	if (avail <= 0)
		return;
	f = ngui_face(ui, 0, 0, 0);
	if (!f) {
		/* No scalable face: the UTF-8 path degenerates to one
		 * bitmap cell per byte, which is what ngui_text_ellipsis()
		 * does without a face. */
		ngui_text_ellipsis(ui, r, x, y, s, color);
		return;
	}
	px = ui->font_px;
	dots = (int)ngui_text_width_utf8(ui, "...");
	{
		int total = 0;

		while ((unsigned int)i < n) {
			int start = (int)i;
			unsigned int cp = ufont_utf8_next(s, &i, (int)n);
			int w = ngui_utf8_advance(ui, f, px, cp);

			total += w;
			if (((total + 32) >> 6) > avail) {
				total -= w;
				i = (unsigned int)start;
				break;
			}
			best = i;
		}
		if (best == n) {
			ngui_text_utf8(ui, x, y, s, color);
			return;
		}
		if (dots >= avail)
			return;
		while (best > 0 &&
		       ((total + 32) >> 6) + dots > avail) {
			unsigned int st = best;
			int j;

			while (st > 0 && ((unsigned char)s[st - 1] &
					  0xC0) == 0x80)
				st--;
			if (st == 0)
				break;
			st--;
			j = (int)st;
			total -= ngui_utf8_advance(ui, f, px,
					ufont_utf8_next(s, &j, (int)n));
			best = st;
		}
		ngui_text_n_utf8(ui, x, y, s, best, color);
		ngui_text_utf8(ui, x + ((total + 32) >> 6), y, "...", color);
	}
}

void ngui_text_px_face(struct ngui *ui, struct ufont_face *face, int x,
		       int y, const char *s, unsigned int n,
		       unsigned short color, int px, int bold, int italic,
		       int mono)
{
	ngui_text_px_common(ui, face, x, y, s, n, color, px, bold, italic,
			    mono);
}

void ngui_text_n(struct ngui *ui, int x, int y, const char *s, unsigned int n,
		 unsigned short color)
{
	ngui_text_px(ui, x, y, s, n, color,
		     ui ? ui->font_px : 14, 0, 0, 0);
}

void ngui_text(struct ngui *ui, int x, int y, const char *s,
	       unsigned short color)
{
	ngui_text_n(ui, x, y, s, slen(s), color);
}

void ngui_text_styled(struct ngui *ui, int x, int y, const char *s,
		      unsigned int n, unsigned short color, int scale, int bold)
{
	if (scale < 1)
		scale = 1;
	if (ui && ui->font) {
		ngui_text_px(ui, x, y, s, n, color,
			     ui->font_px * scale, bold, 0, 0);
		return;
	}
	{
		unsigned int i;

		for (i = 0; i < n && s && s[i]; i++)
			ngui_bitmap_glyph(ui, x + (int)i * 8 * scale, y,
					  (unsigned char)s[i], color,
					  scale, bold);
	}
}

/* Draw a string upside down.  The whole n-character block is rotated, so the
 * first character ends up on the right; used for the mirrored corner index on
 * a playing card. */
void ngui_text_rot180(struct ngui *ui, int x, int y, const char *s,
		      unsigned int n, unsigned short color)
{
	unsigned int i;
	int row, col;

	for (i = 0; i < n && s && s[i]; i++) {
		const unsigned char *g =
			&font_8x16[(unsigned int)(unsigned char)s[i] *
				   FONT_8X16_ROWS];

		for (row = 0; row < FONT_8X16_ROWS; row++) {
			unsigned char bits = g[row];

			if (!bits)
				continue;
			for (col = 0; col < 8; col++) {
				if (!(bits & (0x80u >> col)))
					continue;
				ngui_pixel(ui,
					   x + (int)(n - 1 - i) * 8 + 7 - col,
					   y + FONT_8X16_ROWS - 1 - row,
					   color);
			}
		}
	}
}

void ngui_text_ellipsis(struct ngui *ui, struct ngui_rect r, int x, int y,
			const char *s, unsigned short color)
{
	unsigned int n = slen(s);
	int avail = r.x + r.w - x;
	unsigned int i, best = 0;
	int dots;

	if (avail <= 0)
		return;
	if (ui && ui->font) {
		struct ufont_face *f = ngui_face(ui, 0, 0, 0);
		int px = ui->font_px;
		int total = 0;

		dots = (int)ufont_text_width(f, px, "...", 3, 0);
		for (i = 0; i < n && s[i]; i++) {
			int w = ufont_advance_cp(f, px, (unsigned char)s[i]);

			total += w;
			if (((total + 32) >> 6) > avail) {
				total -= w;
				break;
			}
			best = i + 1;
		}
		if (best == n) {
			ngui_text_n(ui, x, y, s, n, color);
			return;
		}
		if (dots >= avail)
			return;
		while (best > 0 &&
		       ((total + 32) >> 6) + dots > avail) {
			total -= ufont_advance_cp(f, px,
						  (unsigned char)s[best - 1]);
			best--;
		}
		ngui_text_n(ui, x, y, s, best, color);
		ngui_text_n(ui, x + ((total + 32) >> 6), y, "...", 3, color);
		return;
	}
	{
		int max = avail / 8;

		if (max <= 0)
			return;
		if (n <= (unsigned int)max || max < 4) {
			for (i = 0; i < n && (int)i < max; i++)
				ngui_bitmap_glyph(ui, x + (int)i * 8, y,
						  (unsigned char)s[i], color, 1, 0);
			return;
		}
		for (i = 0; i < (unsigned int)(max - 3); i++)
			ngui_bitmap_glyph(ui, x + (int)i * 8, y,
					  (unsigned char)s[i], color, 1, 0);
		ngui_bitmap_glyph(ui, x + (max - 3) * 8, y, '.', color, 1, 0);
		ngui_bitmap_glyph(ui, x + (max - 2) * 8, y, '.', color, 1, 0);
		ngui_bitmap_glyph(ui, x + (max - 1) * 8, y, '.', color, 1, 0);
	}
}

/* ---- Icons ------------------------------------------------------------
 * The Adwaita symbolic masks are read once per process into BSS (not the
 * libc heap, so the browser's heap_reset() cannot free them).  The read is
 * capped at the icons this build knows: a newer bundle with appended icons
 * still works, an older one leaves the missing ids blank. */
#define NGUI_ICON_PX 16
#define NGUI_ICON_BYTES (NGUI_ICON_PX * NGUI_ICON_PX)

static unsigned char icon_data[sizeof(struct icon_file_hdr) +
			       NGUI_ICON_COUNT * NGUI_ICON_BYTES + 512];
static int icon_state;          /* 0 untried, 1 loaded, -1 unavailable */
static unsigned int icon_count;

#define NGUI_ICON_NAME_(e, name, file) name,
static const char *const icon_names[NGUI_ICON_COUNT] = {
	ICON_LIST(NGUI_ICON_NAME_)
};
#undef NGUI_ICON_NAME_

const char *ngui_icon_name(enum ngui_icon icon)
{
	if ((unsigned int)icon >= NGUI_ICON_COUNT)
		return "?";
	return icon_names[icon];
}

static void icon_load(void)
{
	const struct icon_file_hdr *h = (const struct icon_file_hdr *)icon_data;
	unsigned int max = sizeof(icon_data) - 512, have;
	int n, i;

	icon_state = -1;
	/* The FAT path may write a final partial sector past `max`; the
	 * buffer keeps 512 bytes of slack for it. */
	n = u_syscall3(SYS_READ_FILE, (int)NGUI_ICON_PATH, (int)icon_data,
		       (int)max);
	if (n < (int)sizeof(*h))
		return;
	for (i = 0; i < 8; i++)
		if (h->magic[i] != ICON_FILE_MAGIC[i])
			return;
	if (h->size != NGUI_ICON_PX)
		return;
	have = ((unsigned int)n - sizeof(*h)) / NGUI_ICON_BYTES;
	if (have > h->count)
		have = h->count;
	if (have > NGUI_ICON_COUNT)
		have = NGUI_ICON_COUNT;
	icon_count = have;
	icon_state = 1;
}

static const unsigned char *icon_mask(enum ngui_icon icon)
{
	if (icon_state == 0)
		icon_load();
	if (icon_state != 1 || (unsigned int)icon >= icon_count)
		return 0;
	return icon_data + sizeof(struct icon_file_hdr) +
		(unsigned int)icon * NGUI_ICON_BYTES;
}

/* Tint a coverage mask with `color` and blend it over the canvas. */
static void icon_blit(struct ngui *ui, int x, int y,
		      const unsigned char *m, unsigned short color)
{
	int cx, cy, cw, ch, x0, y0, x1, y1, j;
	int sr = color >> 11, sg = (color >> 5) & 63, sb = color & 31;

	ngui_clip_bounds(ui, &cx, &cy, &cw, &ch);
	x0 = x;
	y0 = y;
	x1 = x + NGUI_ICON_PX;
	y1 = y + NGUI_ICON_PX;
	if (x0 < cx)
		x0 = cx;
	if (y0 < cy)
		y0 = cy;
	if (x1 > cx + cw)
		x1 = cx + cw;
	if (y1 > cy + ch)
		y1 = cy + ch;
	if (x1 <= x0 || y1 <= y0)
		return;
	for (j = y0; j < y1; j++) {
		const unsigned char *mrow = m +
			(j - y) * NGUI_ICON_PX + (x0 - x);
		unsigned short *row = ui->px + j * ui->w + x0;
		int i, n = x1 - x0;

		for (i = 0; i < n; i++) {
			int a = mrow[i];
			unsigned short d;
			int dr, dg, db;

			if (!a)
				continue;
			if (a == 255) {
				row[i] = color;
				continue;
			}
			d = row[i];
			dr = d >> 11;
			dg = (d >> 5) & 63;
			db = d & 31;
			dr += div255((sr - dr) * a + 127);
			dg += div255((sg - dg) * a + 127);
			db += div255((sb - db) * a + 127);
			row[i] = (unsigned short)((dr << 11) | (dg << 5) | db);
		}
	}
}

void ngui_icon(struct ngui *ui, struct ngui_rect r, enum ngui_icon icon,
	       unsigned short color)
{
	int x = r.x + r.w / 2 - 8;
	int y = r.y + r.h / 2 - 8;
	const unsigned char *m;

	if (!ui || !ui->px)
		return;
	/* Without the bundle (a stale /ramfs or a host run without
	 * icons/) the icon is simply left out. */
	m = icon_mask(icon);
	if (m)
		icon_blit(ui, x, y, m, color);
}

/* ---- full-colour app icons (the files icon view) --------------------
 * /ramfs/icons/apps96.icn (NBAPP1, include/app_icon_abi.h): premultiplied
 * RGB565 + alpha, 96x96.  Loaded once per process into BSS like the
 * symbolic masks, so a page heap reset or a pack swap cannot dangle. */
#define NGUI_APP_BYTES (APP_ICON_PX * APP_ICON_PX * 3)

static unsigned char app_icon_data[sizeof(struct app_icon_file_hdr) +
				  APP_ICON_COUNT * NGUI_APP_BYTES + 512];
static int app_icon_state;
static unsigned int app_icon_count;

static void app_icon_load(void)
{
	const struct app_icon_file_hdr *h =
		(const struct app_icon_file_hdr *)app_icon_data;
	unsigned int max = sizeof(app_icon_data) - 512, have;
	int n, i;

	app_icon_state = -1;
	n = u_syscall3(SYS_READ_FILE, (int)APP_ICON_BUNDLE_PATH,
		       (int)app_icon_data, (int)max);
	if (n < (int)sizeof(*h))
		return;
	for (i = 0; i < 8; i++)
		if (h->magic[i] != APP_ICON_FILE_MAGIC[i])
			return;
	if (h->size != APP_ICON_PX)
		return;
	have = ((unsigned int)n - sizeof(*h)) / NGUI_APP_BYTES;
	if (have > h->count)
		have = h->count;
	if (have > APP_ICON_COUNT)
		have = APP_ICON_COUNT;
	app_icon_count = have;
	app_icon_state = 1;
}

static const unsigned char *app_icon_src(enum app_icon icon)
{
	if (app_icon_state == 0)
		app_icon_load();
	if (app_icon_state != 1 || (unsigned int)icon >= app_icon_count)
		return 0;
	return app_icon_data + sizeof(struct app_icon_file_hdr) +
		(unsigned int)icon * NGUI_APP_BYTES;
}

static void app_px(const unsigned char *src, int idx, int *r, int *g, int *b,
		   int *a)
{
	const unsigned char *p = src + (unsigned long)idx * 3;
	unsigned int v = (unsigned int)p[0] | ((unsigned int)p[1] << 8);
	unsigned int r5 = (v >> 11) & 0x1F;
	unsigned int g6 = (v >> 5) & 0x3F;
	unsigned int b5 = v & 0x1F;

	*r = (int)((r5 << 3) | (r5 >> 2));
	*g = (int)((g6 << 2) | (g6 >> 4));
	*b = (int)((b5 << 3) | (b5 >> 2));
	*a = p[2];
}

void ngui_app_icon(struct ngui *ui, struct ngui_rect r, enum app_icon icon)
{
	const unsigned char *src;
	int size, ox, oy, dx, dy;
	int cx, cy, cw, ch;

	if (!ui || !ui->px || r.w <= 0 || r.h <= 0 || icon < 0 ||
	    (unsigned int)icon >= APP_ICON_COUNT)
		return;
	src = app_icon_src(icon);
	if (!src)
		return;
	size = r.w < r.h ? r.w : r.h;
	ox = r.x + (r.w - size) / 2;
	oy = r.y + (r.h - size) / 2;
	ngui_clip_bounds(ui, &cx, &cy, &cw, &ch);

	/* The repeated grid/placeholder draws come from the cached sprite;
	 * the direct resampler below is the low-memory fallback (and handles
	 * a request larger than the 96 px source). */
	if (size > 0 && size <= APP_ICON_PX) {
		const unsigned char *sp = ngui_sprite_get(icon, size, src);

		if (sp) {
			ngui_blit_sprite(ui->px, ui->w, ui->h, ox, oy, sp,
					 size, cx, cy, cw, ch);
			return;
		}
	}

	for (dy = 0; dy < size; dy++) {
		int py = oy + dy;
		unsigned short *row;

		if (py < cy || py >= cy + ch)
			continue;
		row = ui->px + py * ui->w;
		for (dx = 0; dx < size; dx++) {
			int px = ox + dx;
			int sr, sg, sb, sa;
			unsigned short d;
			int dr, dg, db;

			if (px < cx || px >= cx + cw)
				continue;
			if (size == APP_ICON_PX) {
				app_px(src, dy * APP_ICON_PX + dx,
				       &sr, &sg, &sb, &sa);
			} else if (size * 2 <= APP_ICON_PX) {
				/* Downscale with 4 taps: icons draw at 18-48
				 * px, so a destination pixel still covers a
				 * small source box. */
				int sx0 = dx * APP_ICON_PX / size;
				int sy0 = dy * APP_ICON_PX / size;
				int sx1 = ((dx + 1) * APP_ICON_PX + size - 1) /
					  size;
				int sy1 = ((dy + 1) * APP_ICON_PX + size - 1) /
					  size;
				int tx, ty, n = 0;
				int ar = 0, ag = 0, ab = 0, aa = 0;

				for (ty = 0; ty < 2; ty++) {
					int sy = (sy0 + sy1 - 1) / 2 +
						 (ty ? (sy1 - sy0) / 2 : 0);

					if (sy >= APP_ICON_PX)
						sy = APP_ICON_PX - 1;
					for (tx = 0; tx < 2; tx++) {
						int sx = (sx0 + sx1 - 1) / 2 +
							 (tx ? (sx1 - sx0) / 2 : 0);
						int rr, gg, bb, a;

						if (sx >= APP_ICON_PX)
							sx = APP_ICON_PX - 1;
						app_px(src, sy * APP_ICON_PX + sx,
						       &rr, &gg, &bb, &a);
						ar += rr; ag += gg;
						ab += bb; aa += a;
						n++;
					}
				}
				sr = (ar + n / 2) / n;
				sg = (ag + n / 2) / n;
				sb = (ab + n / 2) / n;
				sa = (aa + n / 2) / n;
			} else {
				/* Upscale: bilinear around the dest centre. */
				int sx25 = ((2 * dx + 1) * APP_ICON_PX * 256) /
					   (2 * size) - 128;
				int sy25 = ((2 * dy + 1) * APP_ICON_PX * 256) /
					   (2 * size) - 128;
				int x0, y0, fx, fy;
				int r00, g00, b00, a00, r10, g10, b10, a10;
				int r01, g01, b01, a01, r11, g11, b11, a11;

				if (sx25 < 0)
					sx25 = 0;
				if (sy25 < 0)
					sy25 = 0;
				x0 = sx25 >> 8;
				y0 = sy25 >> 8;
				fx = sx25 & 255;
				fy = sy25 & 255;
				if (x0 >= APP_ICON_PX - 1) {
					x0 = APP_ICON_PX - 2;
					fx = 255;
				}
				if (y0 >= APP_ICON_PX - 1) {
					y0 = APP_ICON_PX - 2;
					fy = 255;
				}
				app_px(src, y0 * APP_ICON_PX + x0,
				       &r00, &g00, &b00, &a00);
				app_px(src, y0 * APP_ICON_PX + x0 + 1,
				       &r10, &g10, &b10, &a10);
				app_px(src, (y0 + 1) * APP_ICON_PX + x0,
				       &r01, &g01, &b01, &a01);
				app_px(src, (y0 + 1) * APP_ICON_PX + x0 + 1,
				       &r11, &g11, &b11, &a11);
				sr = (r00 * (256 - fx) + r10 * fx) / 256;
				sr = (sr * (256 - fy) +
				      (r01 * (256 - fx) + r11 * fx) / 256 * fy) /
				     256;
				sg = (g00 * (256 - fx) + g10 * fx) / 256;
				sg = (sg * (256 - fy) +
				      (g01 * (256 - fx) + g11 * fx) / 256 * fy) /
				     256;
				sb = (b00 * (256 - fx) + b10 * fx) / 256;
				sb = (sb * (256 - fy) +
				      (b01 * (256 - fx) + b11 * fx) / 256 * fy) /
				     256;
				sa = (a00 * (256 - fx) + a10 * fx) / 256;
				sa = (sa * (256 - fy) +
				      (a01 * (256 - fx) + a11 * fx) / 256 * fy) /
				     256;
			}
			if (!sa)
				continue;
			d = row[px];
			dr = (d >> 11) & 0x1F;
			dg = (d >> 5) & 0x3F;
			db = d & 0x1F;
			dr = (dr << 3) | (dr >> 2);
			dg = (dg << 2) | (dg >> 4);
			db = (db << 3) | (db >> 2);
			dr = sr + div255(dr * (255 - sa) + 127);
			dg = sg + div255(dg * (255 - sa) + 127);
			db = sb + div255(db * (255 - sa) + 127);
			if (dr > 255)
				dr = 255;
			if (dg > 255)
				dg = 255;
			if (db > 255)
				db = 255;
			row[px] = (unsigned short)(((dr >> 3) << 11) |
					((dg >> 2) << 5) | (db >> 3));
		}
	}
}


int ngui_button(struct ngui *ui, unsigned int id, struct ngui_rect r,
		const char *label)
{
	int hot = ui->inside && ngui_rect_contains(&r, ui->mouse_x, ui->mouse_y);
	int press_hot = ui->pressed &&
		ngui_rect_contains(&r, ui->press_x, ui->press_y);
	int release_hot = ngui_rect_contains(&r, ui->release_x, ui->release_y);
	int fired = 0;
	unsigned short bg;
	int tw, tx, ty;

	if (press_hot)
		ui->active = id;
	if (ui->pressed && ui->released && press_hot && release_hot)
		fired = 1;
	if (ui->released && ui->active == id) {
		if (release_hot)
			fired = 1;
		ui->active = 0;
	}

	if (ui->active == id)
		bg = ui->theme.button_down;
	else if (hot)
		bg = ui->theme.button_hot;
	else
		bg = ui->theme.button;
	ngui_fill_rect(ui, r, bg);
	button_bevel(ui, r, bg, hot, ui->active == id);

	if (label && label[0]) {
		tw = (int)ngui_text_width_ui(ui, label);
		tx = r.x + (r.w - tw) / 2;
		ty = r.y + (r.h - ngui_text_line_height(ui, ui->font_px, 0)) / 2;
		if (ty < r.y)
			ty = r.y;
		ngui_push_clip(ui, r);
		ngui_text(ui, tx, ty, label, ui->theme.text);
		ngui_pop_clip(ui);
	}
	if (hot) {
		ui->hot = id;
		ngui_hot_rect(ui, r);
	}
	return fired;
}

/* One row of a drop-down menu: left-aligned label, optional check mark and
 * right-aligned shortcut.  Uses the same press/release/active semantics as
 * ngui_button so a menu and its caller never disagree about a click. */
static int ngui_menu_item_common(struct ngui *ui, unsigned int id,
				 struct ngui_rect r, const char *label,
				 const char *shortcut, int checked, int utf8)
{
	int hot = ui->inside && ngui_rect_contains(&r, ui->mouse_x, ui->mouse_y);
	int press_hot = ui->pressed &&
		ngui_rect_contains(&r, ui->press_x, ui->press_y);
	int release_hot = ngui_rect_contains(&r, ui->release_x, ui->release_y);
	int fired = 0;
	int selected;
	unsigned short bg, fg;
	int ty;

	if (press_hot)
		ui->active = id;
	if (ui->pressed && ui->released && press_hot && release_hot)
		fired = 1;
	if (ui->released && ui->active == id) {
		if (release_hot)
			fired = 1;
		ui->active = 0;
	}

	selected = (ui->active == id) || hot;
	bg = selected ? ui->theme.selection : ui->theme.panel;
	fg = selected ? NGUI_RGB(255, 255, 255) : ui->theme.text;
	ngui_fill_rect(ui, r, bg);

	ty = r.y + (r.h - ngui_text_line_height(ui, ui->font_px, 0)) / 2;
	if (ty < r.y)
		ty = r.y;
	ngui_push_clip(ui, r);
	if (checked) {
		ngui_line(ui, r.x + 8, ty + 10, r.x + 10, ty + 13, fg);
		ngui_line(ui, r.x + 10, ty + 13, r.x + 15, ty + 5, fg);
	}
	if (label) {
		if (utf8)
			ngui_text_utf8(ui, r.x + 22, ty, label, fg);
		else
			ngui_text(ui, r.x + 22, ty, label, fg);
	}
	if (shortcut) {
		int sw = (int)(utf8 ? ngui_text_width_utf8(ui, shortcut) :
			       ngui_text_width_ui(ui, shortcut));

		if (utf8)
			ngui_text_utf8(ui, r.x + r.w - 8 - sw, ty, shortcut,
				       fg);
		else
			ngui_text(ui, r.x + r.w - 8 - sw, ty, shortcut, fg);
	}
	ngui_pop_clip(ui);
	if (hot) {
		ui->hot = id;
		ngui_hot_rect(ui, r);
	}
	return fired;
}

int ngui_menu_item(struct ngui *ui, unsigned int id, struct ngui_rect r,
		   const char *label, const char *shortcut, int checked)
{
	return ngui_menu_item_common(ui, id, r, label, shortcut, checked, 0);
}

int ngui_menu_item_utf8(struct ngui *ui, unsigned int id, struct ngui_rect r,
			const char *label, const char *shortcut, int checked)
{
	return ngui_menu_item_common(ui, id, r, label, shortcut, checked, 1);
}

void ngui_popover_begin(struct ngui *ui, struct ngui_popover *p)
{
	struct ngui_rect all = { 0, 0, ui->w, ui->h };

	ngui_fill_rect(ui, all, ui->theme.bg);
	p->body = rect_make(12, 12, ui->w - 24, ui->h - 12 - 34);
	p->footer = rect_make(12, ui->h - 30, ui->w - 24, 18);
}

void ngui_popover_footer(struct ngui *ui, const struct ngui_popover *p,
			 const char *text, unsigned short color)
{
	if (!p || !text || !text[0])
		return;
	ngui_push_clip(ui, p->footer);
	ngui_text_utf8(ui, p->footer.x, p->footer.y, text, color);
	ngui_pop_clip(ui);
}

int ngui_section(struct ngui *ui, struct ngui_rect r, const char *caption,
		 unsigned int action_id, const char *action)
{
	struct ngui_rect br;
	int fired = 0;
	int y = r.y + (r.h - 17) / 2;

	if (y < r.y)
		y = r.y;
	ngui_text_px(ui, r.x, y, caption, slen(caption), ui->theme.text_dim,
		     14, 1, 0, 0);
	if (action_id && action && action[0]) {
		int tw = (int)ngui_text_width_ui(ui, action);
		int bw = tw + 24;

		if (bw < 58)
			bw = 58;
		br = rect_make(r.x + r.w - bw, r.y + (r.h - 24) / 2, bw, 24);
		if (ngui_button(ui, action_id, br, action))
			fired = 1;
	}
	return fired;
}

/* Width of one tab: the label plus 10 px on each side and room for the
 * fresh-output dot.  Reserved even without a dot, so the row does not move
 * when a tab becomes fresh. */
static int ngui_tab_width(struct ngui *ui, const struct ngui_tab *tab)
{
	return (int)ngui_text_width_ui(ui, tab->label ? tab->label : "") + 30;
}

static int ngui_tab_at(struct ngui *ui, struct ngui_rect r,
		       const struct ngui_tab *tabs, int count, int x, int y)
{
	int i, tx = r.x;

	if (!ngui_rect_contains(&r, x, y))
		return -1;
	for (i = 0; i < count && tx < r.x + r.w; i++) {
		int w = ngui_tab_width(ui, &tabs[i]);

		if (x >= tx && x < tx + w)
			return i;
		tx += w + 2;
	}
	return -1;
}

int ngui_tabs(struct ngui *ui, struct ngui_tabs *t, struct ngui_rect r,
	      const struct ngui_tab *tabs, int count)
{
	int i, x, changed = 0;
	int lh, ty;

	if (!ui || !t || !tabs || count <= 0)
		return 0;
	if (t->active < 0 || t->active >= count)
		t->active = 0;
	if (!ui->pressed && !ui->released && !ui->buttons)
		t->press = 0;

	if (ui->pressed)
		t->press = ngui_tab_at(ui, r, tabs, count,
				       ui->press_x, ui->press_y) + 1;
	if (ui->released) {
		int hit = ngui_tab_at(ui, r, tabs, count,
				      ui->release_x, ui->release_y);

		if (hit >= 0 && hit + 1 == t->press && hit != t->active) {
			t->active = hit;
			changed = 1;
		}
		t->press = 0;
	}

	lh = ngui_text_line_height(ui, ui->font_px, 0);
	ty = r.y + (r.h - lh) / 2;
	if (ty < r.y)
		ty = r.y;

	ngui_push_clip(ui, r);
	x = r.x;
	for (i = 0; i < count && x < r.x + r.w; i++) {
		const char *label = tabs[i].label ? tabs[i].label : "";
		int w = ngui_tab_width(ui, &tabs[i]);
		struct ngui_rect tr = rect_make(x, r.y, w, r.h);
		int hot = ui->inside &&
			ngui_rect_contains(&tr, ui->mouse_x, ui->mouse_y);
		unsigned short color;

		if (i == t->active)
			ngui_fill_rect(ui, tr, ui->theme.panel_alt);
		else if (hot || t->press == i + 1)
			ngui_fill_rect(ui, tr, ui->theme.button);
		if (hot)
			ngui_hot_rect(ui, tr);
		color = (i == t->active || hot) ? ui->theme.text :
			ui->theme.text_dim;
		ngui_text(ui, x + 10, ty, label, color);
		if (i == t->active)
			ngui_fill_rect(ui, rect_make(x, r.y + r.h - 2, w, 2),
				       ui->theme.accent);
		if (tabs[i].fresh && i != t->active)
			ngui_fill_round_rect(ui,
					     rect_make(x + w - 12,
						       r.y + r.h / 2 - 2, 4, 4),
					     2, 2, 2, 2, ui->theme.accent);
		x += w + 2;
	}
	ngui_pop_clip(ui);
	return changed;
}

/* ---- dropdown ---------------------------------------------------------- */

#define DROPDOWN_ROW_H 26
#define DROPDOWN_PAD   3

static int dropdown_row_at(const struct ngui_rect *list, int count,
			   int x, int y)
{
	int row;

	if (!ngui_rect_contains(list, x, y))
		return -1;
	row = (y - list->y - DROPDOWN_PAD) / DROPDOWN_ROW_H;
	return row >= 0 && row < count ? row : -1;
}

static void dropdown_arrow(struct ngui *ui, struct ngui_rect r,
			   unsigned short color, int up)
{
	int cx = r.x + r.w - 14;
	int cy = r.y + r.h / 2;
	int i;

	/* A small filled triangle; pointing up while the list is open. */
	for (i = 0; i < 5; i++) {
		int y = up ? cy + 2 - i : cy - 2 + i;
		int half = 4 - i;

		ngui_line(ui, cx - half, y, cx + half, y, color);
	}
}

int ngui_dropdown(struct ngui *ui, unsigned int id, struct ngui_dropdown *d,
		  struct ngui_rect r, const char *const *items, int count,
		  int *selected)
{
	int i, tw, changed = 0, hot;
	int lh, ty;
	unsigned short bg;
	struct ngui_rect list;

	if (!ui || !d || !items || !selected || count <= 0 || r.w < 20 ||
	    r.h < 12)
		return 0;
	if (*selected < 0 || *selected >= count)
		*selected = 0;
	d->items = items;
	d->count = count;

	/* The popup is at least as wide as the closed box and wide enough for
	 * its longest item; it opens below the box, or above it when the
	 * bottom of the window would clip it. */
	list.w = r.w;
	for (i = 0; i < count; i++) {
		tw = (int)ngui_text_width_ui(ui,
					     items[i] ? items[i] : "") + 26;
		if (tw > list.w)
			list.w = tw;
	}
	if (list.w > ui->w - 8)
		list.w = ui->w - 8;
	if (list.w < 40)
		list.w = 40;
	list.x = r.x;
	if (list.x + list.w > ui->w - 4)
		list.x = ui->w - 4 - list.w;
	if (list.x < 4)
		list.x = 4;
	list.h = count * DROPDOWN_ROW_H + 2 * DROPDOWN_PAD;
	list.y = r.y + r.h + 3;
	if (list.y + list.h > ui->h - 4)
		list.y = r.y - 3 - list.h;
	if (list.y < 4)
		list.y = 4;
	d->list = list;

	hot = ui->inside && ngui_rect_contains(&r, ui->mouse_x, ui->mouse_y);

	/* A press on the open list is consumed here, before the widgets drawn
	 * after this control see it; the popup itself is painted at end. */
	if (ui->pressed) {
		int in_box = ngui_rect_contains(&r, ui->press_x, ui->press_y);
		int row = d->open ? dropdown_row_at(&list, count, ui->press_x,
						    ui->press_y) : -1;

		if (row >= 0) {
			d->press = row + 1;
			ui->pressed = 0;
			ui->active = 0;
		} else if (in_box) {
			d->open = !d->open;
			d->press = 0;
			ui->pressed = 0;
			ui->active = 0;
		} else if (d->open) {
			/* The first press outside only dismisses the list, so
			 * a menu cannot activate the button beneath it. */
			d->open = 0;
			d->press = 0;
			ui->pressed = 0;
			ui->active = 0;
		}
	}
	if (ui->released && d->press) {
		int row = dropdown_row_at(&list, count, ui->release_x,
					  ui->release_y);

		if (row >= 0 && row + 1 == d->press) {
			if (*selected != row) {
				*selected = row;
				changed = 1;
			}
		}
		/* A press that started on the list always ends the popup, even
		 * when the release landed outside (a cancelled pick). */
		d->open = 0;
		d->press = 0;
		ui->released = 0;
		ui->active = 0;
	}

	d->sel = *selected;
	if (d->open)
		ui->dropdown = d;
	if (hot) {
		ui->hot = id;
		ngui_hot_rect(ui, r);
	}

	bg = d->open ? ui->theme.button_down :
	     (hot ? ui->theme.button_hot : ui->theme.button);
	ngui_fill_rect(ui, r, bg);
	button_bevel(ui, r, bg, hot, d->open);
	lh = ngui_text_line_height(ui, ui->font_px, 0);
	ty = r.y + (r.h - lh) / 2;
	if (ty < r.y)
		ty = r.y;
	ngui_push_clip(ui, rect_make(r.x + 1, r.y + 1, r.w - 2, r.h - 2));
	ngui_text_ellipsis(ui, rect_make(r.x + 10, r.y, r.w - 34, r.h),
			   r.x + 10, ty,
			   items[*selected] ? items[*selected] : "",
			   ui->theme.text);
	ngui_pop_clip(ui);
	dropdown_arrow(ui, r,
		       d->open || hot ? ui->theme.text :
					ui->theme.text_dim,
		       d->open);
	return changed;
}

static void dropdown_paint(struct ngui *ui, struct ngui_dropdown *d)
{
	struct ngui_rect list, row;
	int i, lh, ty, hot_row = -1;
	int saved_nclip;
	unsigned short bg, fg;

	if (!ui || !d || !d->items || d->count <= 0)
		return;
	list = d->list;
	if (list.w <= 0 || list.h <= 0)
		return;
	/* The popup belongs over every widget of the frame, whatever clip the
	 * app left open while drawing them. */
	saved_nclip = ui->nclip;
	ui->nclip = 0;

	if (ui->inside && ngui_rect_contains(&list, ui->mouse_x, ui->mouse_y))
		hot_row = dropdown_row_at(&list, d->count, ui->mouse_x,
					  ui->mouse_y);

	ngui_fill_rect(ui, list, ui->theme.panel_alt);
	ngui_frame(ui, list, ui->theme.border);

	lh = ngui_text_line_height(ui, ui->font_px, 0);
	for (i = 0; i < d->count; i++) {
		row = rect_make(list.x + 1,
				list.y + DROPDOWN_PAD + i * DROPDOWN_ROW_H,
				list.w - 2, DROPDOWN_ROW_H);
		if (i == hot_row)
			ngui_hot_rect(ui, row);
		if (i == d->sel) {
			bg = ui->theme.selection;
			fg = NGUI_RGB(255, 255, 255);
		} else if (i == hot_row) {
			bg = ui->theme.button_hot;
			fg = ui->theme.text;
		} else {
			bg = 0;
			fg = ui->theme.text;
		}
		if (bg)
			ngui_fill_rect(ui, row, bg);
		ty = row.y + (row.h - lh) / 2;
		if (ty < row.y)
			ty = row.y;
		ngui_text_ellipsis(ui, rect_make(row.x + 8, row.y,
						 row.w - 16, row.h),
				   row.x + 8, ty,
				   d->items[i] ? d->items[i] : "", fg);
	}
	ui->nclip = saved_nclip;
}

/* Sidebar row geometry: a fixed row height keeps the hit test and the
 * scroll extent trivial, and the 6 px side inset leaves room for the
 * rounded selection.  Headers are shorter section captions between rows. */
#define SIDEBAR_ROW_H    40
#define SIDEBAR_HEADER_H 28
#define SIDEBAR_PAD_X    6
#define SIDEBAR_PAD_Y    8

static int sidebar_item_h(const struct ngui_side_item *item)
{
	return item->header ? SIDEBAR_HEADER_H : SIDEBAR_ROW_H;
}

static int sidebar_item_top(const struct ngui_side_item *items, int count,
			    int index)
{
	int i, y = SIDEBAR_PAD_Y;

	for (i = 0; i < count && i < index; i++)
		y += sidebar_item_h(&items[i]);
	return y;
}

static int sidebar_first_item(const struct ngui_side_item *items, int count)
{
	int i;

	for (i = 0; i < count; i++)
		if (!items[i].header)
			return i;
	return 0;
}

static int ngui_sidebar_at(struct ngui_rect r,
			   const struct ngui_side_item *items, int count,
			   const struct ngui_sidebar *s, int x, int y)
{
	int i, rel;

	if (!ngui_rect_contains(&r, x, y))
		return -1;
	rel = y - r.y - SIDEBAR_PAD_Y + s->scroll.offset;
	for (i = 0; i < count; i++) {
		if (rel < sidebar_item_h(&items[i]))
			return i;
		rel -= sidebar_item_h(&items[i]);
	}
	return -1;
}

int ngui_sidebar(struct ngui *ui, struct ngui_sidebar *s, struct ngui_rect r,
		 const struct ngui_side_item *items, int count)
{
	int i, changed = 0;
	int title_lh, content_h = SIDEBAR_PAD_Y * 2;
	int y;

	if (!ui || !s || !items || count <= 0 || r.w < 40 || r.h < 20)
		return 0;
	if (s->active < 0 || s->active >= count || items[s->active].header)
		s->active = sidebar_first_item(items, count);
	if (!ui->pressed && !ui->released && !ui->buttons)
		s->press = 0;
	for (i = 0; i < count; i++)
		content_h += sidebar_item_h(&items[i]);

	ngui_fill_rect(ui, r, ui->theme.panel);
	ngui_fill_rect(ui, rect_make(r.x + r.w - 1, r.y, 1, r.h),
		       ui->theme.border);

	s->scroll.content_h = content_h;
	ngui_scroll_begin(ui, r, &s->scroll);
	ngui_scroll_wheel(ui, r, &s->scroll);

	if (ui->pressed) {
		int hit = ngui_sidebar_at(r, items, count, s, ui->press_x,
					  ui->press_y);

		s->press = hit >= 0 && !items[hit].header ? hit + 1 : 0;
	}
	if (ui->released) {
		int hit = ngui_sidebar_at(r, items, count, s, ui->release_x,
					  ui->release_y);

		if (hit >= 0 && !items[hit].header && hit + 1 == s->press) {
			s->active = hit;
			changed = 1;
		}
		s->press = 0;
	}
	if (s->shown_active != s->active) {
		int top = sidebar_item_top(items, count, s->active);

		ngui_scroll_ensure_visible(&s->scroll, top,
					   sidebar_item_h(&items[s->active]));
		s->shown_active = s->active;
	}

	title_lh = ngui_text_line_height(ui, ui->font_px, 0);
	y = r.y + SIDEBAR_PAD_Y - s->scroll.offset;
	for (i = 0; i < count; i++) {
		int h = sidebar_item_h(&items[i]);

		if (y + h >= r.y && y <= r.y + r.h) {
			if (items[i].header) {
				struct ngui_rect hr = rect_make(r.x + 10, y,
								r.w - 20, h);

				ngui_section(ui, hr,
					     items[i].label ? items[i].label : "",
					     0, 0);
			} else {
				struct ngui_rect row =
					rect_make(r.x + SIDEBAR_PAD_X, y + 1,
						  r.w - 2 * SIDEBAR_PAD_X,
						  h - 2);
				int active = i == s->active;
				int hot = ui->inside &&
					ngui_rect_contains(&row, ui->mouse_x,
							   ui->mouse_y);
				int has_sub = items[i].subtitle &&
					      items[i].subtitle[0];
				int block_h = has_sub ? title_lh * 2 - 2 :
							title_lh;
				int ty = row.y + (row.h - block_h) / 2;
				int tx = row.x + 10;
				unsigned short bg = 0, fg, sub_fg;

				if (active)
					bg = ui->theme.selection;
				else if (hot || s->press == i + 1)
					bg = ui->theme.panel_alt;
				if (bg)
					ngui_fill_round_rect(ui, row, NGUI_RADIUS,
							     NGUI_RADIUS,
							     NGUI_RADIUS,
							     NGUI_RADIUS, bg);

				fg = ui->theme.text;
				sub_fg = active ? ui->theme.text :
						 ui->theme.text_dim;
				if (items[i].icon >= 0) {
					ngui_icon(ui,
						  rect_make(row.x + 8,
							    row.y +
							    (row.h - 16) / 2,
							    16, 16),
						  (enum ngui_icon)items[i].icon,
						  fg);
					tx = row.x + 32;
				}
				ngui_push_clip(ui, row);
				ngui_text(ui, tx, ty,
					  items[i].label ? items[i].label : "",
					  fg);
				if (has_sub)
					ngui_text_ellipsis(ui,
						rect_make(tx, ty + title_lh - 2,
							  row.x + row.w - 10 -
							  tx, 16),
						tx, ty + title_lh - 2,
						items[i].subtitle, sub_fg);
				ngui_pop_clip(ui);
				if (items[i].fresh && !active)
					ngui_fill_round_rect(ui,
						rect_make(row.x + row.w - 14,
							  row.y + row.h / 2 - 2,
							  4, 4),
						2, 2, 2, 2, ui->theme.accent);
				if (hot) {
					ngui_set_cursor(ui, CURSOR_POINTER);
					ngui_hot_rect(ui, row);
				}
			}
		}
		y += h;
	}
	ngui_scroll_end(ui, r, &s->scroll);
	return changed;
}

/* Shared by the byte and UTF-8 variants: one hover/selection row with an
 * optional leading status dot, an optional signal icon and right-aligned
 * text. */
static int ngui_list_row_common(struct ngui *ui, unsigned int id,
				struct ngui_rect r,
				const struct ngui_row *row, int utf8,
				unsigned short dot)
{
	int hot = ui->inside && ngui_rect_contains(&r, ui->mouse_x, ui->mouse_y);
	int press_hot = ui->pressed &&
		ngui_rect_contains(&r, ui->press_x, ui->press_y);
	int release_hot = ui->released &&
		ngui_rect_contains(&r, ui->release_x, ui->release_y);
	int fired = 0;
	int left = r.x + 10, right = r.x + r.w - 10;
	int title_h, block_h, ty;
	unsigned short bg = 0, fg, sub_fg, trail_fg;

	if (press_hot)
		ui->active = id;
	if (ui->pressed && ui->released && press_hot && release_hot)
		fired = 1;
	if (ui->released && ui->active == id) {
		if (release_hot)
			fired = 1;
		ui->active = 0;
	}

	if (row->selected)
		bg = ui->theme.selection;
	else if (hot || ui->active == id)
		bg = ui->theme.panel_alt;
	if (bg)
		ngui_fill_round_rect(ui, r, NGUI_RADIUS, NGUI_RADIUS,
				     NGUI_RADIUS, NGUI_RADIUS, bg);
	title_h = ngui_text_line_height(ui, ui->font_px, 0);
	fg = ui->theme.text;
	sub_fg = row->selected ? ui->theme.text : ui->theme.text_dim;
	trail_fg = row->selected ? ui->theme.text : ui->theme.text_dim;

	if (row->trailing && row->trailing[0]) {
		int tw = (int)ngui_text_width_ui(ui, row->trailing);

		right -= tw + 8;
		if (utf8)
			ngui_text_utf8(ui, right + 8,
				       r.y + (r.h - title_h) / 2,
				       row->trailing, trail_fg);
		else
			ngui_text(ui, right + 8,
				  r.y + (r.h - title_h) / 2,
				  row->trailing, trail_fg);
	}
	if (row->bars >= 0) {
		struct ngui_rect br;

		right -= 26;
		br.x = right + 6;
		br.y = r.y + (r.h - 14) / 2;
		br.w = 18;
		br.h = 14;
		ngui_signal_bars(ui, br, row->bars,
				 row->selected ? ui->theme.text :
						 ui->theme.accent);
	}
	if (right <= left)
		return fired;

	block_h = row->subtitle && row->subtitle[0] ? title_h * 2 - 2 :
						      title_h;
	ty = r.y + (r.h - block_h) / 2;
	if (ty < r.y)
		ty = r.y;

	if (dot) {
		struct ngui_rect dr;

		/* Centred on the two-line text block, so a row with and a row
		 * without a subtitle still line their dots up. */
		dr.x = r.x + 12;
		dr.y = ty + (block_h - 8) / 2;
		dr.w = 8;
		dr.h = 8;
		ngui_fill_round_rect(ui, dr, 4, 4, 4, 4, dot);
		left += 18;
	}

	ngui_push_clip(ui, rect_make(left, r.y, right - left, r.h));
	if (utf8)
		ngui_text_utf8(ui, left, ty, row->title, fg);
	else
		ngui_text(ui, left, ty, row->title, fg);
	if (row->subtitle && row->subtitle[0]) {
		if (utf8)
			ngui_text_utf8(ui, left, ty + title_h - 2,
				       row->subtitle, sub_fg);
		else
			ngui_text(ui, left, ty + title_h - 2, row->subtitle,
				  sub_fg);
	}
	ngui_pop_clip(ui);

	if (hot) {
		ui->hot = id;
		ngui_hot_rect(ui, r);
	}
	return fired;
}

int ngui_list_row(struct ngui *ui, unsigned int id, struct ngui_rect r,
		  const struct ngui_row *row)
{
	return ngui_list_row_common(ui, id, r, row, 0, 0);
}

int ngui_list_row_utf8(struct ngui *ui, unsigned int id, struct ngui_rect r,
		       const struct ngui_row *row)
{
	return ngui_list_row_common(ui, id, r, row, 1, 0);
}

int ngui_list_row_dot(struct ngui *ui, unsigned int id, struct ngui_rect r,
		      const struct ngui_row *row, unsigned short dot)
{
	return ngui_list_row_common(ui, id, r, row, 0, dot);
}

void ngui_signal_bars(struct ngui *ui, struct ngui_rect r, int bars,
		      unsigned short color)
{
	int i;
	int base = r.y + r.h - 1;

	for (i = 0; i < 4; i++) {
		int h = 3 + i * 3;
		struct ngui_rect br;

		br.x = r.x + i * 5;
		br.y = base - h;
		br.w = 3;
		br.h = h;
		ngui_fill_rect(ui, br, i < bars ? color : ui->theme.button);
	}
}

int ngui_tile(struct ngui *ui, unsigned int id, struct ngui_rect r,
	      const char *title, const char *subtitle, int on)
{
	int hot = ui->inside && ngui_rect_contains(&r, ui->mouse_x, ui->mouse_y);
	int press_hot = ui->pressed &&
		ngui_rect_contains(&r, ui->press_x, ui->press_y);
	int release_hot = ui->released &&
		ngui_rect_contains(&r, ui->release_x, ui->release_y);
	int fired = 0;
	unsigned short bg, fg, sub_fg;

	if (press_hot)
		ui->active = id;
	if (ui->pressed && ui->released && press_hot && release_hot)
		fired = 1;
	if (ui->released && ui->active == id) {
		if (release_hot)
			fired = 1;
		ui->active = 0;
	}
	if (on)
		bg = ui->theme.selection;
	else if (hot || ui->active == id)
		bg = ui->theme.button_hot;
	else
		bg = ui->theme.panel_alt;
	ngui_fill_round_rect(ui, r, NGUI_RADIUS, NGUI_RADIUS,
			     NGUI_RADIUS, NGUI_RADIUS, bg);
	fg = ui->theme.text;
	sub_fg = on ? ui->theme.text : ui->theme.text_dim;

	ngui_push_clip(ui, r);
	ngui_text_px(ui, r.x + 14, r.y + 8, title, slen(title), fg,
		     14, 1, 0, 0);
	if (subtitle && subtitle[0])
		ngui_text_utf8(ui, r.x + 14, r.y + 27, subtitle, sub_fg);
	ngui_pop_clip(ui);
	if (hot) {
		ui->hot = id;
		ngui_hot_rect(ui, r);
	}
	return fired;
}

int ngui_slider(struct ngui *ui, unsigned int id, struct ngui_slider *s,
		struct ngui_rect r, int *value, int min, int max)
{
	int hot = ui->inside && ngui_rect_contains(&r, ui->mouse_x, ui->mouse_y);
	int press_hot = ui->pressed &&
		ngui_rect_contains(&r, ui->press_x, ui->press_y);
	int changed = 0;
	int track_y = r.y + r.h / 2 - 2;
	int knob_x, fill_w;

	if (!s || !value || max <= min)
		return 0;
	if (*value < min)
		*value = min;
	if (*value > max)
		*value = max;
	/* A release outside a frame (the caller stopped drawing the slider)
	 * must not leave a phantom drag armed for the next press. */
	if (!ui->pressed && !ui->released && !(ui->buttons & 1))
		s->dragging = 0;

	if (press_hot) {
		s->dragging = 1;
		ui->active = id;
	}
	if (s->dragging && (ui->buttons & 1)) {
		int rel = ui->mouse_x - r.x;
		int v;

		if (rel < 0)
			rel = 0;
		if (rel >= r.w)
			rel = r.w - 1;
		v = min + rel * (max - min) / (r.w > 1 ? r.w - 1 : 1);
		if (v != *value) {
			*value = v;
			changed = 1;
		}
	}
	if (ui->released) {
		s->dragging = 0;
		if (ui->active == id)
			ui->active = 0;
	}
	if (hot) {
		ui->hot = id;
		ngui_hot_rect(ui, r);
	}
	if (hot || s->dragging)
		ngui_set_cursor(ui, CURSOR_POINTER);

	ngui_fill_rect(ui, rect_make(r.x, track_y, r.w, 4),
		       ui->theme.button);
	fill_w = (*value - min) * r.w / (max - min);
	if (fill_w > 0)
		ngui_fill_rect(ui, rect_make(r.x, track_y, fill_w, 4),
			       ui->theme.accent);
	knob_x = r.x + (*value - min) * (r.w - 1) / (max - min);
	ngui_fill_round_rect(ui,
		rect_make(knob_x - 7, r.y + r.h / 2 - 7, 14, 14),
		7, 7, 7, 7, ui->theme.text);
	return changed;
}

/* The shimmer moves at a fixed speed, the one a full bar uses: a complete
 * sweep of the whole track takes ~1.3 s, so a short fill is crossed in less
 * time instead of slowing the band down.  Passes repeat every ~3.4 s and
 * repaint at up to 25 fps (stretched by the measured frame cost); the
 * deadline from ngui_anim_at() makes the idle window
 * wake up for the next sweep. */
#define PROGRESS_SWEEP_MS 1300u
#define PROGRESS_PAUSE_MS 2100u
#define PROGRESS_CYCLE_MS (PROGRESS_SWEEP_MS + PROGRESS_PAUSE_MS)
#define PROGRESS_FRAME_MS 40u
#define PROGRESS_PEAK     112

/* The band inside the rounded fill.  Only pixels fully inside the shape are
 * tinted; the antialiased cap pixels keep the accent blend the fill painted,
 * so the highlight never hardens an edge.  The old code walked the band one
 * column at a time and recomputed the corner geometry for every row and
 * sub-scanline; scanning the rows once shares that work. */
static void progress_shimmer(struct ngui *ui, struct ngui_rect fill, int rad,
			     int center, int half, unsigned short fill_color)
{
	int y, x, cx, cy, cw, ch, h8 = fill.h * 8;

	ngui_clip_bounds(ui, &cx, &cy, &cw, &ch);
	for (y = 0; y < fill.h; y++) {
		int py = fill.y + y;
		int s, lmin, lmax, rmin, rmax, a, b, x0, x1;
		int xl[AA_SUBS], xr[AA_SUBS];
		unsigned short *row;

		if (py < cy || py >= cy + ch)
			continue;
		for (s = 0; s < AA_SUBS; s++) {
			int d = round_dx8(rad, y * 8 + 2 * s + 1, h8);

			xl[s] = d < 0 ? 0 : rad * 8 - d;
			xr[s] = d < 0 ? fill.w * 8 :
					 (fill.w - rad) * 8 + d;
		}
		lmin = lmax = xl[0];
		rmin = rmax = xr[0];
		for (s = 1; s < AA_SUBS; s++) {
			if (xl[s] < lmin) lmin = xl[s];
			if (xl[s] > lmax) lmax = xl[s];
			if (xr[s] < rmin) rmin = xr[s];
			if (xr[s] > rmax) rmax = xr[s];
		}
		a = (lmax + 7) >> 3;
		b = rmin >> 3;
		if (b <= a)
			continue;
		x0 = center - fill.x - half;
		x1 = center - fill.x + half + 1;
		if (x0 < a)
			x0 = a;
		if (x1 > b)
			x1 = b;
		if (x0 < cx - fill.x)
			x0 = cx - fill.x;
		if (x1 > cx + cw - fill.x)
			x1 = cx + cw - fill.x;
		if (x1 <= x0)
			continue;
		row = ui->px + py * ui->w;
		for (x = x0; x < x1; x++) {
			int d = x - (center - fill.x);
			int t;

			if (d < 0)
				d = -d;
			t = (half - d) * PROGRESS_PEAK / half;
			if (t > 0)
				row[fill.x + x] = lighten565(fill_color, t);
		}
	}
}

void ngui_progress_bar(struct ngui *ui, struct ngui_rect r, int value, int max)
{
	int rad, frad, fill_w, band, half, center;
	unsigned int now, phase, sweep_ms;
	struct ngui_rect fr;
	unsigned short fill;

	if (!ui || r.w <= 0 || r.h <= 0)
		return;
	if (max <= 0)
		max = 1;
	if (value < 0)
		value = 0;
	if (value > max)
		value = max;

	rad = r.h / 2;
	if (rad > NGUI_RADIUS)
		rad = NGUI_RADIUS;
	ngui_fill_round_rect(ui, r, rad, rad, rad, rad, ui->theme.button);
	if (value <= 0)
		return;

	fill_w = value * r.w / max;
	if (fill_w < 1)
		fill_w = 1;
	if (fill_w > r.w)
		fill_w = r.w;
	fill = ui->theme.accent;
	fr = rect_make(r.x, r.y, fill_w, r.h);
	ngui_fill_round_rect(ui, fr, rad, rad, rad, rad, fill);

	/* A complete bar is static.  The band starts and ends fully outside
	 * the fill, so it enters and leaves instead of popping in. */
	if (value >= max || fill_w <= 2 * rad)
		return;
	now = u_ticks_ms();
	phase = now % PROGRESS_CYCLE_MS;

	/* The band size comes from the track, not the fill, so a given bar
	 * keeps one band width and one pixel speed at every progress value.
	 * A full-bar pass takes PROGRESS_SWEEP_MS; the travelled distance of
	 * this fill (fill_w + band against r.w + band) shortens the pass. */
	band = r.w / 3;
	if (band < 24)
		band = 24;
	if (band > 64)
		band = 64;
	half = band / 2;
	sweep_ms = (unsigned int)(fill_w + band) * PROGRESS_SWEEP_MS /
		   (unsigned int)(r.w + band);
	if (!sweep_ms)
		sweep_ms = 1;
	if (phase >= sweep_ms) {
		ngui_anim_at(ui, now + (PROGRESS_CYCLE_MS - phase));
		return;
	}

	center = r.x - half +
		 (int)(phase * (unsigned int)(r.w + band) / PROGRESS_SWEEP_MS);
	frad = rad;
	if (frad > fill_w / 2)
		frad = fill_w / 2;
	progress_shimmer(ui, fr, frad, center, half, fill);
	{
		unsigned int frame_ms = PROGRESS_FRAME_MS + ui->frame_ms;

		if (frame_ms > 200)
			frame_ms = 200;
		ngui_anim_at(ui, now + frame_ms);
	}
}

int ngui_icon_button(struct ngui *ui, unsigned int id, struct ngui_rect r,
		     enum ngui_icon icon){
	int hot = ui->inside && ngui_rect_contains(&r, ui->mouse_x, ui->mouse_y);
	int press_hot = ui->pressed &&
		ngui_rect_contains(&r, ui->press_x, ui->press_y);
	int release_hot = ngui_rect_contains(&r, ui->release_x, ui->release_y);
	int fired = 0;
	unsigned short bg;

	if (press_hot)
		ui->active = id;
	if (ui->pressed && ui->released && press_hot && release_hot)
		fired = 1;
	if (ui->released && ui->active == id) {
		if (release_hot)
			fired = 1;
		ui->active = 0;
	}

	if (ui->active == id)
		bg = ui->theme.button_down;
	else if (hot)
		bg = ui->theme.button_hot;
	else
		bg = ui->theme.button;
	ngui_fill_rect(ui, r, bg);
	button_bevel(ui, r, bg, hot, ui->active == id);
	ngui_icon(ui, r, icon, ui->theme.text);
	if (hot) {
		ui->hot = id;
		ngui_hot_rect(ui, r);
	}
	return fired;
}

void ngui_input_set(struct ngui_input *in, const char *s)
{
	scopy(in->text, s, NGUI_INPUT_MAX);
	in->len = slen(in->text);
	in->cursor = in->len;
	in->scroll = 0;
	in->anchor = in->cursor;
	in->dragging = 0;
	in->last_click_ms = 0;
}

void ngui_input_value(const struct ngui_input *in, char *out,
		      unsigned int max)
{
	unsigned int i;

	if (!in || !out || !max)
		return;
	/* ngui_text_input() unmasks a secret field again after drawing, so
	 * in->text is the real value between calls. */
	for (i = 0; in->text[i] && i + 1 < max; i++)
		out[i] = in->text[i];
	out[i] = '\0';
}

static int input_word_char(char c)
{
	return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
	       (c >= '0' && c <= '9') || c == '_';
}

/* Next word start after `pos` (Windows edit-control semantics). */
static unsigned int input_word_next(const struct ngui_input *in,
				    unsigned int pos)
{
	while (pos < in->len && input_word_char(in->text[pos]))
		pos++;
	while (pos < in->len && !input_word_char(in->text[pos]))
		pos++;
	return pos;
}

/* Start of the previous word before `pos`. */
static unsigned int input_word_prev(const struct ngui_input *in,
				    unsigned int pos)
{
	while (pos > 0 && !input_word_char(in->text[pos - 1]))
		pos--;
	while (pos > 0 && input_word_char(in->text[pos - 1]))
		pos--;
	return pos;
}

/* End of the word to the right of `pos`.  A caret inside a word takes the
 * rest of that word and its trailing separators; a caret on separators takes
 * them plus the next word. */
static unsigned int input_word_delete_end(const struct ngui_input *in,
					  unsigned int pos)
{
	if (pos < in->len && input_word_char(in->text[pos])) {
		while (pos < in->len && input_word_char(in->text[pos]))
			pos++;
		while (pos < in->len && !input_word_char(in->text[pos]))
			pos++;
		return pos;
	}
	while (pos < in->len && !input_word_char(in->text[pos]))
		pos++;
	while (pos < in->len && input_word_char(in->text[pos]))
		pos++;
	return pos;
}

static void input_sel_bounds(const struct ngui_input *in,
			     unsigned int *a, unsigned int *b)
{
	if (in->anchor < in->cursor) {
		*a = in->anchor;
		*b = in->cursor;
	} else {
		*a = in->cursor;
		*b = in->anchor;
	}
}

/* Remove [a, b) and keep cursor/anchor consistent.  Returns 1 when the text
 * changed. */
static int input_delete_range(struct ngui_input *in, unsigned int a,
			      unsigned int b)
{
	unsigned int i;

	if (a >= b || b > in->len)
		return 0;
	for (i = b; i < in->len; i++)
		in->text[i - (b - a)] = in->text[i];
	in->len -= b - a;
	in->text[in->len] = '\0';
	if (in->cursor >= b)
		in->cursor -= b - a;
	else if (in->cursor > a)
		in->cursor = a;
	if (in->anchor >= b)
		in->anchor -= b - a;
	else if (in->anchor > a)
		in->anchor = a;
	return 1;
}

static int input_delete_selection(struct ngui_input *in)
{
	unsigned int a, b;

	input_sel_bounds(in, &a, &b);
	return input_delete_range(in, a, b);
}

static void input_insert(struct ngui_input *in, char c)
{
	unsigned int i;

	input_delete_selection(in);
	if (in->len + 1 >= NGUI_INPUT_MAX)
		return;
	i = in->len;
	while (i > in->cursor) {
		in->text[i] = in->text[i - 1];
		i--;
	}
	in->text[in->cursor] = c;
	in->cursor++;
	in->len++;
	in->text[in->len] = '\0';
	in->anchor = in->cursor;
}

static void input_delete(struct ngui_input *in, int back)
{
	unsigned int pos;

	if (back) {
		if (in->cursor == 0)
			return;
		pos = in->cursor - 1;
	} else {
		if (in->cursor >= in->len)
			return;
		pos = in->cursor;
	}
	input_delete_range(in, pos, pos + 1);
}

static void input_move_to(struct ngui_input *in, unsigned int pos)
{
	if (pos > in->len)
		pos = in->len;
	in->cursor = pos;
	in->anchor = pos;
}

/* Two presses in the same field within this window select all of its text. */
#define NGUI_DOUBLE_CLICK_MS 500

static int input_text_w(struct ngui *ui, const char *s, unsigned int n)
{
	return (int)ngui_text_width_px(ui, s, n, ui->font_px, 0, 0, 0);
}

/* Advance of one byte in 26.6 pixels, matching input_text_w().  Measure a
 * string once from its running sum instead of remeasuring every prefix
 * (which was O(n^2) for a click or a caret move). */
static int input_advance(struct ngui *ui, unsigned char c)
{
	struct ufont_face *f = ngui_face(ui, 0, 0, 0);

	if (!f)
		return 8 << 6;
	return ufont_advance_cp(f, ui ? ui->font_px : 14, c);
}

/* Character position under a content-relative x, clamped to the visible
 * part of the field.  Proportional text means the prefix must be measured. */
static unsigned int input_pos_at(struct ngui *ui, const struct ngui_input *in,
				 int inner_x, int x)
{
	unsigned int i, n, best = 0;
	int rel = x - inner_x;
	int total = 0;

	if (rel <= 0 || in->scroll >= in->len)
		return in->scroll;
	n = in->len - in->scroll;
	for (i = 1; i <= n; i++) {
		total += input_advance(ui,
				(unsigned char)in->text[in->scroll + i - 1]);
		if (((total + 32) >> 6) > rel)
			break;
		best = i;
	}
	return in->scroll + best;
}

static void input_draw_selection(struct ngui *ui, const struct ngui_input *in,
				 struct ngui_rect inner)
{
	unsigned int a, b, va, vb;
	int xa, xb;

	input_sel_bounds(in, &a, &b);
	if (a == b || in->scroll >= in->len)
		return;
	va = a < in->scroll ? in->scroll : a;
	vb = b < in->len ? b : in->len;
	if (va >= vb)
		return;
	xa = input_text_w(ui, in->text + in->scroll, va - in->scroll);
	xb = input_text_w(ui, in->text + in->scroll, vb - in->scroll);
	if (xb > xa)
		ngui_fill_rect(ui, rect_make(inner.x + xa, inner.y,
					     xb - xa,
					     ngui_text_line_height(ui,
								  ui->font_px,
								  0)),
			       ui->theme.selection);
}

/* Scroll the first-visible-character index until the caret is visible. */
static void input_scroll_to_cursor(struct ngui *ui, struct ngui_input *in,
				   int inner_w)
{
	int total = 0;
	unsigned int p;

	if (in->scroll > in->len)
		in->scroll = in->len;
	if (in->cursor < in->scroll)
		in->scroll = in->cursor;
	if (inner_w <= 0) {
		in->scroll = in->len;
		return;
	}
	for (p = in->scroll; p < in->cursor; p++)
		total += input_advance(ui, (unsigned char)in->text[p]);
	while (in->scroll < in->cursor &&
	       ((total + 32) >> 6) > inner_w) {
		total -= input_advance(ui,
				(unsigned char)in->text[in->scroll]);
		in->scroll++;
	}
	if (in->scroll > in->len)
		in->scroll = in->len;
}

/* Secret fields are measured and painted from a '*' mask: the real text is
 * swapped out for everything except the edit loop, so the caret, selection
 * and click positions all follow the masked width. */
static char secret_save[NGUI_INPUT_MAX];

static void secret_mask(struct ngui_input *in)
{
	unsigned int i;

	for (i = 0; i <= in->len && i < NGUI_INPUT_MAX; i++) {
		secret_save[i] = in->text[i];
		in->text[i] = i < in->len ? '*' : '\0';
	}
}

static void secret_unmask(struct ngui_input *in)
{
	unsigned int i;

	for (i = 0; i <= in->len && i < NGUI_INPUT_MAX; i++) {
		in->text[i] = secret_save[i];
		secret_save[i] = 0;
	}
}

int ngui_text_input(struct ngui *ui, unsigned int id, struct ngui_rect r,
		    struct ngui_input *in)
{
	struct ngui_rect inner;
	int focused = !in->disabled && (ui->focus == id);
	int result = 0;
	int avail, line_h, k;
	int changed = 0;

	line_h = ngui_text_line_height(ui, ui->font_px, 0);
	if (line_h < 1)
		line_h = 16;
	inner = rect_make(r.x + 4, r.y + (r.h - line_h) / 2, r.w - 8,
			  line_h);
	if (inner.w < 0)
		inner.w = 0;
	if (inner.h < 1)
		inner.h = 1;
	avail = inner.w;
	if (in->secret)
		secret_mask(in);
	ngui_cursor_rect(ui, r, in->disabled ? CURSOR_NOT_ALLOWED : CURSOR_TEXT);

	if (in->disabled) {
		/* A field that became disabled while focused gives the focus
		 * back, and a press cannot start a drag or a selection. */
		if (ui->focus == id)
			ngui_set_focus(ui, 0);
		in->dragging = 0;
	} else if (ui->pressed &&
		   ngui_rect_contains(&r, ui->press_x, ui->press_y)) {
		unsigned int now = u_ticks_ms();
		int dbl = in->last_click_ms &&
			  (unsigned int)(now - in->last_click_ms) <=
			  NGUI_DOUBLE_CLICK_MS;

		if (dbl) {
			/* Double click: select the whole text and keep it
			 * selected while the second press is held. */
			in->anchor = 0;
			in->cursor = in->len;
			in->dragging = 0;
		} else {
			unsigned int pos = input_pos_at(ui, in, inner.x,
							ui->press_x);

			in->cursor = pos;
			in->anchor = pos;
			in->dragging = 1;
		}
		in->last_click_ms = now;
		ui->focus = id;
		ui->focus_claimed = 1;
		ui->last_blink = now;
		ui->caret_on = 1;
		focused = 1;
	} else if (ui->pressed) {
		in->dragging = 0;
	}

	/* Extend the selection while the button that started in this field is
	 * still held.  Sampled coordinates may be outside the canvas.  The
	 * release *event* is authoritative: the sampled button state can lag
	 * the event queue by a frame. */
	if (!in->disabled && in->dragging && (ui->buttons & 1) &&
	    !ui->released) {
		in->cursor = input_pos_at(ui, in, inner.x, ui->mouse_x);
		/* Keep redrawing when the pointer leaves the window. */
		ngui_invalidate(ui);
	}
	if (ui->released)
		in->dragging = 0;

	if (focused) {
		if (in->secret)
			secret_unmask(in);
		while ((k = ngui_key(ui)) != 0) {
			if (in->secret) {
				/* No word boundaries inside a password. */
				if (k == NGUI_KEY_CTRL_LEFT)
					k = NGUI_KEY_HOME;
				else if (k == NGUI_KEY_CTRL_RIGHT)
					k = NGUI_KEY_END;
			}
			if (k == '\n' || k == '\r') {
				result |= NGUI_INPUT_SUBMIT;
				break;
			}
			if (k == NGUI_KEY_ESC || k == NGUI_KEY_TAB) {
				result |= NGUI_INPUT_CANCEL;
				if (k == NGUI_KEY_TAB)
					result |= NGUI_INPUT_NEXT;
				ui->focus = 0;
				break;
			}
			if (k == NGUI_KEY_BACKSPACE || k == 0x7F) {
				if (!input_delete_selection(in))
					input_delete(in, 1);
				changed = 1;
			} else if (k == NGUI_KEY_DELETE) {
				if (!input_delete_selection(in))
					input_delete(in, 0);
				changed = 1;
			} else if (k == NGUI_KEY_CTRL_BACKSPACE) {
				if (input_delete_selection(in))
					changed = 1;
				else
					changed = input_delete_range(in,
						input_word_prev(in, in->cursor),
						in->cursor);
			} else if (k == NGUI_KEY_CTRL_DELETE) {
				if (input_delete_selection(in)) {
					changed = 1;
				} else {
					unsigned int a = in->cursor;
					unsigned int b = input_word_delete_end(in,
									      a);

					/* At the end of the line, delete the word
					 * before the caret instead of doing
					 * nothing. */
					if (b == a) {
						a = input_word_prev(in, in->cursor);
						b = in->cursor;
					}
					changed = input_delete_range(in, a, b);
				}
			} else if (k == NGUI_KEY_LEFT) {
				input_move_to(in, in->cursor > 0 ? in->cursor - 1 : 0);
			} else if (k == NGUI_KEY_RIGHT) {
				input_move_to(in, in->cursor < in->len
						  ? in->cursor + 1 : in->len);
			} else if (k == NGUI_KEY_CTRL_LEFT) {
				input_move_to(in, input_word_prev(in, in->cursor));
			} else if (k == NGUI_KEY_CTRL_RIGHT) {
				input_move_to(in, input_word_next(in, in->cursor));
			} else if (k == NGUI_KEY_HOME) {
				input_move_to(in, 0);
			} else if (k == NGUI_KEY_END) {
				input_move_to(in, in->len);
			} else if (k == 0x01) {   /* Ctrl+A: select all */
				in->anchor = 0;
				in->cursor = in->len;
			} else if (k == 0x15) {   /* Ctrl+U */
				in->len = 0;
				in->cursor = 0;
				in->anchor = 0;
				in->text[0] = '\0';
				changed = 1;
			} else if (k >= 0x20 && k <= 0x7E) {
				input_insert(in, (char)k);
				changed = 1;
			}
		}
		if (in->secret)
			secret_mask(in);
	}

	ngui_fill_rect(ui, r, focused ? ui->theme.panel_alt : ui->theme.panel);
	/* Inset edge: the shadow sits on the top/left, the light on the
	 * bottom/right.  A focused field keeps the shape in accent blue. */
	if (focused)
		bevel_rect(ui, r, ui->theme.accent,
			   shade565(ui->theme.accent, 4));
	else
		bevel_rect(ui, r, shade565(ui->theme.panel, -4),
			   shade565(ui->theme.panel, 4));

	if (!in->disabled)
		input_scroll_to_cursor(ui, in, avail);

	ngui_push_clip(ui, inner);
	if (in->len == 0 && in->placeholder) {
		ngui_text_px(ui, inner.x, inner.y, in->placeholder,
			     slen(in->placeholder), ui->theme.text_dim,
			     ui->font_px, 0, 0, 0);
	} else {
		if (focused)
			input_draw_selection(ui, in, inner);
		ngui_text_px(ui, inner.x, inner.y, in->text + in->scroll,
			     slen(in->text + in->scroll),
			     in->disabled ? ui->theme.text_dim :
					    ui->theme.text,
			     ui->font_px, 0, 0, 0);
	}

	if (focused && ui->caret_on) {
		int cx = 0;

		if (in->cursor > in->scroll)
			cx = input_text_w(ui, in->text + in->scroll,
					  in->cursor - in->scroll);
		if (cx < 0)
			cx = 0;
		if (avail > 0 && cx >= avail)
			cx = avail - 1;
		if (avail > 0 && cx < avail)
			ngui_fill_rect(ui, rect_make(inner.x + cx, inner.y,
						     1, inner.h),
				       ui->theme.accent);
	}
	ngui_pop_clip(ui);
	if (in->secret)
		secret_unmask(in);

	if (changed)
		result |= NGUI_INPUT_CHANGED;
	return result;
}

static int scrollable(const struct ngui_scroll *s)
{
	return s->content_h > s->view_h && s->view_h > 0;
}

static int scroll_thumb_h(const struct ngui_rect *r,
			  const struct ngui_scroll *s)
{
	int h = 0;

	if (s->content_h > 0)
		h = r->h * s->view_h / s->content_h;
	if (h < 12)
		h = 12;
	if (h > r->h)
		h = r->h;
	return h;
}

static int scroll_thumb_y(const struct ngui_rect *r,
			  const struct ngui_scroll *s)
{
	int th = scroll_thumb_h(r, s);
	int avail = r->h - th;
	int max = s->content_h - s->view_h;

	if (avail <= 0 || max <= 0)
		return r->y;
	return r->y + s->offset * avail / max;
}

static void scroll_clamp(struct ngui_scroll *s)
{
	int max = s->content_h - s->view_h;

	if (max < 0)
		max = 0;
	if (s->offset > max)
		s->offset = max;
	if (s->offset < 0)
		s->offset = 0;
}

void ngui_scroll_to(struct ngui_scroll *s, int offset)
{
	s->offset = offset;
	scroll_clamp(s);
}

void ngui_scroll_ensure_visible(struct ngui_scroll *s, int y, int h)
{
	if (y < s->offset)
		s->offset = y;
	else if (y + h > s->offset + s->view_h)
		s->offset = y + h - s->view_h;
	scroll_clamp(s);
}

#define SCROLLBAR_W       8
#define SCROLLBAR_INSET   2
#define SCROLLBAR_HIT_W   14
#define SCROLLBAR_STEPS   8
#define SCROLLBAR_STEP_MS 14

static struct ngui_rect scroll_track_rect(const struct ngui_rect *r)
{
	struct ngui_rect t;
	int inset = SCROLLBAR_INSET;

	if (r->w < SCROLLBAR_W + 2 * inset || r->h <= 2 * inset)
		inset = 0;
	t.x = r->x + r->w - SCROLLBAR_W - inset;
	t.y = r->y + inset;
	t.w = SCROLLBAR_W;
	t.h = r->h - 2 * inset;
	return t;
}

static struct ngui_rect scroll_hit_rect(const struct ngui_rect *r)
{
	struct ngui_rect h = *r;
	int w = SCROLLBAR_HIT_W;

	if (w > r->w)
		w = r->w;
	h.x = r->x + r->w - w;
	h.w = w;
	return h;
}

static int pointer_in_rect(struct ngui *ui, const struct ngui_rect *r)
{
	if (!ui->inside || !ngui_rect_contains(r, ui->mouse_x, ui->mouse_y))
		return 0;
	if (ui->nclip > 0 &&
	    !ngui_rect_contains(&ui->clip[ui->nclip - 1], ui->mouse_x,
				ui->mouse_y))
		return 0;
	return 1;
}

/* Width of the pill for one animation step.  The bar grows into the pane
 * from its right edge, so the animation needs no alpha compositing. */
static int scroll_bar_w(int vis)
{
	if (vis <= 0)
		return 0;
	if (vis >= SCROLLBAR_STEPS)
		return SCROLLBAR_W;
	return 1 + (vis - 1) * (SCROLLBAR_W - 1) / (SCROLLBAR_STEPS - 1);
}

/* Advance the overlay bar animation.  The bar stays hidden while the pointer
 * is outside the pane and slides in on hover; a drag pins it open.  Setting
 * ui->dirty while steps remain makes the app draw the next frame. */
static void scroll_bar_update(struct ngui *ui, const struct ngui_rect *r,
			      struct ngui_scroll *s)
{
	int hover, target, steps;
	unsigned int now, due;

	if (s->hide_bar || !scrollable(s)) {
		s->dragging = 0;
		s->bar_vis = 0;
		s->bar_target = 0;
		s->bar_hot = 0;
		return;
	}

	{
		struct ngui_rect hit = scroll_hit_rect(r);

		hover = pointer_in_rect(ui, r);
		s->bar_hot = hover &&
			     ngui_rect_contains(&hit, ui->mouse_x, ui->mouse_y);
	}
	target = (hover || s->dragging) ? SCROLLBAR_STEPS : 0;
	now = u_ticks_ms();
	if (target != s->bar_target) {
		s->bar_target = target;
		s->bar_ms = now;
		if (s->bar_vis != target)
			ui->dirty = 1;
		return;
	}
	if (s->bar_vis == target)
		return;

	due = now - s->bar_ms;
	{
		/* A full-window frame costs several of the nominal 14 ms
		 * steps on a slow CPU; stretching the slide by the measured
		 * frame cost keeps the hover animation from saturating the
		 * machine (the bar still reaches its target quickly). */
		unsigned int step_ms = SCROLLBAR_STEP_MS + ui->frame_ms;

		if (step_ms > 100)
			step_ms = 100;
		steps = (int)(due / step_ms);
		if (steps > 0) {
			if (target > s->bar_vis) {
				s->bar_vis += steps;
				if (s->bar_vis > target)
					s->bar_vis = target;
			} else {
				s->bar_vis -= steps;
				if (s->bar_vis < target)
					s->bar_vis = target;
			}
			s->bar_ms += (unsigned int)steps * step_ms;
		}
	}
	if (s->bar_vis != target)
		ui->dirty = 1;
}

static void scroll_bar_press(struct ngui_scroll *s,
			     const struct ngui_rect *track, int th, int y)
{
	int ty = scroll_thumb_y(track, s);

	if (y >= ty && y < ty + th) {
		s->dragging = 1;
		s->drag_dy = y - ty;
	} else {
		int rel = y - track->y - th / 2;
		int avail = track->h - th;
		int max = s->content_h - s->view_h;

		if (rel < 0)
			rel = 0;
		if (rel > avail)
			rel = avail;
		if (avail > 0)
			s->offset = rel * max / avail;
		s->dragging = 1;
		s->drag_dy = th / 2;
		scroll_clamp(s);
	}
}

static void scroll_bar_drag(struct ngui_scroll *s,
			    const struct ngui_rect *track, int th, int y)
{
	int rel = y - track->y - s->drag_dy;
	int avail = track->h - th;
	int max = s->content_h - s->view_h;

	if (rel < 0)
		rel = 0;
	if (rel > avail)
		rel = avail;
	if (avail > 0)
		s->offset = rel * max / avail;
	scroll_clamp(s);
}

static void scroll_sync(struct ngui *ui, struct ngui_scroll *s)
{
	if (s->offset != s->last_offset) {
		s->last_offset = s->offset;
		ui->frame_full = 1;
	}
}

void ngui_scroll_begin(struct ngui *ui, struct ngui_rect r,
		       struct ngui_scroll *s)
{
	struct ngui_rect track, hit;
	int th;

	s->view_h = r.h;
	scroll_clamp(s);
	if (!ui->buttons)
		s->dragging = 0;
	scroll_bar_update(ui, &r, s);

	if (!s->hide_bar && scrollable(s)) {
		track = scroll_track_rect(&r);
		hit = scroll_hit_rect(&r);
		th = scroll_thumb_h(&track, s);
		if (ui->pressed &&
		    ngui_rect_contains(&hit, ui->press_x, ui->press_y)) {
			scroll_bar_press(s, &track, th, ui->press_y);
			/* The bar is on top of the content: a drag must not
			 * also activate a row or button below it. */
			ui->pressed = 0;
			ui->clicked = 0;
		}
		/* Sampled buttons are authoritative while held: some event
		 * paths deliver the press late or coalesce it with the
		 * release.  Start the drag from the current pointer position
		 * as well, but only once the bar is fully visible. */
		if (!s->dragging && (ui->buttons & 1) &&
		    s->bar_hot && s->bar_vis == SCROLLBAR_STEPS)
			scroll_bar_press(s, &track, th, ui->mouse_y);
		if (s->dragging && (ui->buttons & 1))
			scroll_bar_drag(s, &track, th, ui->mouse_y);
		if (ui->released)
			s->dragging = 0;
	}
	scroll_sync(ui, s);
	ngui_push_clip(ui, r);
}

void ngui_scroll_end(struct ngui *ui, struct ngui_rect r,
		     struct ngui_scroll *s)
{
	struct ngui_rect track, thumb;
	int bw, th, ty;
	unsigned short color;

	ngui_pop_clip(ui);
	scroll_sync(ui, s);
	/* content_h is often known only after drawing, so advance the state
	 * here as well; a new target requests a follow-up frame. */
	scroll_bar_update(ui, &r, s);
	if (s->hide_bar || !scrollable(s) || s->bar_vis <= 0)
		return;

	track = scroll_track_rect(&r);
	bw = scroll_bar_w(s->bar_vis);
	if (bw <= 0)
		return;
	th = scroll_thumb_h(&track, s);
	ty = scroll_thumb_y(&track, s);
	thumb = rect_make(r.x + r.w - SCROLLBAR_INSET - bw, ty, bw, th);
	color = s->dragging ? ui->theme.accent :
		s->bar_hot ? ui->theme.text_dim : ui->theme.border;
	ngui_fill_round_rect(ui, thumb, bw / 2, bw / 2, bw / 2, bw / 2,
			     color);
	if (s->bar_hot) {
		ngui_set_cursor(ui, CURSOR_DEFAULT);
		/* The strip sits over the content: motion along it must not
		 * repaint the pane below. */
		ngui_hot_rect(ui, scroll_hit_rect(&r));
	}
}

int ngui_scroll_wheel(struct ngui *ui, struct ngui_rect r,
		      struct ngui_scroll *s)
{
	if (!ui->scroll_y ||
	    !ngui_rect_contains(&r, ui->mouse_x, ui->mouse_y))
		return 0;
	ngui_scroll_to(s, s->offset + ui->scroll_y);
	scroll_sync(ui, s);
	ui->scroll_y = 0;
	return 1;
}

int ngui_scroll_keys(struct ngui *ui, struct ngui_scroll *s)
{
	int k = ngui_key_peek(ui);
	int page;

	if (k != NGUI_KEY_PAGE_UP && k != NGUI_KEY_PAGE_DOWN)
		return 0;
	page = s->view_h - 22;
	if (page < 22)
		page = 22;
	ngui_key(ui);
	if (k == NGUI_KEY_PAGE_UP)
		s->offset -= page;
	else
		s->offset += page;
	scroll_clamp(s);
	scroll_sync(ui, s);
	return 1;
}

/* ---- multi-line text area ---------------------------------------------- */

#define TA_PAD_X          6
#define TA_PAD_Y          4
#define TA_TAB_COLS       4
#define TA_SCROLL_RESERVE 10

struct ta_metrics {
	int rows;
	int caret_row;
	int caret_pen;               /* 26.6 pixels from the visual-line start */
	unsigned int seg_start;
	unsigned int seg_end;
};

static int ta_word_char(unsigned char c)
{
	return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
	       (c >= '0' && c <= '9') || c == '_' || c >= 0x80;
}

/* Advance of one character in 26.6 pixels, matching ngui_text_px()'s
 * mono face (or its 8 px bitmap fallback).  Tabs are handled separately. */
static int ta_char_advance(struct ngui *ui, unsigned char c)
{
	struct ufont_face *f = ngui_face(ui, 0, 0, 1);
	int a;

	if (!f)
		return 8 << 6;
	a = ufont_advance_cp(f, ui ? ui->font_px : 14, c);
	return a > 0 ? a : (8 << 6);
}

static int ta_tab_advance(struct ngui *ui, int pen)
{
	int tab = ta_char_advance(ui, ' ') * TA_TAB_COLS;

	if (tab < 1)
		tab = 8 << 6;
	return tab - pen % tab;
}

static int ta_pen_at(struct ngui *ui, const struct ngui_text_area *ta,
		     unsigned int start, unsigned int pos)
{
	int pen = 0;
	unsigned int p;

	if (pos > ta->len)
		pos = ta->len;
	for (p = start; p < pos; p++) {
		if (ta->text[p] == '\t')
			pen += ta_tab_advance(ui, pen);
		else
			pen += ta_char_advance(ui, (unsigned char)ta->text[p]);
	}
	return pen;
}

static unsigned int ta_line_end(const struct ngui_text_area *ta,
				unsigned int pos)
{
	while (pos < ta->len && ta->text[pos] != '\n')
		pos++;
	return pos;
}

/* End of the visual segment starting at s, wrapping at `avail` (26.6
 * pixels).  Breaks after the last space/tab that fits; otherwise breaks
 * before the character that would overflow.  Always consumes >= 1 char when
 * s < e, so callers cannot loop. */
static unsigned int ta_seg_end(struct ngui *ui,
			       const struct ngui_text_area *ta,
			       unsigned int s, unsigned int e, int avail,
			       int *used)
{
	unsigned int p = s, last_break = s;
	int pen = 0, last_pen = 0;

	if (avail < 1)
		avail = 1;
	while (p < e) {
		unsigned char c = (unsigned char)ta->text[p];
		int w;

		if (c == '\t')
			w = ta_tab_advance(ui, pen);
		else
			w = ta_char_advance(ui, c);
		if (pen + w > avail && p > s) {
			if (last_break > s) {
				*used = last_pen;
				return last_break;
			}
			*used = pen;
			return p;
		}
		pen += w;
		p++;
		if (c == ' ' || c == '\t') {
			last_break = p;
			last_pen = pen;
		}
		if (pen >= avail && p < e) {
			*used = pen;
			return p;
		}
	}
	*used = pen;
	return e;
}

static void ta_sel_bounds(const struct ngui_text_area *ta,
			  unsigned int *a, unsigned int *b)
{
	if (ta->anchor < ta->cursor) {
		*a = ta->anchor;
		*b = ta->cursor;
	} else {
		*a = ta->cursor;
		*b = ta->anchor;
	}
}

static int ta_delete_range(struct ngui_text_area *ta, unsigned int a,
			   unsigned int b)
{
	unsigned int i;

	if (a >= b || b > ta->len)
		return 0;
	for (i = b; i < ta->len; i++)
		ta->text[i - (b - a)] = ta->text[i];
	ta->len -= b - a;
	ta->text[ta->len] = '\0';
	if (ta->cursor >= b)
		ta->cursor -= b - a;
	else if (ta->cursor > a)
		ta->cursor = a;
	if (ta->anchor >= b)
		ta->anchor -= b - a;
	else if (ta->anchor > a)
		ta->anchor = a;
	return 1;
}

static int ta_delete_selection(struct ngui_text_area *ta)
{
	unsigned int a, b;

	ta_sel_bounds(ta, &a, &b);
	return ta_delete_range(ta, a, b);
}

static int ta_insert_char(struct ngui_text_area *ta, char c)
{
	unsigned int i;

	ta_delete_selection(ta);
	if (ta->len + 1 >= ta->cap)
		return 0;
	i = ta->len + 1;
	while (i > ta->cursor) {
		ta->text[i] = ta->text[i - 1];
		i--;
	}
	ta->text[ta->cursor] = c;
	ta->cursor++;
	ta->len++;
	ta->anchor = ta->cursor;
	return 1;
}

static unsigned int ta_word_next(const struct ngui_text_area *ta,
				 unsigned int pos)
{
	while (pos < ta->len && ta_word_char((unsigned char)ta->text[pos]))
		pos++;
	while (pos < ta->len && !ta_word_char((unsigned char)ta->text[pos]))
		pos++;
	return pos;
}

static unsigned int ta_word_prev(const struct ngui_text_area *ta,
				 unsigned int pos)
{
	while (pos > 0 && !ta_word_char((unsigned char)ta->text[pos - 1]))
		pos--;
	while (pos > 0 && ta_word_char((unsigned char)ta->text[pos - 1]))
		pos--;
	return pos;
}

static unsigned int ta_word_delete_end(const struct ngui_text_area *ta,
				       unsigned int pos)
{
	if (pos < ta->len && ta_word_char((unsigned char)ta->text[pos])) {
		while (pos < ta->len &&
		       ta_word_char((unsigned char)ta->text[pos]))
			pos++;
		while (pos < ta->len &&
		       !ta_word_char((unsigned char)ta->text[pos]))
			pos++;
		return pos;
	}
	while (pos < ta->len && !ta_word_char((unsigned char)ta->text[pos]))
		pos++;
	while (pos < ta->len && ta_word_char((unsigned char)ta->text[pos]))
		pos++;
	return pos;
}

/* ---- visual-line layout cache ------------------------------------------
 *
 * The editor used to walk the whole buffer two or three times per frame to
 * find the visual lines (and each character advance was a division before
 * the per-face advance cache).  The layout only changes when the text, the
 * width or the font size does, so keep the segment table of the last used
 * layouts and rebuild it only when a cheap 32-bit hash of the text differs.
 * Memory comes from the app heap; if it cannot be allocated the old path
 * runs unchanged. */
#define TA_CACHE_SLOTS 2
#define TA_SEG_MAX     32768u

struct ta_seg {
	unsigned int start, end;
	unsigned int line_start;   /* first byte of the logical line */
	unsigned int line_no;      /* 1-based */
	int row;
};

struct ta_cache {
	struct ngui_text_area *ta;
	const char *text;
	unsigned int len;
	int avail;
	int px;
	unsigned int hash;
	int rows;
	struct ta_seg *seg;
	unsigned int cap;
	unsigned int stamp;
};

static struct ta_cache ta_caches[TA_CACHE_SLOTS];
static unsigned int ta_cache_stamp;

static unsigned int ta_hash(const char *s, unsigned int len)
{
	unsigned int h = 2166136261u;
	unsigned int i = 0;

	while (i + 4 <= len) {
		unsigned int v;

		memcpy(&v, s + i, 4);
		h = (h ^ v) * 16777619u;
		i += 4;
	}
	while (i < len) {
		h = (h ^ (unsigned char)s[i]) * 16777619u;
		i++;
	}
	return h;
}

static int ta_seg_grow(struct ta_cache *c, unsigned int need)
{
	struct ta_seg *n;
	unsigned int cap;

	if (need <= c->cap)
		return 1;
	cap = c->cap ? c->cap : 256u;
	while (cap < need) {
		if (cap >= TA_SEG_MAX)
			return 0;
		cap <<= 1;
	}
	if (cap > TA_SEG_MAX)
		cap = TA_SEG_MAX;
	if (need > cap)
		return 0;
	n = (struct ta_seg *)realloc(c->seg, cap * sizeof(*n));
	if (!n)
		return 0;
	c->seg = n;
	c->cap = cap;
	return 1;
}

static int ta_build(struct ngui *ui, const struct ngui_text_area *ta,
		    int avail, struct ta_cache *c)
{
	unsigned int pos = 0, line_start = 0, line_no = 1, row = 0;

	for (;;) {
		unsigned int le = ta_line_end(ta, pos);
		unsigned int s = pos;

		for (;;) {
			unsigned int e;
			int used = 0;

			if (!ta_seg_grow(c, row + 1))
				return 0;
			if (s >= le)
				e = le;
			else
				e = ta_seg_end(ui, ta, s, le, avail, &used);
			c->seg[row].start = s;
			c->seg[row].end = e;
			c->seg[row].line_start = line_start;
			c->seg[row].line_no = line_no;
			c->seg[row].row = (int)row;
			row++;
			if (e >= le)
				break;
			s = e;
		}
		if (le >= ta->len)
			break;
		pos = le + 1;
		line_start = pos;
		line_no++;
	}
	c->rows = (int)row;
	return 1;
}

/* Return the cached layout for this text/width/size, building it on a miss,
 * and fill the caret metrics.  NULL means the caller should use ta_measure()
 * and the uncached draw loop. */
static struct ta_cache *ta_layout(struct ngui *ui, struct ngui_text_area *ta,
				  int avail, struct ta_metrics *m,
				  unsigned int *line_out,
				  unsigned int *column_out)
{
	struct ta_cache *c = 0;
	unsigned int hash, i, lo, hi, found;

	if (!ui || !ta || !ta->text)
		return 0;
	hash = ta_hash(ta->text, ta->len);
	for (i = 0; i < TA_CACHE_SLOTS; i++) {
		if (ta_caches[i].seg && ta_caches[i].ta == ta &&
		    ta_caches[i].text == ta->text &&
		    ta_caches[i].len == ta->len &&
		    ta_caches[i].avail == avail &&
		    ta_caches[i].px == ui->font_px &&
		    ta_caches[i].hash == hash) {
			c = &ta_caches[i];
			break;
		}
	}
	if (!c) {
		for (i = 0; i < TA_CACHE_SLOTS; i++) {
			if (!ta_caches[i].ta) {
				c = &ta_caches[i];
				break;
			}
		}
		if (!c) {
			c = &ta_caches[0];
			if (ta_caches[1].stamp < c->stamp)
				c = &ta_caches[1];
		}
		if (!ta_build(ui, ta, avail, c)) {
			c->ta = 0;
			c->text = 0;
			c->len = 0;
			c->hash = 0;
			return 0;
		}
		c->ta = ta;
		c->text = ta->text;
		c->len = ta->len;
		c->avail = avail;
		c->px = ui->font_px;
		c->hash = hash;
	}
	c->stamp = ++ta_cache_stamp;
	if (c->rows <= 0)
		return 0;

	m->rows = c->rows;
	lo = 0;
	hi = (unsigned int)c->rows - 1;
	found = hi;
	while (lo <= hi) {
		unsigned int mid = (lo + hi) / 2;

		if (c->seg[mid].end >= ta->cursor) {
			found = mid;
			if (mid == 0)
				break;
			hi = mid - 1;
		} else {
			lo = mid + 1;
		}
	}
	m->caret_row = c->seg[found].row;
	m->caret_pen = ta_pen_at(ui, ta, c->seg[found].start, ta->cursor);
	m->seg_start = c->seg[found].start;
	m->seg_end = c->seg[found].end;
	*line_out = c->seg[found].line_no;
	*column_out = ta->cursor - c->seg[found].line_start + 1;
	return c;
}

static void ta_draw_segment(struct ngui *ui,
			    const struct ngui_text_area *ta,
			    unsigned int s, unsigned int e, int x0, int y,
			    unsigned int sel_a, unsigned int sel_b);

static void ta_draw_cached(struct ngui *ui, const struct ngui_text_area *ta,
			   const struct ngui_rect *view, int line_h,
			   const struct ta_cache *c, unsigned int sel_a,
			   unsigned int sel_b)
{
	int first = 0, row, last;

	if (ta->scroll.offset > TA_PAD_Y)
		first = (ta->scroll.offset - TA_PAD_Y) / line_h;
	if (first < 0)
		first = 0;
	if (first >= c->rows)
		return;
	last = first + view->h / line_h + 2;
	if (last > c->rows)
		last = c->rows;
	for (row = first; row < last; row++) {
		const struct ta_seg *sg = &c->seg[row];
		int y = view->y + TA_PAD_Y + row * line_h -
			ta->scroll.offset;

		if (y + line_h <= view->y)
			continue;
		if (y >= view->y + view->h)
			break;
		ta_draw_segment(ui, ta, sg->start, sg->end,
				view->x + TA_PAD_X, y, sel_a, sel_b);
	}
}

static void ta_measure(struct ngui *ui, const struct ngui_text_area *ta,
		       int avail, struct ta_metrics *m,
		       unsigned int *line_out, unsigned int *column_out)
{
	unsigned int pos = 0, line_start = 0, line_no = 1;
	int row = 0, found = 0;

	m->rows = 0;
	m->caret_row = 0;
	m->caret_pen = 0;
	m->seg_start = 0;
	m->seg_end = 0;
	*line_out = 1;
	*column_out = 1;

	for (;;) {
		unsigned int le = ta_line_end(ta, pos);
		unsigned int s = pos;

		for (;;) {
			unsigned int e;
			int used = 0;

			if (s >= le) {
				e = le;
			} else {
				e = ta_seg_end(ui, ta, s, le, avail, &used);
			}
			if (!found && ta->cursor >= s && ta->cursor <= e) {
				m->caret_row = row;
				m->caret_pen = ta_pen_at(ui, ta, s,
							 ta->cursor);
				m->seg_start = s;
				m->seg_end = e;
				found = 1;
			}
			row++;
			if (e >= le)
				break;
			s = e;
		}
		if (ta->cursor >= line_start && ta->cursor <= le) {
			*line_out = line_no;
			*column_out = ta->cursor - line_start + 1;
		}
		if (le >= ta->len)
			break;
		pos = le + 1;
		line_start = pos;
		line_no++;
	}
	m->rows = row;
}

static struct ta_cache *ta_update_layout(struct ngui *ui,
					 struct ngui_text_area *ta, int avail,
					 struct ta_metrics *m,
					 unsigned int *line_out,
					 unsigned int *column_out)
{
	struct ta_cache *c = ta_layout(ui, ta, avail, m, line_out,
				       column_out);

	if (!c)
		ta_measure(ui, ta, avail, m, line_out, column_out);
	return c;
}

/* Position at a 26.6 x offset inside [s, e), rounded to the nearest character
 * boundary. */
static unsigned int ta_pos_at_pen(struct ngui *ui,
				  const struct ngui_text_area *ta,
				  unsigned int s, unsigned int e, int target)
{
	unsigned int p = s;
	int pen = 0;

	if (target < 0)
		target = 0;
	while (p < e) {
		int w = ta->text[p] == '\t' ? ta_tab_advance(ui, pen) :
			ta_char_advance(ui, (unsigned char)ta->text[p]);

		if (target < pen + (w + 1) / 2)
			return p;
		pen += w;
		p++;
	}
	return e;
}

/* The position on visual row `target_row` closest to `target_pen`. */
static unsigned int ta_pos_at_row(struct ngui *ui,
				  const struct ngui_text_area *ta,
				  int avail, int target_row, int target_pen)
{
	unsigned int pos = 0;
	int row = 0;

	if (target_row < 0)
		target_row = 0;
	for (;;) {
		unsigned int le = ta_line_end(ta, pos);
		unsigned int s = pos;

		for (;;) {
			unsigned int e;
			int used = 0;

			if (s >= le)
				e = le;
			else
				e = ta_seg_end(ui, ta, s, le, avail, &used);
			if (row == target_row)
				return ta_pos_at_pen(ui, ta, s, e, target_pen);
			row++;
			if (e >= le)
				break;
			s = e;
		}
		if (le >= ta->len)
			break;
		pos = le + 1;
	}
	return ta->len;
}

static unsigned int ta_pos_at_xy(struct ngui *ui,
				 const struct ngui_text_area *ta,
				 int avail, const struct ngui_rect *view,
				 int x, int y)
{
	int line_h = ngui_text_line_height(ui, ui->font_px, 1);
	int row, pen;

	if (line_h < 1)
		line_h = 16;
	if (y < view->y)
		y = view->y;
	if (y >= view->y + view->h)
		y = view->y + view->h - 1;
	row = (y - view->y - TA_PAD_Y + ta->scroll.offset) / line_h;
	if (row < 0)
		row = 0;
	pen = ((x - (view->x + TA_PAD_X)) << 6);
	if (pen < 0)
		pen = 0;
	return ta_pos_at_row(ui, ta, avail, row, pen);
}

static void ta_move_vertical(struct ngui *ui, struct ngui_text_area *ta,
			     int avail, const struct ta_metrics *m,
			     const struct ngui_rect *view, int delta)
{
	int line_h = ngui_text_line_height(ui, ui->font_px, 1);
	int target;

	if (line_h < 1)
		line_h = 16;
	target = m->caret_row + delta;
	if (target < 0)
		target = 0;
	if (target >= m->rows)
		target = m->rows > 0 ? m->rows - 1 : 0;
	ta->cursor = ta_pos_at_row(ui, ta, avail, target, m->caret_pen);
	ta->anchor = ta->cursor;
	ngui_scroll_ensure_visible(&ta->scroll,
				   TA_PAD_Y + target * line_h, line_h);
	(void)view;
}

/* Selected text gets the theme colour; a drag over a tab keeps its cells
 * highlighted.  Draws one visual segment, splitting the run at tabs so the
 * glyph positions match the pen used for wrapping and hit-testing. */
static void ta_draw_segment(struct ngui *ui,
			    const struct ngui_text_area *ta,
			    unsigned int s, unsigned int e, int x0, int y,
			    unsigned int sel_a, unsigned int sel_b)
{
	int pen = 0, run_pen = 0;
	unsigned int p, run_start = s;

	if (sel_b > sel_a) {
		unsigned int sa = sel_a > s ? sel_a : s;
		unsigned int sb = sel_b < e ? sel_b : e;

		if (sa < sb) {
			int pa = ta_pen_at(ui, ta, s, sa);
			int pb = ta_pen_at(ui, ta, s, sb);
			struct ngui_rect hr;

			hr.x = x0 + (pa >> 6);
			hr.y = y;
			hr.w = ((pb + 32) >> 6) - (pa >> 6);
			if (hr.w < 1)
				hr.w = 1;
			hr.h = ngui_text_line_height(ui, ui->font_px, 1);
			ngui_fill_rect(ui, hr, ui->theme.selection);
		}
	}

	for (p = s; p < e; p++) {
		if (ta->text[p] == '\t') {
			if (p > run_start)
				ngui_text_px(ui, x0 + (run_pen >> 6), y,
					     ta->text + run_start,
					     p - run_start, ui->theme.text,
					     ui->font_px, 0, 0, 1);
			pen += ta_tab_advance(ui, pen);
			run_start = p + 1;
			run_pen = pen;
		} else {
			pen += ta_char_advance(ui,
					       (unsigned char)ta->text[p]);
		}
	}
	if (e > run_start)
		ngui_text_px(ui, x0 + (run_pen >> 6), y, ta->text + run_start,
			     e - run_start, ui->theme.text, ui->font_px,
			     0, 0, 1);
}

int ngui_text_area(struct ngui *ui, unsigned int id, struct ngui_rect r,
		   struct ngui_text_area *ta)
{
	struct ngui_rect view;
	struct ta_metrics m;
	struct ta_cache *tc = 0;
	unsigned int line, column, sel_a, sel_b;
	int focused, avail, line_h, result = 0, k, caret_moved = 0;

	if (!ui || !ta || !ta->text)
		return 0;
	if (ta->cap < 1)
		return 0;
	if (ta->len >= ta->cap) {
		ta->len = ta->cap - 1;
		ta->text[ta->len] = '\0';
	}
	if (ta->cursor > ta->len)
		ta->cursor = ta->len;
	if (ta->anchor > ta->len)
		ta->anchor = ta->len;

	focused = ui->focus == id;
	line_h = ngui_text_line_height(ui, ui->font_px, 1);
	if (line_h < 1)
		line_h = 16;
	view.x = r.x + 1;
	view.y = r.y + 1;
	view.w = r.w - 2;
	view.h = r.h - 2;
	if (view.w < 1)
		view.w = 1;
	if (view.h < 1)
		view.h = 1;
	avail = (view.w - 2 * TA_PAD_X - TA_SCROLL_RESERVE) << 6;
	if (avail < (8 << 6))
		avail = 8 << 6;

	ngui_fill_rect(ui, r, focused ? ui->theme.panel_alt : ui->theme.panel);
	ngui_fill_rect(ui, view, ui->theme.bg);
	ngui_cursor_rect(ui, view, CURSOR_TEXT);

	tc = ta_update_layout(ui, ta, avail, &m, &line, &column);
	ta->scroll.view_h = view.h;
	ta->scroll.content_h = m.rows * line_h + 2 * TA_PAD_Y;
	ngui_scroll_begin(ui, view, &ta->scroll);
	if (ngui_scroll_wheel(ui, view, &ta->scroll))
		ui->dirty = 1;

	if (ui->pressed && ngui_rect_contains(&view, ui->press_x,
					      ui->press_y)) {
		unsigned int pos = ta_pos_at_xy(ui, ta, avail, &view,
						ui->press_x, ui->press_y);
		unsigned int now = u_ticks_ms();
		int dbl = ta->last_click_ms &&
			  (unsigned int)(now - ta->last_click_ms) <= 500;

		ta->cursor = pos;
		if (dbl && pos < ta->len &&
		    ta_word_char((unsigned char)ta->text[pos])) {
			unsigned int a = pos, b = pos;

			while (a > 0 &&
			       ta_word_char((unsigned char)ta->text[a - 1]))
				a--;
			while (b < ta->len &&
			       ta_word_char((unsigned char)ta->text[b]))
				b++;
			ta->anchor = a;
			ta->cursor = b;
			ta->dragging = 0;
		} else {
			ta->anchor = pos;
			ta->dragging = 1;
		}
		ta->last_click_ms = now;
		ngui_set_focus(ui, id);
		ui->focus_claimed = 1;
		ui->last_blink = now;
		ui->caret_on = 1;
		focused = 1;
		caret_moved = 1;
	} else if (ui->pressed) {
		ta->dragging = 0;
	}

	if (ta->dragging && (ui->buttons & 1) && !ui->released) {
		ta->cursor = ta_pos_at_xy(ui, ta, avail, &view,
					  ui->mouse_x, ui->mouse_y);
		ngui_invalidate(ui);
		caret_moved = 1;
	}
	if (ui->released)
		ta->dragging = 0;

	if (ui->focus == id) {
		while ((k = ngui_key_peek(ui)) != 0) {
			int changed = 0;
			int handled = 1;

			if (k >= 0x20 && k <= 0x7E) {
				if (!ta->read_only)
					changed = ta_insert_char(ta, (char)k);
			} else if (k == '\n' || k == '\r') {
				if (!ta->read_only)
					changed = ta_insert_char(ta, '\n');
			} else if (k == '\t') {
				if (!ta->read_only)
					changed = ta_insert_char(ta, '\t');
			} else if (k == NGUI_KEY_BACKSPACE || k == 0x7F) {
				if (!ta->read_only) {
					if (ta_delete_selection(ta))
						changed = 1;
					else if (ta->cursor > 0)
						changed = ta_delete_range(
							ta, ta->cursor - 1,
							ta->cursor);
				}
			} else if (k == NGUI_KEY_DELETE) {
				if (!ta->read_only) {
					if (ta_delete_selection(ta))
						changed = 1;
					else if (ta->cursor < ta->len)
						changed = ta_delete_range(
							ta, ta->cursor,
							ta->cursor + 1);
				}
			} else if (k == NGUI_KEY_CTRL_BACKSPACE) {
				if (!ta->read_only) {
					if (ta_delete_selection(ta))
						changed = 1;
					else
						changed = ta_delete_range(
							ta,
							ta_word_prev(ta,
								     ta->cursor),
							ta->cursor);
				}
			} else if (k == NGUI_KEY_CTRL_DELETE) {
				if (!ta->read_only) {
					if (ta_delete_selection(ta)) {
						changed = 1;
					} else {
						unsigned int a = ta->cursor;
						unsigned int b =
							ta_word_delete_end(ta, a);

						if (b == a) {
							a = ta_word_prev(ta,
									 ta->cursor);
							b = ta->cursor;
						}
						changed = ta_delete_range(ta,
									  a, b);
					}
				}
			} else if (k == NGUI_KEY_LEFT) {
				if (ta->cursor > 0)
					ta->cursor--;
				ta->anchor = ta->cursor;
			} else if (k == NGUI_KEY_RIGHT) {
				if (ta->cursor < ta->len)
					ta->cursor++;
				ta->anchor = ta->cursor;
			} else if (k == NGUI_KEY_CTRL_LEFT) {
				ta->cursor = ta_word_prev(ta, ta->cursor);
				ta->anchor = ta->cursor;
			} else if (k == NGUI_KEY_CTRL_RIGHT) {
				ta->cursor = ta_word_next(ta, ta->cursor);
				ta->anchor = ta->cursor;
			} else if (k == NGUI_KEY_HOME) {
				ta->cursor = m.seg_start;
				ta->anchor = ta->cursor;
			} else if (k == NGUI_KEY_END) {
				ta->cursor = m.seg_end;
				ta->anchor = ta->cursor;
			} else if (k == NGUI_KEY_UP) {
				ta_move_vertical(ui, ta, avail, &m, &view, -1);
			} else if (k == NGUI_KEY_DOWN) {
				ta_move_vertical(ui, ta, avail, &m, &view, 1);
			} else if (k == NGUI_KEY_PAGE_UP) {
				int page = view.h / line_h - 1;

				if (page < 1)
					page = 1;
				ta_move_vertical(ui, ta, avail, &m, &view,
						 -page);
			} else if (k == NGUI_KEY_PAGE_DOWN) {
				int page = view.h / line_h - 1;

				if (page < 1)
					page = 1;
				ta_move_vertical(ui, ta, avail, &m, &view,
						 page);
			} else if (k == 0x01) {   /* Ctrl+A: select all */
				ta->anchor = 0;
				ta->cursor = ta->len;
				ta->dragging = 0;
			} else if (k == NGUI_KEY_ESC) {
				ui->focus = 0;
				result |= NGUI_TEXTAREA_CANCEL;
			} else {
				handled = 0;
			}
			if (!handled)
				break;
			ngui_key(ui);
			if (changed)
				result |= NGUI_TEXTAREA_CHANGED;
			if (k != NGUI_KEY_ESC) {
				caret_moved = 1;
				tc = ta_update_layout(ui, ta, avail, &m,
						      &line, &column);
			}
		}
	}

	/* The edit keys can change both the wrap and the caret row. */
	tc = ta_update_layout(ui, ta, avail, &m, &line, &column);
	ta->line = line;
	ta->column = column;
	ta->scroll.view_h = view.h;
	ta->scroll.content_h = m.rows * line_h + 2 * TA_PAD_Y;
	if (caret_moved)
		ngui_scroll_ensure_visible(&ta->scroll,
					   TA_PAD_Y + m.caret_row * line_h,
					   line_h);

	ta_sel_bounds(ta, &sel_a, &sel_b);
	if (tc) {
		ta_draw_cached(ui, ta, &view, line_h, tc, sel_a, sel_b);
		if (ui->focus == id && ui->caret_on) {
			int y = view.y + TA_PAD_Y + m.caret_row * line_h -
				ta->scroll.offset;

			if (y + line_h > view.y &&
			    y < view.y + view.h) {
				int cx = view.x + TA_PAD_X +
					 (m.caret_pen >> 6);

				if (cx < view.x)
					cx = view.x;
				if (cx >= view.x + view.w)
					cx = view.x + view.w - 1;
				ngui_fill_rect(ui,
					rect_make(cx, y, 1, line_h),
					ui->theme.accent);
			}
		}
	} else {
		unsigned int pos = 0;
		int row = 0;

		for (;;) {
			unsigned int le = ta_line_end(ta, pos);
			unsigned int s = pos;

			for (;;) {
				unsigned int e;
				int used = 0;
				int y;

				if (s >= le)
					e = le;
				else
					e = ta_seg_end(ui, ta, s, le, avail,
						       &used);
				y = view.y + TA_PAD_Y + row * line_h -
				    ta->scroll.offset;
				if (y + line_h > view.y &&
				    y < view.y + view.h)
					ta_draw_segment(ui, ta, s, e,
							view.x + TA_PAD_X, y,
							sel_a, sel_b);
				if (row == m.caret_row && ui->focus == id &&
				    ui->caret_on) {
					int cx = view.x + TA_PAD_X +
						 (m.caret_pen >> 6);

					if (cx < view.x)
						cx = view.x;
					if (cx >= view.x + view.w)
						cx = view.x + view.w - 1;
					ngui_fill_rect(ui,
						rect_make(cx, y, 1, line_h),
						ui->theme.accent);
				}
				row++;
				if (e >= le)
					break;
				s = e;
			}
			if (le >= ta->len)
				break;
			pos = le + 1;
		}
	}

	ngui_scroll_end(ui, view, &ta->scroll);
	ngui_frame(ui, r, ui->focus == id ? ui->theme.accent :
					ui->theme.border);
	if (ui->inside && ngui_rect_contains(&r, ui->mouse_x, ui->mouse_y)) {
		ui->hot = id;
		ngui_hot_rect(ui, r);
	}
	return result;
}
