/* starship: a small fake-3D wireframe space shooter flown with the analog
 * SideWinder Standard on the CT4170 gameport.
 *
 * Camera = ship at (ship_x, ship_y), looking down +Z.  Stars, asteroid and
 * drone wireframes are projected by a simple perspective divide; steer X/Y
 * moves the camera (objects slide the other way on screen), throttle sets
 * forward speed, trigger fires a hitscan laser at the centre reticle and the
 * thumb button raises a rechargeable shield.  Keyboard arrows / W,S / Space
 * / B are a fallback when no joystick pulses are present. */

#include "ucmd_lib.h"
#include "ngui.h"

#define GAME_W          540
#define GAME_H          340
#define FOCAL           320
#define STARS           72
#define MAX_OBJ         12
#define MAX_EBOLT       10
#define MAX_BOOM        8

#define JOY_SPAN_US     450
#define JOY_THR_MIN_US  24
#define JOY_THR_MAX_US  1100
#define CAL_MS          500
#define FX_FRAMES       8192
#define FX_BYTES        (FX_FRAMES * 4)

#define TYPE_DRONE      0
#define TYPE_ASTEROID   1

#define C_SPACE         NGUI_RGB(3, 6, 16)
#define C_STAR_FAR      NGUI_RGB(70, 88, 125)
#define C_STAR_MID      NGUI_RGB(150, 170, 205)
#define C_STAR_NEAR     NGUI_RGB(240, 248, 255)
#define C_HUD_BG        NGUI_RGB(8, 13, 28)
#define C_HUD_LINE      NGUI_RGB(36, 72, 112)
#define C_HUD_TEXT      NGUI_RGB(200, 215, 240)
#define C_HUD_DIM       NGUI_RGB(115, 136, 168)
#define C_CYAN          NGUI_RGB(80, 220, 255)
#define C_GREEN         NGUI_RGB(90, 235, 140)
#define C_YELLOW        NGUI_RGB(255, 220, 90)
#define C_RED           NGUI_RGB(255, 90, 85)
#define C_ORANGE        NGUI_RGB(255, 150, 60)
#define C_ROCK          NGUI_RGB(170, 150, 128)
#define C_ROCK_DIM      NGUI_RGB(96, 84, 72)
#define C_SHIELD        NGUI_RGB(70, 190, 255)
#define C_HULL          NGUI_RGB(90, 235, 140)
#define C_THR           NGUI_RGB(255, 190, 70)
#define C_PANEL         NGUI_RGB(12, 18, 38)
#define C_PANEL_EDGE    NGUI_RGB(70, 110, 165)

struct star {
	int x, y, z;
};

struct object {
	int active;
	int type;
	int x, y, z;
	int size;
	int hp;
	int phase;
	int fire_cd;
};

struct ebolt {
	int active;
	int x, y, z;
	int vx, vy, vz;
	int life;
};

struct boom {
	int active;
	int x, y, z;
	unsigned int end;
};

static struct star stars[STARS];
static struct object objs[MAX_OBJ];
static struct ebolt ebolts[MAX_EBOLT];
static struct boom booms[MAX_BOOM];

static int ship_x, ship_y;
static int throttle, throttle_target;
static int score, hull, shield, sector;
static unsigned int sector_ms, spawn_cd, fire_cd, beam_until;
static unsigned int rng_state;
static int game_over, quit;
static int shield_active;

static int joy_active;
static int joy_calibrated;
static int calibrating;
static unsigned int cal_start;
static int cal_sum_x, cal_sum_y, cal_n;
static int center_x, center_y;
static int nx, ny, joy_thr, joy_buttons;
static int kbd_fire, kbd_shield;
static unsigned int last_ms;

static short fx_fire[FX_FRAMES * 2];
static short fx_boom[FX_FRAMES * 2];
static int audio_open;
static int audio_disabled;
static unsigned int audio_retry_at;
static unsigned int audio_rate;

/* ---- small helpers ---- */

static unsigned int rng_next(void)
{
	unsigned int x = rng_state;

	x ^= x << 13;
	x ^= x >> 17;
	x ^= x << 5;
	rng_state = x ? x : 0x9E3779B9u;
	return rng_state & 0x7FFFFFFFu;
}

static int clamp_int(int v, int lo, int hi)
{
	if (v < lo)
		return lo;
	if (v > hi)
		return hi;
	return v;
}

static int app_str(char *dst, int n, const char *s)
{
	while (*s && n < 63)
		dst[n++] = *s++;
	return n;
}

static int app_uint(char *dst, int n, unsigned int v, int digits)
{
	char tmp[12];
	int len = 0;

	if (!v)
		tmp[len++] = '0';
	while (v) {
		tmp[len++] = (char)('0' + v % 10u);
		v /= 10u;
	}
	while (len < digits && len < (int)sizeof(tmp))
		tmp[len++] = '0';
	while (len && n < 63)
		dst[n++] = tmp[--len];
	return n;
}

static void put_px(unsigned short *fb, int w, int h, int x, int y,
		   unsigned short c)
{
	if ((unsigned int)x < (unsigned int)w &&
	    (unsigned int)y < (unsigned int)h)
		fb[(unsigned int)y * (unsigned int)w + (unsigned int)x] = c;
}

/* Fast clipped line straight into the canvas (ngui_line clips every pixel
 * through the clip stack; the game has no clip regions). */
static void gline(unsigned short *fb, int w, int h,
		  int x0, int y0, int x1, int y1, unsigned short c)
{
	int dx = x1 - x0;
	int dy = y1 - y0;
	int sx = dx < 0 ? -1 : 1;
	int sy = dy < 0 ? -1 : 1;
	int err;

	if (dx < 0)
		dx = -dx;
	if (dy < 0)
		dy = -dy;
	dy = -dy;
	err = dx + dy;
	for (;;) {
		put_px(fb, w, h, x0, y0, c);
		if (x0 == x1 && y0 == y1)
			break;
		{
			int e2 = err * 2;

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
}

/* ---- game state ---- */

static void clear_world(void)
{
	int i;

	for (i = 0; i < MAX_OBJ; i++)
		objs[i].active = 0;
	for (i = 0; i < MAX_EBOLT; i++)
		ebolts[i].active = 0;
	for (i = 0; i < MAX_BOOM; i++)
		booms[i].active = 0;
	spawn_cd = 700;
	fire_cd = 0;
	beam_until = 0;
}

static void init_stars(void)
{
	unsigned int i;

	for (i = 0; i < STARS; i++) {
		stars[i].x = (int)(rng_next() % 4001u) - 2000;
		stars[i].y = (int)(rng_next() % 2801u) - 1400;
		stars[i].z = 120 + (int)(rng_next() % 2900u);
	}
}

static void reset_game(void)
{
	ship_x = ship_y = 0;
	throttle_target = 55;
	throttle = throttle_target;
	score = 0;
	hull = 100;
	shield = 100;
	sector = 1;
	sector_ms = 0;
	game_over = 0;
	shield_active = 0;
	kbd_fire = 0;
	kbd_shield = 0;
	rng_state = (u_ticks_ms() * 2654435761u) ^ 0xA53C9E17u;
	if (!rng_state)
		rng_state = 0x6D2B79F5u;
	clear_world();
	init_stars();
}

static void start_calibration(unsigned int now)
{
	calibrating = 1;
	joy_calibrated = 0;
	cal_start = now;
	cal_sum_x = cal_sum_y = cal_n = 0;
}

static void calibrate_axis(struct sys_joystick *js, unsigned int now)
{
	if (!calibrating)
		return;
	cal_sum_x += (int)js->x_us;
	cal_sum_y += (int)js->y_us;
	cal_n++;
	if (now - cal_start >= CAL_MS && cal_n > 0) {
		center_x = cal_sum_x / cal_n;
		center_y = cal_sum_y / cal_n;
		calibrating = 0;
		joy_calibrated = 1;
		if (js->axes & 8u) {
			int t = ((int)js->throttle_us - JOY_THR_MIN_US) * 100 /
				(JOY_THR_MAX_US - JOY_THR_MIN_US);

			throttle_target = clamp_int(t, 0, 100);
			throttle = throttle_target;
		}
	}
}

static void read_joystick(unsigned int now)
{
	struct sys_joystick js;

	if (u_joystick(&js) <= 0 || (js.axes & 3u) != 3u) {
		if (joy_active) {
			joy_active = 0;
			joy_calibrated = 0;
			calibrating = 0;
		}
		nx = ny = joy_thr = 0;
		joy_buttons = 0;
		return;
	}
	joy_active = 1;
	joy_buttons = (int)js.buttons;
	if (!joy_calibrated && !calibrating)
		start_calibration(now);
	if (calibrating) {
		calibrate_axis(&js, now);
		nx = ny = 0;
		return;
	}
	if (!joy_calibrated)
		return;
	/* Longer pulse = right / up (inverted from the raw SideWinder
	 * direction, which felt backwards in a cockpit). */
	nx = (((int)js.x_us - center_x) * 100) / JOY_SPAN_US;
	ny = (((int)js.y_us - center_y) * 100) / JOY_SPAN_US;
	nx = clamp_int(nx, -100, 100);
	ny = clamp_int(ny, -100, 100);
	if (js.axes & 8u) {
		int t = ((int)js.throttle_us - JOY_THR_MIN_US) * 100 /
			(JOY_THR_MAX_US - JOY_THR_MIN_US);

		joy_thr = clamp_int(t, 0, 100);
		throttle_target = joy_thr;
	}
}

static int aim_tolerance(int size, int z)
{
	int r = (size * FOCAL) / z;

	return clamp_int(12 + r / 2, 14, 64);
}

static int aimed_object(void)
{
	int i, best = -1, bestz = 0x7FFFFFFF;

	for (i = 0; i < MAX_OBJ; i++) {
		struct object *o = &objs[i];
		int dx, dy, tol;

		if (!o->active || o->z <= 40)
			continue;
		dx = ((o->x - ship_x) * FOCAL) / o->z;
		dy = (-(o->y - ship_y) * FOCAL) / o->z;
		tol = aim_tolerance(o->size, o->z);
		if (dx * dx + dy * dy <= tol * tol && o->z < bestz) {
			bestz = o->z;
			best = i;
		}
	}
	return best;
}

static void add_boom(int x, int y, int z, unsigned int now)
{
	int i;

	for (i = 0; i < MAX_BOOM; i++) {
		if (!booms[i].active) {
			booms[i].active = 1;
			booms[i].x = x;
			booms[i].y = y;
			booms[i].z = z;
			booms[i].end = now + 280;
			return;
		}
	}
}

static void spawn_object(unsigned int now)
{
	int i, slot = -1;

	for (i = 0; i < MAX_OBJ; i++) {
		if (!objs[i].active) {
			slot = i;
			break;
		}
	}
	if (slot < 0)
		return;
	{
		struct object *o = &objs[slot];
		int drone = (int)(rng_next() % 100u) < (28 + sector * 5);

		o->active = 1;
		o->type = drone ? TYPE_DRONE : TYPE_ASTEROID;
		o->x = ship_x + (int)(rng_next() % 1401u) - 700;
		o->y = ship_y + (int)(rng_next() % 901u) - 450;
		o->z = 2200 + (int)(rng_next() % 900u);
		if (drone) {
			o->size = 52;
			o->hp = 1;
			o->fire_cd = 700 + (int)(rng_next() % 1300u);
		} else {
			o->size = 55 + (int)(rng_next() % 45u);
			o->hp = o->size > 86 ? 2 : 1;
			o->fire_cd = 0;
		}
		o->phase = (int)(rng_next() & 3u);
		(void)now;
	}
}

static void build_sfx(unsigned int rate)
{
	unsigned int i, active, phase = 0;
	unsigned int noise = 0xC0FFEE11u;
	int lp = 0;

	/* Descending triangle chirp: pew. */
	active = rate * 10u / 100u;
	if (active > FX_FRAMES - 32)
		active = FX_FRAMES - 32;
	if (!active)
		active = 1;
	for (i = 0; i < FX_FRAMES; i++) {
		int sample = 0;

		if (i < active) {
			unsigned int t = i * 1000u / active;
			unsigned int f = 1900u - (t * 1500u) / 1000u;
			unsigned int p;
			int tri, rem, env;

			phase += (f << 16) / rate;
			p = (phase >> 16) & 0xFFFFu;
			tri = (int)((p < 0x8000u ? p : 0xFFFFu - p) * 2u) - 32768;
			rem = (int)(active - i);
			env = rem * 14000 / (int)active;
			env = (env * env) / 14000;
			sample = (tri * env) / 32768;
		}
		fx_fire[i * 2] = (short)sample;
		fx_fire[i * 2 + 1] = (short)sample;
	}

	/* Filtered noise burst for a hit/explosion. */
	active = rate * 22u / 100u;
	if (active > FX_FRAMES - 16)
		active = FX_FRAMES - 16;
	if (!active)
		active = 1;
	for (i = 0; i < FX_FRAMES; i++) {
		int sample = 0;

		if (i < active) {
			int white, rem, env;

			noise ^= noise << 13;
			noise ^= noise >> 17;
			noise ^= noise << 5;
			white = (int)(noise >> 16) - 32768;
			lp += (white - lp) >> 3;
			rem = (int)(active - i);
			env = rem * 13000 / (int)active;
			env = (env * env) / 13000;
			sample = (lp * env) / 32768 + (white * env) / 131072;
		}
		fx_boom[i * 2] = (short)sample;
		fx_boom[i * 2 + 1] = (short)sample;
	}
}

static int audio_try_open(unsigned int now)
{
	int got;

	if (audio_open)
		return 1;
	if (audio_disabled)
		return 0;
	if (audio_retry_at && (int)(now - audio_retry_at) < 0)
		return 0;
	got = u_syscall3(SYS_AUDIO_CTL, SYS_AUDIO_OPEN, 44100, 0);
	if (got > 0) {
		audio_open = 1;
		audio_rate = (unsigned int)got;
		build_sfx(audio_rate);
		return 1;
	}
	if (got == SYS_ENODEV || got == SYS_EINVAL)
		audio_disabled = 1;
	else
		audio_retry_at = now + 700u;
	return 0;
}

static void play_sfx(short *fx, unsigned int now)
{
	struct sys_audio_info info;

	if (!audio_try_open(now))
		return;
	if (u_syscall2(SYS_AUDIO_CTL, SYS_AUDIO_INFO, (int)&info) <= 0)
		return;
	/* Never block the game loop on the PCM ring: skip the effect if
	 * there is not room for the whole block. */
	if (info.queued + FX_BYTES + 4096u > info.ring)
		return;
	(void)u_syscall3(SYS_AUDIO_WRITE, (int)fx, FX_BYTES, 0);
}

static void fire_laser(unsigned int now)
{
	int t = aimed_object();

	beam_until = now + 110;
	fire_cd = now + 175;
	play_sfx(fx_fire, now);
	if (t < 0)
		return;
	{
		struct object *o = &objs[t];

		o->hp--;
		if (o->hp <= 0) {
			add_boom(o->x, o->y, o->z, now);
			score += o->type == TYPE_DRONE ? 100 : 50;
			o->active = 0;
			play_sfx(fx_boom, now);
		} else {
			o->size -= 6;
		}
	}
}

static void update_stars(int adv)
{
	int i;

	for (i = 0; i < STARS; i++) {
		struct star *s = &stars[i];

		s->z -= adv;
		if (s->z < 55) {
			s->z += 2950;
			s->x = ship_x + (int)(rng_next() % 4401u) - 2200;
			s->y = ship_y + (int)(rng_next() % 3201u) - 1600;
		}
		while (s->x < ship_x - 2300)
			s->x += 4600;
		while (s->x > ship_x + 2300)
			s->x -= 4600;
		while (s->y < ship_y - 1700)
			s->y += 3400;
		while (s->y > ship_y + 1700)
			s->y -= 3400;
	}
}

static void update_game(unsigned int now, unsigned int dt)
{
	int adv, speed, i, j;
	int shield_want;
	int fire_want = kbd_fire;

	kbd_fire = 0;
	if (calibrating || game_over)
		return;
	if (joy_active && joy_calibrated) {
		ship_x += (nx * (int)dt * 9) / 1000;
		ship_y += (ny * (int)dt * 9) / 1000;
	} else {
		/* Keyboard throttle nudges from W/S were applied in the key loop;
		 * the smoothing below still follows throttle_target. */
	}
	ship_x = clamp_int(ship_x, -520, 520);
	ship_y = clamp_int(ship_y, -340, 340);
	if (!joy_active) {
		throttle = (throttle * 3 + throttle_target) / 4;
		if (throttle == throttle_target - 1)
			throttle = throttle_target;
		shield_want = kbd_shield;
	} else {
		throttle = (throttle * 3 + throttle_target) / 4;
		shield_want = (joy_buttons & 2) != 0;
		if (joy_buttons & 1)
			fire_want = 1;
	}
	if (shield_want && shield > 0) {
		shield_active = 1;
		shield -= (int)(dt * 30u) / 1000;
		if (shield < 0)
			shield = 0;
		if (shield == 0)
			shield_active = 0;
	} else {
		shield_active = 0;
		shield += (int)(dt * 12u) / 1000;
		if (shield > 100)
			shield = 100;
	}
	speed = 260 + throttle * 8;
	adv = (speed * (int)dt) / 1000;
	if (adv < 1)
		adv = 1;
	update_stars(adv);

	if (fire_want && now >= fire_cd)
		fire_laser(now);

	sector_ms += dt;
	if (sector_ms >= 22000u) {
		sector_ms = 0;
		sector++;
	}
	if (spawn_cd > dt)
		spawn_cd -= dt;
	else {
		spawn_object(now);
		spawn_cd = 1050u - (unsigned int)sector * 75u;
		if (spawn_cd < 360u)
			spawn_cd = 360u;
		spawn_cd += rng_next() % 350u;
	}

	for (i = 0; i < MAX_OBJ; i++) {
		struct object *o = &objs[i];

		if (!o->active)
			continue;
		o->z -= adv;
		if (o->type == TYPE_DRONE && o->z > 320 && o->z < 1900) {
			if (o->fire_cd > (int)dt)
				o->fire_cd -= (int)dt;
			else {
				for (j = 0; j < MAX_EBOLT; j++) {
					struct ebolt *b = &ebolts[j];

					if (b->active)
						continue;
					b->active = 1;
					b->x = o->x;
					b->y = o->y;
					b->z = o->z;
					b->vx = ((ship_x - o->x) * 720) / o->z;
					b->vy = ((ship_y - o->y) * 720) / o->z;
					b->vz = -720;
					b->life = 4000;
					o->fire_cd = 1500 - sector * 70;
					if (o->fire_cd < 650)
						o->fire_cd = 650;
					o->fire_cd += (int)(rng_next() % 700u);
					break;
				}
				if (j >= MAX_EBOLT)
					o->fire_cd = 120;
			}
		}
		if (o->z < 150) {
			int dx = o->x - ship_x;
			int dy = o->y - ship_y;
			int hit = dx < 0 ? -dx : dx;
			int hity = dy < 0 ? -dy : dy;
			int lim = o->size / 2 + 22;

			if (hit < lim && hity < lim && o->z > 10) {
				if (shield_active) {
					shield -= 16;
					if (shield < 0)
						shield = 0;
				} else {
					hull -= o->type == TYPE_DRONE ? 18 : 22;
					if (hull <= 0) {
						hull = 0;
						game_over = 1;
					}
				}
				add_boom(o->x, o->y, o->z, now);
				o->active = 0;
				continue;
			}
		}
		if (o->z < 45)
			o->active = 0;
	}

	for (i = 0; i < MAX_EBOLT; i++) {
		struct ebolt *b = &ebolts[i];

		if (!b->active)
			continue;
		b->x += (b->vx * (int)dt) / 1000;
		b->y += (b->vy * (int)dt) / 1000;
		b->z += (b->vz * (int)dt) / 1000;
		if (b->life > (int)dt)
			b->life -= (int)dt;
		else
			b->life = 0;
		if (b->z < 150) {
			int dx = b->x - ship_x;
			int dy = b->y - ship_y;

			if (dx < 0)
				dx = -dx;
			if (dy < 0)
				dy = -dy;
			if (dx < 38 && dy < 38 && b->z > 5) {
				if (shield_active) {
					shield -= 8;
					if (shield < 0)
						shield = 0;
				} else {
					hull -= 9;
					if (hull <= 0) {
						hull = 0;
						game_over = 1;
					}
				}
				add_boom(b->x, b->y, b->z, now);
				b->active = 0;
				continue;
			}
		}
		if (b->z < 25 || b->life <= 0)
			b->active = 0;
	}

	for (i = 0; i < MAX_BOOM; i++) {
		if (booms[i].active && (int)(now - booms[i].end) >= 0)
			booms[i].active = 0;
	}
}

/* ---- drawing ---- */

static void draw_asteroid(unsigned short *fb, int w, int h,
			  int ox, int oy, int r, unsigned short c)
{
	static const signed char px[8] = { 96, 42, -48, -92, -100, -55, 25, 88 };
	static const signed char py[8] = { -18, 64, 92, 42, -42, -88, -98, -72 };
	int i;

	for (i = 0; i < 8; i++) {
		int j = (i + 1) & 7;
		int x0 = ox + (px[i] * r) / 100;
		int y0 = oy + (py[i] * r) / 100;
		int x1 = ox + (px[j] * r) / 100;
		int y1 = oy + (py[j] * r) / 100;

		gline(fb, w, h, x0, y0, x1, y1, c);
	}
	gline(fb, w, h, ox - r / 2, oy + r / 5, ox + r / 3, oy - r / 5,
	      C_ROCK_DIM);
	gline(fb, w, h, ox + r / 3, oy - r / 5, ox + r / 2, oy + r / 3,
	      C_ROCK_DIM);
}

static void draw_drone(unsigned short *fb, int w, int h,
		       int ox, int oy, int r, unsigned short c)
{
	gline(fb, w, h, ox, oy - r, ox + r, oy + r / 2, c);
	gline(fb, w, h, ox + r, oy + r / 2, ox, oy + r / 3, c);
	gline(fb, w, h, ox, oy + r / 3, ox - r, oy + r / 2, c);
	gline(fb, w, h, ox - r, oy + r / 2, ox, oy - r, c);
	gline(fb, w, h, ox - r / 2, oy + r / 8, ox + r / 2, oy + r / 8,
	      C_ORANGE);
}

static void draw_scene(struct ngui *ui, unsigned int now)
{
	unsigned short *fb = ui->px;
	int w = ui->w, h = ui->h;
	int cx = w / 2, cy = h / 2;
	int i;
	int aim = game_over ? -1 : aimed_object();

	ngui_fill_rect(ui, (struct ngui_rect){ 0, 0, w, h }, C_SPACE);

	/* Starfield: perspective points, brightness by depth. */
	for (i = 0; i < STARS; i++) {
		struct star *s = &stars[i];
		int sx, sy, size;
		unsigned short c;

		if (s->z < 40)
			continue;
		sx = cx + ((s->x - ship_x) * FOCAL) / s->z;
		sy = cy - ((s->y - ship_y) * FOCAL) / s->z;
		if (sx < 0 || sy < 0 || sx >= w || sy >= h)
			continue;
		if (s->z < 500) {
			c = C_STAR_NEAR;
			size = 2;
		} else if (s->z < 1400) {
			c = C_STAR_MID;
			size = 1;
		} else {
			c = C_STAR_FAR;
			size = 1;
		}
		put_px(fb, w, h, sx, sy, c);
		if (size == 2) {
			put_px(fb, w, h, sx + 1, sy, c);
			put_px(fb, w, h, sx, sy + 1, c);
			put_px(fb, w, h, sx + 1, sy + 1, c);
		}
	}

	/* Objects, far to near.  MAX_OBJ is small; selection order is fine. */
	for (i = 0; i < MAX_OBJ; i++) {
		struct object *o = &objs[i];
		int sx, sy, r;
		unsigned short c;

		if (!o->active || o->z < 50)
			continue;
		sx = cx + ((o->x - ship_x) * FOCAL) / o->z;
		sy = cy - ((o->y - ship_y) * FOCAL) / o->z;
		r = (o->size * FOCAL) / o->z;
		if (r < 2)
			r = 2;
		if (r > 180)
			r = 180;
		if (sx < -r || sy < -r || sx > w + r || sy > h + r)
			continue;
		if (o->type == TYPE_DRONE) {
			c = i == aim ? C_YELLOW : C_RED;
			draw_drone(fb, w, h, sx, sy, r, c);
		} else {
			draw_asteroid(fb, w, h, sx, sy, r,
				      i == aim ? C_YELLOW : C_ROCK);
		}
	}

	/* Enemy bolts. */
	for (i = 0; i < MAX_EBOLT; i++) {
		struct ebolt *b = &ebolts[i];
		int sx, sy, ex, ey;

		if (!b->active || b->z < 30)
			continue;
		sx = cx + ((b->x - ship_x) * FOCAL) / b->z;
		sy = cy - ((b->y - ship_y) * FOCAL) / b->z;
		if (sx < 0 || sy < 0 || sx >= w || sy >= h)
			continue;
		ex = sx + (cx - sx) / 8;
		ey = sy + (cy - sy) / 8;
		gline(fb, w, h, sx, sy, ex, ey, C_RED);
		put_px(fb, w, h, sx + 1, sy, C_ORANGE);
		put_px(fb, w, h, sx, sy + 1, C_ORANGE);
	}

	/* Explosions. */
	for (i = 0; i < MAX_BOOM; i++) {
		struct boom *b = &booms[i];
		int sx, sy, k;
		unsigned int age, total = 280;
		int r;

		if (!b->active || b->z < 50)
			continue;
		sx = cx + ((b->x - ship_x) * FOCAL) / b->z;
		sy = cy - ((b->y - ship_y) * FOCAL) / b->z;
		age = b->end > now ? total - (b->end - now) : total;
		r = 5 + (int)((age * 45u) / total);
		for (k = 0; k < 6; k++) {
			static const signed char dx[6] = { 100, 50, -50, -100, -50, 50 };
			static const signed char dy[6] = { 0, 87, 87, 0, -87, -87 };
			int rx = (dx[k] * r) / 100;
			int ry = (dy[k] * r) / 100;

			gline(fb, w, h, sx + rx / 2, sy + ry / 2,
			      sx + rx, sy + ry, C_YELLOW);
		}
		put_px(fb, w, h, sx, sy, C_STAR_NEAR);
	}

	/* Reticle: turns yellow when an object is inside the aim cone. */
	{
		unsigned short rc = aim >= 0 ? C_YELLOW : C_CYAN;

		gline(fb, w, h, cx - 14, cy, cx - 5, cy, rc);
		gline(fb, w, h, cx + 5, cy, cx + 14, cy, rc);
		gline(fb, w, h, cx, cy - 14, cx, cy - 5, rc);
		gline(fb, w, h, cx, cy + 5, cx, cy + 14, rc);
		put_px(fb, w, h, cx, cy, rc);
	}

	/* Laser beam from the lower cockpit corners to the reticle. */
	if ((int)(now - beam_until) < 0 && !game_over) {
		gline(fb, w, h, cx - 46, h - 38, cx, cy, C_CYAN);
		gline(fb, w, h, cx + 46, h - 38, cx, cy, C_CYAN);
		gline(fb, w, h, cx - 44, h - 38, cx, cy, C_STAR_NEAR);
		gline(fb, w, h, cx + 44, h - 38, cx, cy, C_STAR_NEAR);
	}

	/* Shield frame. */
	if (shield_active) {
		gline(fb, w, h, 1, 26, w - 2, 26, C_SHIELD);
		gline(fb, w, h, 1, h - 20, w - 2, h - 20, C_SHIELD);
		gline(fb, w, h, 1, 26, 1, h - 20, C_SHIELD);
		gline(fb, w, h, w - 2, 26, w - 2, h - 20, C_SHIELD);
		gline(fb, w, h, cx - 24, cy - 24, cx - 16, cy - 24, C_SHIELD);
		gline(fb, w, h, cx + 16, cy - 24, cx + 24, cy - 24, C_SHIELD);
		gline(fb, w, h, cx - 24, cy + 24, cx - 16, cy + 24, C_SHIELD);
		gline(fb, w, h, cx + 16, cy + 24, cx + 24, cy + 24, C_SHIELD);
	}
}

static void draw_hud(struct ngui *ui, unsigned int now)
{
	char buf[64];
	int n, x;
	int w = ui->w, h = ui->h;

	ngui_fill_rect(ui, (struct ngui_rect){ 0, 0, w, 27 }, C_HUD_BG);
	gline(ui->px, w, h, 0, 27, w - 1, 27, C_HUD_LINE);
	ngui_fill_rect(ui, (struct ngui_rect){ 0, h - 19, w, 19 }, C_HUD_BG);
	gline(ui->px, w, h, 0, h - 19, w - 1, h - 19, C_HUD_LINE);

	n = 0;
	n = app_str(buf, n, "SCORE ");
	n = app_uint(buf, n, (unsigned int)score, 6);
	n = app_str(buf, n, "  SECTOR ");
	n = app_uint(buf, n, (unsigned int)sector, 2);
	ngui_text_px(ui, 7, 3, buf, (unsigned int)n, C_HUD_TEXT, 11, 0, 0, 0);

	n = 0;
	n = app_str(buf, n, "H ");
	n = app_uint(buf, n, (unsigned int)hull, 3);
	n = app_str(buf, n, "  S ");
	n = app_uint(buf, n, (unsigned int)shield, 3);
	n = app_str(buf, n, "  T ");
	n = app_uint(buf, n, (unsigned int)throttle, 2);
	n = app_str(buf, n, "%");
	x = w - (int)ngui_text_width_px(ui, buf, (unsigned int)n, 11, 0, 0, 0) - 7;
	ngui_text_px(ui, x, 3, buf, (unsigned int)n, C_HUD_TEXT, 11, 0, 0, 0);

	/* Three small bars along the top panel's lower edge. */
	{
		int bw = (w - 28) / 3;
		int bx = 7;
		int by = 19;
		struct ngui_rect r = { bx, by, bw, 4 };
		struct ngui_rect f;

		f = r;
		f.w = (bw * clamp_int(hull, 0, 100)) / 100;
		ngui_fill_rect(ui, f, hull > 35 ? C_HULL : C_RED);
		ngui_frame(ui, r, C_HUD_LINE);
		bx += bw + 7;
		r.x = bx;
		f = r;
		f.w = (bw * clamp_int(shield, 0, 100)) / 100;
		ngui_fill_rect(ui, f, C_SHIELD);
		ngui_frame(ui, r, C_HUD_LINE);
		bx += bw + 7;
		r.x = bx;
		f = r;
		f.w = (bw * clamp_int(throttle, 0, 100)) / 100;
		ngui_fill_rect(ui, f, C_THR);
		ngui_frame(ui, r, C_HUD_LINE);
	}

	n = 0;
	if (joy_active && joy_calibrated)
		n = app_str(buf, n,
			"STICK steer/throttle  TRIGGER fire  THUMB shield  C center  R restart  Esc quit");
	else
		n = app_str(buf, n,
			"ARROWS steer  W/S throttle  SPACE fire  B shield  R restart  Esc quit");
	x = (w - (int)ngui_text_width_px(ui, buf, (unsigned int)n, 10, 0, 0, 0)) / 2;
	if (x < 4)
		x = 4;
	ngui_text_px(ui, x, h - 16, buf, (unsigned int)n, C_HUD_DIM, 10, 0, 0, 0);

	if (calibrating) {
		int pw = 300, ph = 68;
		int px = (w - pw) / 2, py = (h - ph) / 2;
		struct ngui_rect pr = { px, py, pw, ph };
		static const char s1[] = "CENTER THE STICK";
		static const char s2[] = "calibrating joystick...";
		int tw = (int)ngui_text_width_px(ui, s1,
						 (unsigned int)(sizeof(s1) - 1),
						 15, 1, 0, 0);

		ngui_fill_rect(ui, pr, C_PANEL);
		ngui_frame(ui, pr, C_PANEL_EDGE);
		ngui_text_px(ui, px + (pw - tw) / 2, py + 14, s1,
			     (unsigned int)(sizeof(s1) - 1),
			     C_CYAN, 15, 1, 0, 0);
		tw = (int)ngui_text_width_px(ui, s2,
					     (unsigned int)(sizeof(s2) - 1),
					     11, 0, 0, 0);
		ngui_text_px(ui, px + (pw - tw) / 2, py + 40, s2,
			     (unsigned int)(sizeof(s2) - 1),
			     C_HUD_TEXT, 11, 0, 0, 0);
	} else if (game_over) {
		int pw = 300, ph = 104;
		int px = (w - pw) / 2, py = (h - ph) / 2;
		struct ngui_rect pr = { px, py, pw, ph };
		static const char s1[] = "GAME OVER";
		static const char s2[] = "FINAL SCORE";
		static const char s3[] = "trigger / SPACE / R to restart";
		int tw;

		ngui_fill_rect(ui, pr, C_PANEL);
		ngui_frame(ui, pr, C_PANEL_EDGE);
		tw = (int)ngui_text_width_px(ui, s1,
					     (unsigned int)(sizeof(s1) - 1),
					     18, 1, 0, 0);
		ngui_text_px(ui, px + (pw - tw) / 2, py + 14, s1,
			     (unsigned int)(sizeof(s1) - 1),
			     C_RED, 18, 1, 0, 0);
		n = 0;
		n = app_str(buf, n, s2);
		n = app_str(buf, n, " ");
		n = app_uint(buf, n, (unsigned int)score, 6);
		tw = (int)ngui_text_width_px(ui, buf, (unsigned int)n, 13, 0, 0, 0);
		ngui_text_px(ui, px + (pw - tw) / 2, py + 46, buf,
			     (unsigned int)n, C_HUD_TEXT, 13, 0, 0, 0);
		tw = (int)ngui_text_width_px(ui, s3,
					     (unsigned int)(sizeof(s3) - 1),
					     11, 0, 0, 0);
		ngui_text_px(ui, px + (pw - tw) / 2, py + 74, s3,
			     (unsigned int)(sizeof(s3) - 1),
			     C_HUD_DIM, 11, 0, 0, 0);
	}
	(void)now;
}

void _start(const char *arg)
{
	struct win_info wi;
	struct ngui ui;
	(void)arg;
	if (u_win_create(GAME_W, GAME_H, "Starship", &wi) != 0 &&
	    u_win_create(480, 300, "Starship", &wi) != 0 &&
	    u_win_create(420, 280, "Starship", &wi) != 0) {
		u_puts("starship: no graphics window\n");
		u_exit(1);
	}
	ngui_init(&ui, (unsigned short *)wi.fb, (int)wi.width, (int)wi.height);
	ngui_font_attach(&ui);
	rng_state = (u_ticks_ms() * 2654435761u) ^ 0x13579BDFu;
	if (!rng_state)
		rng_state = 0x6D2B79F5u;
	joy_active = 0;
	joy_calibrated = 0;
	calibrating = 0;
	kbd_shield = 0;
	quit = 0;
	reset_game();
	last_ms = u_ticks_ms();

	for (;;) {
		unsigned int now, dt;
		int k, frame_start;

		now = u_ticks_ms();
		ngui_begin(&ui);
		read_joystick(now);

		/* Keyboard fallback / global keys. */
		while ((k = ngui_key(&ui)) != 0) {
			if (k == NGUI_KEY_ESC) {
				quit = 1;
				break;
			} else if (k == 'r' || k == 'R') {
				reset_game();
			} else if (k == 'c' || k == 'C') {
				if (joy_active)
					start_calibration(now);
			} else if (k == NGUI_KEY_LEFT) {
				ship_x -= 30;
			} else if (k == NGUI_KEY_RIGHT) {
				ship_x += 30;
			} else if (k == NGUI_KEY_UP) {
				ship_y += 30;
			} else if (k == NGUI_KEY_DOWN) {
				ship_y -= 30;
			} else if (k == 'w' || k == 'W') {
				throttle_target = clamp_int(throttle_target + 8, 0, 100);
			} else if (k == 's' || k == 'S') {
				throttle_target = clamp_int(throttle_target - 8, 0, 100);
			} else if (k == ' ') {
				kbd_fire = 1;
			} else if (k == 'b' || k == 'B') {
				kbd_shield = !kbd_shield;
			}
		}
		if (quit)
			break;

		if (game_over) {
			int restart = kbd_fire || (joy_buttons & 1);

			kbd_fire = 0;
			if (restart)
				reset_game();
		}

		dt = now - last_ms;
		if (dt > 100u)
			dt = 100u;
		last_ms = now;
		update_game(now, dt);

		frame_start = (int)u_ticks_ms();
		draw_scene(&ui, now);
		draw_hud(&ui, now);
		ngui_damage_rect(&ui, (struct ngui_rect){ 0, 0, ui.w, ui.h });
		ngui_end(&ui);

		if (quit)
			break;
		{
			unsigned int spent = u_ticks_ms() - (unsigned int)frame_start;

			if (spent < 30u)
				u_sleep_ms(30u - spent);
		}
	}
	u_win_close();
	if (audio_open) {
		(void)u_syscall3(SYS_AUDIO_CTL, SYS_AUDIO_STOP, 0, 0);
		(void)u_syscall3(SYS_AUDIO_CTL, SYS_AUDIO_CLOSE, 0, 0);
	}
	u_exit(0);
}
