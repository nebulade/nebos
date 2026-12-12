/* date: print the wall clock in the classic Linux format.
 *
 * The RTC is UTC; SYS_TZ_LOCAL applies the configured zone, so the default
 * output is local time with the zone abbreviation ("Sat Dec 12 14:33:07 CET
 * 2026").  `-u` prints UTC instead.  A small +FORMAT subset is supported for
 * scripts and quick checks, including the %z/%Z zone fields. */

#include "ucmd_lib.h"

static const char *const wday_abbr[7] = {
	"Sun", "Mon", "Tue", "Wed", "Thu", "Fri", "Sat"
};
static const char *const wday_full[7] = {
	"Sunday", "Monday", "Tuesday", "Wednesday", "Thursday", "Friday",
	"Saturday"
};
static const char *const mon_abbr[12] = {
	"Jan", "Feb", "Mar", "Apr", "May", "Jun",
	"Jul", "Aug", "Sep", "Oct", "Nov", "Dec"
};
static const char *const mon_full[12] = {
	"January", "February", "March", "April", "May", "June",
	"July", "August", "September", "October", "November", "December"
};

static void put2(unsigned int v)
{
	u_putc((char)('0' + (v / 10) % 10));
	u_putc((char)('0' + v % 10));
}

static void put_year(unsigned int y)
{
	u_putc((char)('0' + (y / 1000) % 10));
	u_putc((char)('0' + (y / 100) % 10));
	u_putc((char)('0' + (y / 10) % 10));
	u_putc((char)('0' + y % 10));
}

static void put_e(unsigned int d)
{
	if (d < 10)
		u_putc(' ');
	else
		u_putc((char)('0' + d / 10));
	u_putc((char)('0' + d % 10));
}

static void put_offset(int minutes)
{
	unsigned int a = minutes < 0 ? (unsigned int)-minutes
				     : (unsigned int)minutes;

	u_putc(minutes < 0 ? '-' : '+');
	put2(a / 60);
	put2(a % 60);
}

static void format(const char *fmt, const struct sys_datetime *dt,
		   const char *zone, int off_min)
{
	for (; *fmt; fmt++) {
		char c;

		if (*fmt != '%') {
			u_putc(*fmt);
			continue;
		}
		fmt++;
		c = *fmt;
		if (!c)
			return;
		switch (c) {
		case 'Y':
			put_year(dt->year);
			break;
		case 'y':
			put2(dt->year % 100);
			break;
		case 'm':
			put2(dt->month);
			break;
		case 'd':
			put2(dt->day);
			break;
		case 'e':
			put_e(dt->day);
			break;
		case 'H':
			put2(dt->hour);
			break;
		case 'M':
			put2(dt->minute);
			break;
		case 'S':
			put2(dt->second);
			break;
		case 'a':
			u_puts(wday_abbr[dt->wday % 7]);
			break;
		case 'A':
			u_puts(wday_full[dt->wday % 7]);
			break;
		case 'b':
			u_puts(mon_abbr[(dt->month - 1) % 12]);
			break;
		case 'B':
			u_puts(mon_full[(dt->month - 1) % 12]);
			break;
		case 'p':
			u_puts(dt->hour < 12 ? "AM" : "PM");
			break;
		case 'z':
			put_offset(off_min);
			break;
		case 'Z':
			u_puts(zone);
			break;
		case 'F':
			format("%Y-%m-%d", dt, zone, off_min);
			break;
		case 'T':
			format("%H:%M:%S", dt, zone, off_min);
			break;
		case '%':
			u_putc('%');
			break;
		default:
			u_putc('%');
			u_putc(c);
			break;
		}
	}
}

void _start(const char *arg)
{
	struct sys_local_time lt;
	struct sys_datetime utc;
	const struct sys_datetime *dt;
	const char *zone = "UTC";
	const char *fmt = "%a %b %e %H:%M:%S %Z %Y";
	const char *p = arg;
	int off_min = 0;
	int want_utc = 0;

	while (p && (*p == ' ' || *p == '\t'))
		p++;
	if (p && p[0] == '-' && p[1] == 'u' &&
	    (p[2] == '\0' || p[2] == ' ' || p[2] == '\t')) {
		want_utc = 1;
		p += 2;
		while (*p == ' ' || *p == '\t')
			p++;
	}
	if (p && *p == '+') {
		fmt = p + 1;
	} else if (p && *p) {
		u_puts("usage: date [-u] [+FORMAT]\n");
		u_exit(1);
	}

	if (want_utc) {
		if (u_rtc_get(&utc) != 0) {
			u_puts("date: cannot read the RTC\n");
			u_exit(1);
		}
		dt = &utc;
	} else {
		if (u_tz_local(&lt) != 0) {
			u_puts("date: cannot read the RTC\n");
			u_exit(1);
		}
		dt = &lt.dt;
		zone = lt.abbrev;
		off_min = lt.offset_min;
	}

	format(fmt, dt, zone, off_min);
	u_putc('\n');
	u_exit(0);
}
