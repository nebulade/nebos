/* tz: show or set the system time zone.
 *
 *   tz                    show the zone, the local and the UTC time
 *   tz list               list the named zones
 *   tz Europe/Berlin      pick a named zone
 *   tz +05:30 / UTC-8     a fixed offset (no DST)
 *   tz posix <SPEC>       any POSIX TZ string ("CET-1CEST,M3.5.0,M10.5.0/3")
 *
 * The RTC, time_t and NTP stay UTC; the zone is applied wherever civil time
 * is shown.  The setting is persisted in /data/TZ.CFG (else /share/tz.cfg)
 * and the kernel applies it immediately, so the WM clock follows. */

#include "ucmd_lib.h"
#include "tz_zones.h"

static void put2(unsigned int v)
{
	u_putc((char)('0' + (v / 10) % 10));
	u_putc((char)('0' + v % 10));
}

static void put_dt(const struct sys_datetime *dt)
{
	put2(dt->year / 100);
	put2(dt->year % 100);
	u_putc('-');
	put2(dt->month);
	u_putc('-');
	put2(dt->day);
	u_putc(' ');
	put2(dt->hour);
	u_putc(':');
	put2(dt->minute);
	u_putc(':');
	put2(dt->second);
}

static void put_offset(int minutes)
{
	unsigned int a = minutes < 0 ? (unsigned int)-minutes
				     : (unsigned int)minutes;

	u_puts("UTC");
	u_putc(minutes < 0 ? '-' : '+');
	put2(a / 60);
	u_putc(':');
	put2(a % 60);
}

static int parse_fixed(const char *s, int *out)
{
	int sign = 1, h = 0, m = 0;

	while (*s == ' ' || *s == '\t')
		s++;
	if ((s[0] == 'U' || s[0] == 'u') && (s[1] == 'T' || s[1] == 't') &&
	    (s[2] == 'C' || s[2] == 'c'))
		s += 3;
	if (*s == '+' || *s == '-') {
		if (*s == '-')
			sign = -1;
		s++;
	} else {
		return -1;
	}
	if (s[0] < '0' || s[0] > '9')
		return -1;
	h = s[0] - '0';
	s++;
	if (s[0] >= '0' && s[0] <= '9') {
		h = h * 10 + (s[0] - '0');
		s++;
	}
	if (*s == ':') {
		s++;
		if (s[0] < '0' || s[0] > '9' || s[1] < '0' || s[1] > '9')
			return -1;
		m = (s[0] - '0') * 10 + (s[1] - '0');
		s += 2;
	}
	if (*s || h > 14 || m > 59)
		return -1;
	*out = sign * (h * 60 + m);
	return 0;
}

static int show(void)
{
	struct sys_tz tz;
	struct sys_local_time lt;
	struct sys_datetime utc;

	if (u_tz_get(&tz) != 0 || u_tz_local(&lt) != 0 || u_rtc_get(&utc) != 0) {
		u_puts("tz: cannot read the clock\n");
		return 1;
	}
	u_puts("zone:  ");
	u_puts(tz.name);
	u_puts(" (");
	u_puts(tz.posix);
	u_puts(")\nlocal: ");
	put_dt(&lt.dt);
	u_putc(' ');
	u_puts(lt.abbrev);
	u_puts(" (");
	put_offset(lt.offset_min);
	u_puts(lt.isdst ? ", DST on)" : ", DST off)");
	u_puts("\nutc:   ");
	put_dt(&utc);
	u_putc('\n');
	return 0;
}

static int apply(const char *name, const char *spec)
{
	struct sys_tz tz;

	if (u_tz_apply(name, spec) != 0) {
		u_puts("tz: cannot apply ");
		u_puts(name);
		u_puts(" (");
		u_puts(spec);
		u_puts(")\n");
		return 1;
	}
	if (u_tz_get(&tz) == 0) {
		u_puts("tz: ");
		u_puts(tz.name);
		u_puts(" (");
		u_puts(tz.posix);
		u_puts("), now ");
		put_offset(tz.offset_min);
		u_putc('\n');
	}
	return 0;
}

static int list(void)
{
	static const struct tz_zone_entry tab[] = {
#define X(n, s) { n, s },
		TZ_ZONE_LIST(X)
#undef X
	};
	unsigned int i;
	int count = (int)(sizeof(tab) / sizeof(tab[0]));

	for (i = 0; i < (unsigned int)count; i++) {
		u_puts(tab[i].name);
		u_putc('\n');
	}
	return 0;
}

void _start(const char *arg)
{
	static const struct tz_zone_entry tab[] = {
#define X(n, s) { n, s },
		TZ_ZONE_LIST(X)
#undef X
	};
	int count = (int)(sizeof(tab) / sizeof(tab[0]));
	const char *p = arg;
	int idx;
	int off;

	while (p && (*p == ' ' || *p == '\t'))
		p++;
	if (!p || !*p)
		u_exit(show());

	if (p[0] == 'l' && p[1] == 'i' && p[2] == 's' && p[3] == 't' &&
	    (p[4] == '\0' || p[4] == ' ')) {
		u_exit(list());
	}
	if (p[0] == 'p' && p[1] == 'o' && p[2] == 's' && p[3] == 'i' &&
	    p[4] == 'x' && (p[5] == ' ' || p[5] == '\t')) {
		p += 5;
		while (*p == ' ' || *p == '\t')
			p++;
		if (!*p) {
			u_puts("usage: tz posix <SPEC>\n");
			u_exit(1);
		}
		u_exit(apply("Custom", p));
	}

	idx = tz_zone_lookup(tab, count, p);
	if (idx >= 0)
		u_exit(apply(tab[idx].name, tab[idx].spec));

	if (parse_fixed(p, &off) == 0) {
		char name[24];
		char spec[24];
		char *q = name;
		unsigned int a = off < 0 ? (unsigned int)-off : (unsigned int)off;
		char name_sign = off < 0 ? '-' : '+';
		char posix_sign = off < 0 ? '+' : '-';

		if (off == 0)
			u_exit(apply("UTC", "UTC0"));
		*q++ = 'U';
		*q++ = 'T';
		*q++ = 'C';
		*q++ = name_sign;
		*q++ = (char)('0' + (a / 60) / 10);
		*q++ = (char)('0' + (a / 60) % 10);
		*q++ = ':';
		*q++ = (char)('0' + (a % 60) / 10);
		*q++ = (char)('0' + (a % 60) % 10);
		*q = '\0';
		/* POSIX counts the offset west of UTC positive, so the sign of
		 * a "UTC+02:00" zone is negative there. */
		q = spec;
		*q++ = '<';
		*q++ = name_sign;
		*q++ = (char)('0' + (a / 60) / 10);
		*q++ = (char)('0' + (a / 60) % 10);
		*q++ = (char)('0' + (a % 60) / 10);
		*q++ = (char)('0' + (a % 60) % 10);
		*q++ = '>';
		*q++ = posix_sign;
		*q++ = (char)('0' + (a / 60) / 10);
		*q++ = (char)('0' + (a / 60) % 10);
		*q++ = ':';
		*q++ = (char)('0' + (a % 60) / 10);
		*q++ = (char)('0' + (a % 60) % 10);
		*q = '\0';
		u_exit(apply(name, spec));
	}

	u_puts("tz: unknown zone '");
	u_puts(p);
	u_puts("' (try 'tz list')\n");
	u_exit(1);
}
