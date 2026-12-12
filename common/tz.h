/* POSIX TZ-rule engine shared by the kernel and ring 3.
 *
 * NebOS has no IANA zoneinfo database: a zone is the POSIX TZ string a
 * `TZ` environment variable would hold ("CET-1CEST,M3.5.0,M10.5.0/3"), which
 * is enough for a fixed offset plus a recurring DST rule.  The engine is
 * freestanding: the kernel uses it for the local wall clock and ring-3
 * libc uses it for localtime()/mktime(), so there is exactly one
 * implementation of the transition rules.
 *
 * Offsets are seconds east of UTC (the POSIX string stores them west
 * positive, so the parser negates them).  `long long` seconds avoid the
 * year-2038 problem: time_t is 64-bit even on this 32-bit target. */
#ifndef TZ_H
#define TZ_H

#define TZ_ABBR_MAX 8   /* abbreviation incl. NUL */
#define TZ_SPEC_MAX 48  /* the raw POSIX TZ string incl. NUL */
#define TZ_NAME_MAX 24  /* a human zone label such as "Europe/Berlin" */

#define TZ_RULE_J 0 /* Jn: day 1..365, February 29 is never counted */
#define TZ_RULE_N 1 /* n: day 0..365, February 29 is counted */
#define TZ_RULE_M 2 /* Mm.w.d: month, week (5 = last), weekday (0 = Sunday) */

struct tz_rule {
	unsigned char kind;
	int n;     /* Jn/n */
	int month; /* Mm.w.d */
	int week;
	int wday;
	int secs;  /* wall-clock seconds after midnight (may exceed a day) */
};

struct tz_zone {
	int std_off; /* seconds east of UTC */
	int dst_off;
	char std_name[TZ_ABBR_MAX];
	char dst_name[TZ_ABBR_MAX];
	unsigned char has_dst;
	struct tz_rule start;
	struct tz_rule end;
};

/* Parse a POSIX TZ string.  Returns 0 and fills `out`, or -1. */
int tz_parse_zone(const char *spec, struct tz_zone *out);

/* The offset in effect at UTC instant `utc`, in seconds east of UTC.  When
 * `isdst`/`abbrev` are non-NULL they receive whether DST applies and the
 * active abbreviation (std_name when it does not). */
int tz_zone_offset(const struct tz_zone *z, long long utc, int *isdst,
		   char *abbrev);

/* Convert a local wall-clock instant (seconds since the epoch as if UTC)
 * back to a real UTC instant.  `isdst_hint` is -1 for "decide" (a repeated
 * hour at the end of DST resolves to standard time), 0 to prefer standard
 * and 1 to prefer DST.  A local time that does not exist (the spring gap)
 * resolves forward, like mktime(). */
int tz_zone_utc_from_local(const struct tz_zone *z, long long local,
			   int isdst_hint, long long *utc, int *isdst,
			   char *abbrev);

/* Proleptic Gregorian civil date <-> days since 1970-01-01 (Hinnant's
 * algorithms; also used by libc time.c). */
long long tz_days_from_civil(int y, unsigned int m, unsigned int d);
void tz_civil_from_days(long long z, int *y, unsigned int *m,
			unsigned int *d);

/* floor(seconds / 86400) with no 64-bit divide (see tz.c). */
long long tz_floor_div_days(long long seconds);

/* Day-of-week (0 = Sunday) of a day count since 1970-01-01. */
int tz_weekday(long long days);

#endif
