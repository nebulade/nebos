/* Time-zone setting on top of the shared POSIX TZ engine (common/tz.c).
 *
 * The CMOS RTC, time_t and NTP are UTC.  This module owns the civil-time
 * zone: the parsed rule table, its name and the persisted copy loaded from
 * /data/TZ.CFG after the storage scan.  Every display path that wants local
 * wall clock goes through SYS_TZ_LOCAL, so there is one conversion. */

#include "tzconf.h"
#include "tz.h"
#include "rtc.h"
#include "sys_fs.h"
#include "kmalloc.h"
#include "serial.h"

static struct tz_zone zone;
static char zone_name[TZ_NAME_MAX];
static char zone_spec[TZ_SPEC_MAX];
static unsigned int zone_seq;

_Static_assert(sizeof(((struct sys_tz *)0)->name) == TZ_NAME_MAX,
	       "sys_tz.name and TZ_NAME_MAX must match");
_Static_assert(sizeof(((struct sys_tz *)0)->posix) == TZ_SPEC_MAX,
	       "sys_tz.posix and TZ_SPEC_MAX must match");
_Static_assert(sizeof(((struct sys_tz *)0)->abbrev) == TZ_ABBR_MAX,
	       "sys_tz.abbrev and TZ_ABBR_MAX must match");
_Static_assert(sizeof(((struct sys_tz_file *)0)->posix) == TZ_SPEC_MAX,
	       "sys_tz_file.posix and TZ_SPEC_MAX must match");

static void copy_str(char *dst, const char *src, int max)
{
	int i;

	for (i = 0; i + 1 < max && src[i]; i++)
		dst[i] = src[i];
	dst[i] = '\0';
}

/* Copy a fixed-size field from ring-3 memory, requiring a terminator. */
static int copy_field(char *dst, const char *src, int max)
{
	int i;

	for (i = 0; i + 1 < max; i++) {
		if (!src[i]) {
			dst[i] = '\0';
			return 0;
		}
		dst[i] = src[i];
	}
	dst[max - 1] = '\0';
	return src[max - 1] ? -1 : 0;
}

static int is_leap(int y)
{
	return (y % 4 == 0 && y % 100 != 0) || y % 400 == 0;
}

static int days_in_month(int y, int m)
{
	static const unsigned char dm[12] = {
		31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31
	};

	if (m < 1 || m > 12)
		return 0;
	if (m == 2 && is_leap(y))
		return 29;
	return dm[m - 1];
}

/* The UTC fields of `dt` as epoch seconds. */
static long long dt_epoch(const struct sys_datetime *dt)
{
	return tz_days_from_civil((int)dt->year, dt->month, dt->day) * 86400LL +
	       (long long)dt->hour * 3600LL + (long long)dt->minute * 60LL +
	       (long long)dt->second;
}

static void epoch_dt(long long t, struct sys_datetime *dt)
{
	long long days = tz_floor_div_days(t);
	long long sod = t - days * 86400LL;
	unsigned int s = (unsigned int)sod;
	int y;
	unsigned int m, d;

	tz_civil_from_days(days, &y, &m, &d);
	dt->year = (unsigned int)y;
	dt->month = m;
	dt->day = d;
	dt->hour = s / 3600u;
	dt->minute = (s / 60u) % 60u;
	dt->second = s % 60u;
	dt->wday = (unsigned int)tz_weekday(days);
}

static int fields_ok(const struct sys_datetime *dt)
{
	return dt->year >= 1970 && dt->year <= 2069 &&
	       dt->month >= 1 && dt->month <= 12 &&
	       dt->day >= 1 &&
	       dt->day <= (unsigned int)days_in_month((int)dt->year,
						      (int)dt->month) &&
	       dt->hour <= 23 && dt->minute <= 59 && dt->second <= 59;
}

void tzconf_init(void)
{
	if (tz_parse_zone("UTC0", &zone) != 0) {
		/* Cannot happen for a literal; keep a usable zero table. */
		zone.std_off = 0;
		zone.dst_off = 0;
		zone.has_dst = 0;
		zone.std_name[0] = '\0';
		zone.dst_name[0] = '\0';
	}
	copy_str(zone_name, "UTC", sizeof(zone_name));
	copy_str(zone_spec, "UTC0", sizeof(zone_spec));
	zone_seq = 1;
	serial_puts(SERIAL_COM1, "tz: UTC (UTC0)\n");
}

int tzconf_set(const struct sys_tz *in)
{
	struct tz_zone z;
	char name[TZ_NAME_MAX];
	char spec[TZ_SPEC_MAX];

	if (!in)
		return -1;
	if (copy_field(name, in->name, sizeof(name)) != 0 ||
	    copy_field(spec, in->posix, sizeof(spec)) != 0)
		return -1;
	if (!name[0] || tz_parse_zone(spec, &z) != 0)
		return -1;
	zone = z;
	copy_str(zone_name, name, sizeof(zone_name));
	copy_str(zone_spec, spec, sizeof(zone_spec));
	zone_seq++;
	serial_puts(SERIAL_COM1, "tz: ");
	serial_puts(SERIAL_COM1, zone_name);
	serial_puts(SERIAL_COM1, " ");
	serial_puts(SERIAL_COM1, zone_spec);
	serial_puts(SERIAL_COM1, "\n");
	return 0;
}

int tzconf_get(struct sys_tz *out)
{
	struct sys_datetime dt;
	char abbr[TZ_ABBR_MAX];
	int dst = 0;
	int off;

	if (!out)
		return -1;
	rtc_read_datetime_full(&dt);
	off = tz_zone_offset(&zone, dt_epoch(&dt), &dst, abbr);
	copy_str(out->name, zone_name, sizeof(out->name));
	copy_str(out->posix, zone_spec, sizeof(out->posix));
	out->offset_min = off / 60;
	out->isdst = dst;
	copy_str(out->abbrev, abbr, sizeof(out->abbrev));
	out->seq = zone_seq;
	return 0;
}

int tzconf_local_now(struct sys_local_time *out)
{
	struct sys_datetime dt;
	char abbr[TZ_ABBR_MAX];
	long long utc;
	int dst = 0;
	int off;

	if (!out)
		return -1;
	rtc_read_datetime_full(&dt);
	utc = dt_epoch(&dt);
	off = tz_zone_offset(&zone, utc, &dst, abbr);
	epoch_dt(utc + off, &out->dt);
	out->offset_min = off / 60;
	out->isdst = dst;
	copy_str(out->abbrev, abbr, sizeof(out->abbrev));
	out->seq = zone_seq;
	return 0;
}

int tzconf_set_local(const struct sys_datetime *in)
{
	long long local, utc;
	struct sys_datetime dt;

	if (!in || !fields_ok(in))
		return -1;
	local = dt_epoch(in);
	if (tz_zone_utc_from_local(&zone, local, -1, &utc, 0, 0) != 0)
		return -1;
	epoch_dt(utc, &dt);
	if (dt.year < 1970 || dt.year > 2069)
		return -1;
	return rtc_set_datetime(&dt);
}

void tzconf_load_config(void)
{
	/* A FAT read may fill a whole last sector, so keep the slack. */
	struct sys_tz_file *f = (struct sys_tz_file *)kmalloc(sizeof(*f) + 512);
	struct sys_tz tz;
	int n, i, ok;

	if (!f)
		return;
	n = sys_read_file(SYS_TZ_CFG_DATA, f, sizeof(*f));
	if (n < (int)sizeof(*f)) {
		n = sys_read_file(SYS_TZ_CFG_SHARE, f, sizeof(*f));
		if (n < (int)sizeof(*f)) {
			kfree(f);
			return;
		}
	}
	ok = 1;
	for (i = 0; i < (int)sizeof(SYS_TZ_CFG_MAGIC) - 1; i++)
		if (f->magic[i] != SYS_TZ_CFG_MAGIC[i])
			ok = 0;
	if (ok) {
		f->name[sizeof(f->name) - 1] = '\0';
		f->posix[sizeof(f->posix) - 1] = '\0';
		tz.name[0] = tz.posix[0] = '\0';
		if (copy_field(tz.name, f->name, sizeof(tz.name)) == 0 &&
		    copy_field(tz.posix, f->posix, sizeof(tz.posix)) == 0) {
			tz.offset_min = 0;
			tz.isdst = 0;
			tz.abbrev[0] = '\0';
			tz.seq = 0;
			(void)tzconf_set(&tz);
		}
	}
	kfree(f);
}
