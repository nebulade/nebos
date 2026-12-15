/* netmenu: the top-bar control center popover.
 *
 * A compact quick panel: battery/AC and clock summary, brightness and volume
 * sliders (each shown only when the hardware has it) and one tile per
 * Settings section.  Clicking a tile asks the WM to open
 * that section in the real Settings window (SYS_WM_OPEN_SETTINGS) and
 * dismisses the popover; the section editors themselves live in
 * /ramfs/bin/settings, not here. */

#include "ucmd_lib.h"
#include "ngui.h"

#define MENU_GAP 10
#define TILE_H   56
#define TILE_COLS 2
#define TILE_ROWS 3
#define TILE_COUNT (TILE_ROWS * TILE_COLS)
#define ACTION_H 26
#define ACTION_PAD 10
#define ACTION_GAP 8
#define SECTION_H 28
#define STATUS_MS 5000

/* The right-aligned row below the tiles holds two actions, not Settings
 * launchers. */
#define TILE_ACTION_REBOOT   1
#define TILE_ACTION_POWEROFF 2

static struct ngui ui;
static struct ngui_popover pop;
static struct ngui_slider brightness_slider;
static struct ngui_slider volume_slider;
static struct ngui_scroll main_scroll;

static struct sys_netinfo net;
static int net_present;
static struct sys_powerinfo powerinfo;
static int power_ok;
static struct sys_local_time now;
static int now_ok;
static int brightness = -1;
static int volume = -1;
static int cpufreq_mode = -1;
static unsigned int screen_w = 1024, screen_h = 768;
static char status[160];
static int status_error;
static unsigned int status_until;
static unsigned int last_status;
static int action_pid;
static unsigned int action_deadline;
static const char *action_fail = "Action failed";
/* Damage hints for the hover-only / slider-drag frames. */
static struct ngui_rect slider_dmg[2];
static unsigned int slider_dmg_n;
static int force_full_next;

static unsigned int s_len(const char *s)
{
	unsigned int n = 0;

	while (s && s[n])
		n++;
	return n;
}

static char *s_put(char *p, const char *s)
{
	while (s && *s)
		*p++ = *s++;
	*p = '\0';
	return p;
}

static char *put_dec(char *p, unsigned int v)
{
	char b[10];
	unsigned int n = 0;

	do {
		b[n++] = (char)('0' + v % 10);
		v /= 10;
	} while (v);
	while (n)
		*p++ = b[--n];
	return p;
}

static char *put_2(char *p, unsigned int v)
{
	*p++ = (char)('0' + (v / 10) % 10);
	*p++ = (char)('0' + v % 10);
	return p;
}

static char *put_ip(char *p, const unsigned char ip[4])
{
	p = put_dec(p, ip[0]);
	*p++ = '.';
	p = put_dec(p, ip[1]);
	*p++ = '.';
	p = put_dec(p, ip[2]);
	*p++ = '.';
	p = put_dec(p, ip[3]);
	return p;
}

static void format_time(char *b, const struct sys_datetime *dt)
{
	char *p = put_2(b, dt->hour);

	*p++ = ':';
	p = put_2(p, dt->minute);
	*p = '\0';
}

static void format_date(char *b, const struct sys_datetime *dt)
{
	char *p = put_dec(b, dt->year);

	*p++ = '-';
	p = put_2(p, dt->month);
	*p++ = '-';
	p = put_2(p, dt->day);
	*p = '\0';
}

static void set_status(const char *msg, int err)
{
	unsigned int i;

	for (i = 0; msg && msg[i] && i + 1 < sizeof(status); i++)
		status[i] = msg[i];
	status[i] = '\0';
	status_error = err;
	status_until = msg && msg[0] ? u_ticks_ms() + STATUS_MS : 0;
	force_full_next = 1;
	ngui_invalidate(&ui);
}

/* Reboot and shut down are privileged kernel commands.  Keep the popover
 * alive while the command runs: it is the parent, and closing the window
 * would kill the command before it can cut the power. */
static void run_power_action(int act)
{
	const char *cmd, *err, *msg;
	int pid;

	if (action_pid > 0 && u_alive((unsigned int)action_pid))
		return;
	if (act == TILE_ACTION_REBOOT) {
		cmd = "reboot";
		err = "Reboot failed";
		msg = "Rebooting...";
	} else {
		cmd = "poweroff";
		err = "Shut down failed";
		msg = "Shutting down...";
	}
	pid = u_spawn_kcmd(cmd, "", 0);
	if (pid < 0) {
		set_status(err, 1);
		return;
	}
	action_pid = pid;
	action_fail = err;
	action_deadline = u_ticks_ms() + 8000;
	set_status(msg, 0);
}

static const char *power_mode_name(int mode)
{
	switch (mode) {
	case SYS_CPUFREQ_MAX:
		return "Performance";
	case SYS_CPUFREQ_MIN:
		return "Power saver";
	case SYS_CPUFREQ_OFF:
		return "Off";
	case SYS_CPUFREQ_FIXED:
		return "Fixed";
	case SYS_CPUFREQ_AUTO:
		return "Balanced";
	default:
		return "Power and brightness";
	}
}

static void load_status(void)
{
	net_present = (u_net_info(&net) == 1 && net.present);
	power_ok = (u_power_info(&powerinfo, 0) == 0);
	now_ok = (u_tz_local(&now) == 0);
	brightness = u_backlight_get();
	{
		struct sys_audio_info ai;

		/* Only a real PCM device has a volume: the PC-speaker
		 * fallback is tone-only. */
		if (u_syscall2(SYS_AUDIO_CTL, SYS_AUDIO_INFO, (int)&ai) > 0 &&
		    (ai.caps & SYS_AUDIO_CAP_PCM16))
			volume = (int)ai.volume;
		else
			volume = -1;
	}
	cpufreq_mode = u_cpufreq_get();
}

/* Battery/AC on the left, wall clock on the right. */
static void draw_summary(struct ngui_rect r)
{
	char tbuf[16], dbuf[16], title[32];
	char *p;
	int batt = -1, charging = 0, discharging = 0, ac = -1;
	int tw;
	unsigned short dot;
	const char *sub_p = "";
	unsigned int i;

	if (power_ok) {
		ac = powerinfo.ac_online;
		for (i = 0; i < SYS_POWER_BATT_MAX; i++) {
			struct sys_battery *b = &powerinfo.battery[i];

			if (!b->present)
				continue;
			if (b->percent_valid)
				batt = (int)b->percent;
			charging = (int)b->charging;
			discharging = (int)b->discharging;
			break;
		}
	}

	if (batt >= 0) {
		p = s_put(title, "Battery ");
		p = put_dec(p, (unsigned int)batt);
		*p++ = '%';
		*p = '\0';
		if (charging)
			sub_p = "Charging";
		else if (discharging)
			sub_p = "On battery";
		else if (ac > 0)
			sub_p = "Plugged in";
		dot = batt <= 10 ? ui.theme.error :
		      batt <= 25 ? ui.theme.warning : ui.theme.success;
	} else if (power_ok && ac > 0) {
		s_put(title, "AC power");
		sub_p = "No battery";
		dot = ui.theme.success;
	} else if (power_ok) {
		s_put(title, "Desktop");
		sub_p = "No battery";
		dot = ui.theme.text_dim;
	} else {
		s_put(title, "Power");
		sub_p = "Unavailable";
		dot = ui.theme.warning;
	}

	ngui_fill_round_rect(&ui, r, NGUI_RADIUS, NGUI_RADIUS,
			     NGUI_RADIUS, NGUI_RADIUS, ui.theme.panel);
	ngui_fill_round_rect(&ui,
		(struct ngui_rect){ r.x + 14, r.y + 23, 10, 10 },
		5, 5, 5, 5, dot);
	ngui_text_px(&ui, r.x + 30, r.y + 8, title, s_len(title),
		     ui.theme.text, 14, 1, 0, 0);
	ngui_text_ellipsis_utf8(&ui,
		(struct ngui_rect){ r.x + 30, r.y + 30, r.w / 2 - 34, 18 },
		r.x + 30, r.y + 30, sub_p, ui.theme.text_dim);

	ngui_fill_rect(&ui,
		(struct ngui_rect){ r.x + r.w / 2, r.y + 10, 1, r.h - 20 },
		ui.theme.button);

	if (now_ok) {
		format_time(tbuf, &now.dt);
		format_date(dbuf, &now.dt);
	} else {
		s_put(tbuf, "--:--");
		s_put(dbuf, "No clock");
	}
	tw = (int)ngui_text_width_ui(&ui, tbuf);
	ngui_text_px(&ui, r.x + r.w - 14 - tw, r.y + 8, tbuf, s_len(tbuf),
		     ui.theme.text, 14, 1, 0, 0);
	tw = (int)ngui_text_width_ui(&ui, dbuf);
	ngui_text_px(&ui, r.x + r.w - 14 - tw, r.y + 30, dbuf, s_len(dbuf),
		     ui.theme.text_dim, 14, 0, 0, 0);
}

static void draw_brightness(struct ngui_rect r)
{
	struct ngui_rect slider = { r.x + 14, r.y + 26, r.w - 28, 16 };
	char b[8], *p;
	int v = brightness;
	int tw;

	ngui_fill_round_rect(&ui, r, NGUI_RADIUS, NGUI_RADIUS,
			     NGUI_RADIUS, NGUI_RADIUS, ui.theme.panel);
	ngui_text_px(&ui, r.x + 14, r.y + 6, "Brightness", 10,
		     ui.theme.text, 14, 1, 0, 0);
	p = put_dec(b, (unsigned int)(v < 0 ? 0 : v));
	*p++ = '%';
	*p = '\0';
	tw = (int)ngui_text_width_ui(&ui, b);
	ngui_text_px(&ui, r.x + r.w - 14 - tw, r.y + 6, b, s_len(b),
		     ui.theme.text_dim, 14, 0, 0, 0);
	if (ngui_slider(&ui, 11, &brightness_slider, slider, &v, 5, 100)) {
		int got = u_backlight_set(v);

		brightness = got >= 0 ? got : v;
		if (slider_dmg_n < 2)
			slider_dmg[slider_dmg_n++] = r;
	}
}

static void draw_volume(struct ngui_rect r)
{
	struct ngui_rect slider = { r.x + 14, r.y + 26, r.w - 28, 16 };
	char b[8], *p;
	int v = volume;
	int tw;

	ngui_fill_round_rect(&ui, r, NGUI_RADIUS, NGUI_RADIUS,
			     NGUI_RADIUS, NGUI_RADIUS, ui.theme.panel);
	ngui_text_px(&ui, r.x + 14, r.y + 6, "Volume", 6,
		     ui.theme.text, 14, 1, 0, 0);
	p = put_dec(b, (unsigned int)(v < 0 ? 0 : v));
	*p++ = '%';
	*p = '\0';
	tw = (int)ngui_text_width_ui(&ui, b);
	ngui_text_px(&ui, r.x + r.w - 14 - tw, r.y + 6, b, s_len(b),
		     ui.theme.text_dim, 14, 0, 0, 0);
	if (ngui_slider(&ui, 12, &volume_slider, slider, &v, 0, 100)) {
		int got = u_syscall3(SYS_AUDIO_CTL, SYS_AUDIO_VOLUME, v, 0);

		volume = got >= 0 ? got : v;
		if (slider_dmg_n < 2)
			slider_dmg[slider_dmg_n++] = r;
	}
}

static int tile_grid_height(void)
{
	return (TILE_H * TILE_ROWS) + MENU_GAP * (TILE_ROWS - 1);
}

static void draw_tiles(struct ngui_rect area, int *yy)
{
	static const int secs[TILE_COUNT] = {
		WM_SETTINGS_NETWORK, WM_SETTINGS_POWER, WM_SETTINGS_DATETIME,
		WM_SETTINGS_APPEARANCE, WM_SETTINGS_WINDOWS, WM_SETTINGS_ABOUT
	};
	char titles[TILE_COUNT][18], subs[TILE_COUNT][48];
	int i, row = 0, colw = (area.w - MENU_GAP) / 2;
	int y = *yy;

	s_put(titles[0], "Network");
	if (net_present && (net.ip[0] || net.ip[1] || net.ip[2] || net.ip[3])) {
		char *p = put_ip(subs[0], net.ip);

		*p = '\0';
	} else if (net_present) {
		s_put(subs[0], "No IP");
	} else {
		s_put(subs[0], "Offline");
	}

	s_put(titles[1], "Power");
	s_put(subs[1], power_mode_name(cpufreq_mode));

	s_put(titles[2], "Date & Time");
	if (now_ok) {
		format_time(subs[2], &now.dt);
		s_put(subs[2] + s_len(subs[2]), " ");
		s_put(subs[2] + s_len(subs[2]), now.abbrev);
	} else {
		s_put(subs[2], "Set clock");
	}

	s_put(titles[3], "Appearance");
	s_put(subs[3], "Wallpaper and colour");

	s_put(titles[4], "Windows");
	s_put(subs[4], "Shadows and snapping");

	s_put(titles[5], "About");
	s_put(subs[5], "System information");

	for (i = 0; i < TILE_COUNT; i++) {
		int col = i & 1;
		int w = col == 0 ? colw : (area.w - colw - MENU_GAP);
		struct ngui_rect r = {
			area.x + col * (colw + MENU_GAP),
			y,
			w,
			TILE_H
		};

		if (r.y + r.h > area.y && r.y < area.y + area.h &&
		    ngui_tile(&ui, 100 + i, r, titles[i], subs[i], 0)) {
			if (u_open_settings(secs[i]) != 0)
				set_status("Cannot open Settings", 1);
			else {
				u_win_close();
				u_exit(0);
			}
		}
		if (col == 1 || i + 1 >= TILE_COUNT) {
			y += TILE_H;
			row++;
			if (row < TILE_ROWS)
				y += MENU_GAP;
		}
	}
	*yy = y;
}

/* A text-only action: the hit area is just the label plus padding, there is
 * no background until the pointer or a press makes it hot. */
static int action_button(unsigned int id, struct ngui_rect r, const char *label)
{
	int hot = ui.inside && ngui_rect_contains(&r, ui.mouse_x, ui.mouse_y);
	int press_hot = ui.pressed &&
		ngui_rect_contains(&r, ui.press_x, ui.press_y);
	int release_hot = ui.released &&
		ngui_rect_contains(&r, ui.release_x, ui.release_y);
	int fired = 0;
	int tw, tx, ty;

	if (press_hot)
		ui.active = id;
	if (ui.pressed && ui.released && press_hot && release_hot)
		fired = 1;
	if (ui.released && ui.active == id) {
		if (release_hot)
			fired = 1;
		ui.active = 0;
	}
	if (hot || ui.active == id)
		ngui_fill_round_rect(&ui, r, NGUI_RADIUS, NGUI_RADIUS,
				     NGUI_RADIUS, NGUI_RADIUS,
				     ui.active == id ? ui.theme.button_down :
						       ui.theme.button_hot);
	tw = (int)ngui_text_width_ui(&ui, label);
	tx = r.x + (r.w - tw) / 2;
	ty = r.y + (r.h - 16) / 2;
	if (ty < r.y)
		ty = r.y;
	ngui_text_px(&ui, tx, ty, label, s_len(label), ui.theme.text,
		     14, 0, 0, 0);
	if (hot) {
		ui.hot = id;
		ngui_hot_rect(&ui, r);
	}
	return fired;
}

static void draw_actions(struct ngui_rect r)
{
	static const char *const labels[2] = { "Reboot", "Shut down" };
	static const int ids[2] = { 200, 201 };
	static const int acts[2] = {
		TILE_ACTION_REBOOT, TILE_ACTION_POWEROFF
	};
	int i, x = r.x + r.w;

	if (r.h <= 0)
		return;
	for (i = 1; i >= 0; i--) {
		int w = (int)ngui_text_width_ui(&ui, labels[i]) + 2 * ACTION_PAD;
		struct ngui_rect b = { x - w, r.y, w, r.h };

		if (action_button((unsigned int)ids[i], b, labels[i]))
			run_power_action(acts[i]);
		x -= w + ACTION_GAP;
	}
}

static void draw(void)
{
	struct ngui_rect body;
	struct ngui_rect card, bright, actions, area;
	int content_h, y;

	ngui_popover_begin(&ui, &pop);
	body = pop.body;

	card = ngui_cut_top(&body, 56);
	draw_summary(card);
	body.y += MENU_GAP;
	body.h -= MENU_GAP;

	if (brightness >= 0) {
		bright = ngui_cut_top(&body, 52);
		draw_brightness(bright);
		body.y += MENU_GAP;
		body.h -= MENU_GAP;
	}
	if (volume >= 0) {
		bright = ngui_cut_top(&body, 52);
		draw_volume(bright);
		body.y += MENU_GAP;
		body.h -= MENU_GAP;
	}

	/* The action row stays pinned above the status footer; the tiles
	 * scroll in the space that is left. */
	actions = ngui_cut_bottom(&body, ACTION_H + MENU_GAP);
	if (actions.h > MENU_GAP) {
		actions.y += MENU_GAP;
		actions.h -= MENU_GAP;
	}

	content_h = SECTION_H + tile_grid_height();
	main_scroll.content_h = content_h;
	area = body;
	ngui_scroll_begin(&ui, area, &main_scroll);
	ngui_scroll_wheel(&ui, area, &main_scroll);
	ngui_scroll_keys(&ui, &main_scroll);
	y = area.y - main_scroll.offset;
	ngui_text_px(&ui, area.x, y + (SECTION_H - 17) / 2,
		     "Quick settings", s_len("Quick settings"),
		     ui.theme.text_dim, 14, 1, 0, 0);
	y += SECTION_H;
	draw_tiles(area, &y);
	ngui_scroll_end(&ui, area, &main_scroll);
	draw_actions(actions);

	if (status[0] && status_until &&
	    (int)(u_ticks_ms() - status_until) < 0)
		ngui_popover_footer(&ui, &pop, status,
				    status_error ? ui.theme.error :
						   ui.theme.success);
}

static int desired_height(void)
{
	int h;

	h = 12 + 56 + MENU_GAP;
	if (brightness >= 0)
		h += 52 + MENU_GAP;
	if (volume >= 0)
		h += 52 + MENU_GAP;
	h += SECTION_H + tile_grid_height() + MENU_GAP + ACTION_H + 10 + 34;
	if (h > (int)screen_h - 38)
		h = (int)screen_h - 38;
	if (h < 220)
		h = 220;
	return h;
}

static int panel_width(void)
{
	int w = 420;

	if (w > (int)screen_w - 8)
		w = (int)screen_w - 8;
	if (w < 340)
		w = 340;
	return w;
}

void _start(const char *arg)
{
	struct win_info wi;
	int w, h;

	(void)arg;
	u_screen_size(&screen_w, &screen_h);
	load_status();
	w = panel_width();
	h = desired_height();
	if (u_win_create_popover((unsigned int)w, (unsigned int)h,
				 "Control Center", &wi) != 0 &&
	    u_win_create_popover((unsigned int)(w > 400 ? 400 : w),
				 (unsigned int)(h > 480 ? 480 : h),
				 "Control Center", &wi) != 0 &&
	    u_win_create_popover(340, 380, "Control Center", &wi) != 0) {
		u_exit(1);
	}
	ngui_init(&ui, (unsigned short *)wi.fb, (int)wi.width, (int)wi.height);
	ngui_font_attach(&ui);

	for (;;) {
		static int first_frame = 1;
		unsigned int now_ms = u_ticks_ms();
		int full = force_full_next;

		force_full_next = 0;
		if (now_ms - last_status >= 1000) {
			last_status = now_ms;
			load_status();
			ngui_invalidate(&ui);
			full = 1;
		}
		if (status_until && (int)(now_ms - status_until) >= 0) {
			status[0] = '\0';
			status_until = 0;
			ngui_invalidate(&ui);
			full = 1;
		}
		if (action_pid > 0 &&
		    (!u_alive((unsigned int)action_pid) ||
		     (int)(now_ms - action_deadline) >= 0)) {
			action_pid = 0;
			set_status(action_fail, 1);
			full = 1;
		}
		if (ngui_begin(&ui)) {
			struct ngui_rect old_hot = ui.hot_painted;
			int old_hot_valid = ui.hot_painted_valid;

			slider_dmg_n = 0;
			draw();
			if (!full && !ui.frame_full &&
			    !(ui.pressed || ui.released || ui.right_pressed ||
			      ui.right_released || ui.clicked) &&
			    (ui.frame_motion_only || slider_dmg_n)) {
				unsigned int di;

				if (old_hot_valid)
					ngui_damage_rect(&ui, old_hot);
				if (ui.hot_region_valid)
					ngui_damage_rect(&ui, ui.hot_region);
				for (di = 0; di < slider_dmg_n; di++)
					ngui_damage_rect(&ui, slider_dmg[di]);
			}
			ngui_end(&ui);
			if (first_frame) {
				first_frame = 0;
				ngui_invalidate(&ui);
			}
		}
		if (ngui_key_peek(&ui) == NGUI_KEY_ESC) {
			ngui_key(&ui);
			break;
		}
		u_sleep_ms(25);
	}
	ngui_font_detach(&ui);
	u_win_close();
	u_exit(0);
}
