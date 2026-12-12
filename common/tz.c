/* POSIX TZ-rule engine; see tz.h.  Freestanding: no libc. */

#include "tz.h"

static int tz_is_alpha(int c)
{
	return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z');
}

static int tz_is_digit(int c)
{
	return c >= '0' && c <= '9';
}

static int tz_is_leap(int y)
{
	return (y % 4 == 0 && y % 100 != 0) || y % 400 == 0;
}

static int tz_month_len(int y, int m)
{
	static const unsigned char dm[12] = {
		31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31
	};

	if (m < 1 || m > 12)
		return 0;
	if (m == 2 && tz_is_leap(y))
		return 29;
	return dm[m - 1];
}

static long long tz_div64_32(unsigned long long n, unsigned long d,
			     unsigned long *rem)
{
	unsigned long hi = (unsigned long)(n >> 32);
	unsigned long lo = (unsigned long)n;
	unsigned long qhi = hi / d;
	unsigned long r = hi % d;
	unsigned long qlo = 0;
	int i;

	for (i = 31; i >= 0; i--) {
		r = (r << 1) | ((lo >> i) & 1u);
		qlo <<= 1;
		if (r >= d) {
			r -= d;
			qlo |= 1u;
		}
	}
	if (rem)
		*rem = r;
	return ((unsigned long long)qhi << 32) | qlo;
}

/* Generic floor division by a small divisor, with no 64-bit divide.  GCC
 * expands a signed 64-bit division into a __divdi3 call even for a constant
 * divisor on i386, and the kernel does not link libc.  The quotient of a
 * 64-bit value by a 32-bit divisor uses the 32-bit long division above. */
static long long tz_floor_div_u(long long t, unsigned long d)
{
	unsigned long rem = 0;
	unsigned long long ua;
	long long q;
	int neg = t < 0;

	ua = neg ? (unsigned long long)(-(t + 1)) + 1ULL : (unsigned long long)t;
	q = (long long)tz_div64_32(ua, d, &rem);
	if (neg) {
		q = -q;
		if (rem)
			q--;
	}
	return q;
}

long long tz_floor_div_days(long long t)
{
	return tz_floor_div_u(t, 86400UL);
}

/* 0 = Sunday for a day count since 1970-01-01 (which was a Thursday),
 * including negative days, without a 64-bit modulo. */
int tz_weekday(long long days)
{
	unsigned long rem = 0;
	unsigned long long ua;
	int neg = days < 0;

	ua = neg ? (unsigned long long)(-(days + 1)) + 1ULL
		 : (unsigned long long)days;
	(void)tz_div64_32(ua, 7UL, &rem);
	if (neg && rem)
		rem = 7UL - rem;
	return (int)((rem + 4UL) % 7UL);
}

static void tz_copy(char *dst, const char *src, int max)
{
	int i;

	for (i = 0; i + 1 < max && src[i]; i++)
		dst[i] = src[i];
	dst[i] = '\0';
}

long long tz_days_from_civil(int y, unsigned int m, unsigned int d)
{
	long long era;
	unsigned int yoe, doy, doe;

	y -= m <= 2;
	era = (y >= 0 ? y : y - 399) / 400;
	yoe = (unsigned int)(y - era * 400);
	doy = (153u * (m + (m > 2 ? (unsigned int)-3 : 9u)) + 2u) / 5u + d - 1u;
	doe = yoe * 365u + yoe / 4u - yoe / 100u + doy;
	return era * 146097LL + (long long)doe - 719468LL;
}

void tz_civil_from_days(long long z, int *year, unsigned int *month,
			unsigned int *day)
{
	long long era;
	unsigned int doe, yoe, doy, mp;
	int y;

	z += 719468LL;
	era = tz_floor_div_u(z, 146097UL);
	doe = (unsigned int)(z - era * 146097LL);
	yoe = (doe - doe / 1460u + doe / 36524u - doe / 146096u) / 365u;
	doy = doe - (365u * yoe + yoe / 4u - yoe / 100u);
	mp = (5u * doy + 2u) / 153u;
	*day = doy - (153u * mp + 2u) / 5u + 1u;
	*month = mp + (mp < 10u ? 3u : (unsigned int)-9);
	y = (int)yoe + (int)era * 400;
	y += (*month <= 2u);
	*year = y;
}

/* A TZ name: three or more letters, or anything inside <...> (which is how
 * a numeric abbreviation such as "<+0530>" is written).  Longer names are
 * truncated to the abbreviation size. */
static int tz_parse_name(const char **pp, char *out)
{
	const char *p = *pp;
	char buf[TZ_ABBR_MAX];
	int n = 0;

	if (*p == '<') {
		p++;
		while (*p && *p != '>') {
			if (n < TZ_ABBR_MAX - 1)
				buf[n++] = *p;
			p++;
		}
		if (*p != '>' || n == 0)
			return -1;
		p++;
	} else {
		while (tz_is_alpha((unsigned char)*p)) {
			if (n < TZ_ABBR_MAX - 1)
				buf[n++] = *p;
			p++;
		}
		if (n < 3)
			return -1;
	}
	buf[n] = '\0';
	tz_copy(out, buf, TZ_ABBR_MAX);
	*pp = p;
	return 0;
}

/* [+|-]hh[:mm[:ss]], returned in seconds with the POSIX sign. */
static int tz_parse_hms(const char **pp, int max_hour, int allow_neg, int *out)
{
	const char *p = *pp;
	int sign = 1, h = 0, m = 0, s = 0;

	if (*p == '+' || *p == '-') {
		if (*p == '-') {
			if (!allow_neg)
				return -1;
			sign = -1;
		}
		p++;
	}
	if (!tz_is_digit((unsigned char)*p))
		return -1;
	while (tz_is_digit((unsigned char)*p)) {
		h = h * 10 + (*p - '0');
		p++;
	}
	if (h > max_hour)
		return -1;
	if (*p == ':') {
		p++;
		if (!tz_is_digit((unsigned char)*p))
			return -1;
		while (tz_is_digit((unsigned char)*p)) {
			m = m * 10 + (*p - '0');
			p++;
		}
		if (m > 59)
			return -1;
		if (*p == ':') {
			p++;
			if (!tz_is_digit((unsigned char)*p))
				return -1;
			while (tz_is_digit((unsigned char)*p)) {
				s = s * 10 + (*p - '0');
				p++;
			}
			if (s > 59)
				return -1;
		}
	}
	*out = sign * (h * 3600 + m * 60 + s);
	*pp = p;
	return 0;
}

static int tz_parse_int(const char **pp, int min, int max, int *out)
{
	const char *p = *pp;
	int v = 0;

	if (!tz_is_digit((unsigned char)*p))
		return -1;
	while (tz_is_digit((unsigned char)*p)) {
		v = v * 10 + (*p - '0');
		if (v > max)
			return -1;
		p++;
	}
	if (v < min)
		return -1;
	*out = v;
	*pp = p;
	return 0;
}

static int tz_parse_rule(const char **pp, struct tz_rule *r)
{
	const char *p = *pp;

	r->kind = TZ_RULE_N;
	r->n = 0;
	r->month = 0;
	r->week = 0;
	r->wday = 0;
	r->secs = 2 * 3600;
	if (*p == 'M') {
		p++;
		if (tz_parse_int(&p, 1, 12, &r->month) != 0 || *p++ != '.')
			return -1;
		if (tz_parse_int(&p, 1, 5, &r->week) != 0 || *p++ != '.')
			return -1;
		if (tz_parse_int(&p, 0, 6, &r->wday) != 0)
			return -1;
		r->kind = TZ_RULE_M;
	} else if (*p == 'J') {
		p++;
		if (tz_parse_int(&p, 1, 365, &r->n) != 0)
			return -1;
		r->kind = TZ_RULE_J;
	} else {
		if (tz_parse_int(&p, 0, 365, &r->n) != 0)
			return -1;
	}
	if (*p == '/') {
		p++;
		if (tz_parse_hms(&p, 167, 1, &r->secs) != 0)
			return -1;
	}
	*pp = p;
	return 0;
}

int tz_parse_zone(const char *spec, struct tz_zone *out)
{
	const char *p = spec;
	int off;

	if (!spec || !out)
		return -1;
	out->std_off = 0;
	out->dst_off = 0;
	out->std_name[0] = '\0';
	out->dst_name[0] = '\0';
	out->has_dst = 0;
	if (tz_parse_name(&p, out->std_name) != 0)
		return -1;
	if (tz_parse_hms(&p, 24, 1, &off) != 0)
		return -1;
	/* POSIX counts the offset west of UTC positive. */
	out->std_off = -off;
	out->dst_off = out->std_off;
	if (!*p)
		return 0;

	if (tz_parse_name(&p, out->dst_name) != 0)
		return -1;
	out->has_dst = 1;
	out->dst_off = out->std_off + 3600;
	if (*p && *p != ',' && *p != ';') {
		if (tz_parse_hms(&p, 24, 1, &off) != 0)
			return -1;
		out->dst_off = -off;
	}
	if (*p == ',' || *p == ';') {
		p++;
		if (tz_parse_rule(&p, &out->start) != 0)
			return -1;
		if (*p != ',' && *p != ';')
			return -1;
		p++;
		if (tz_parse_rule(&p, &out->end) != 0)
			return -1;
	} else {
		/* No rule: the US default, as glibc uses. */
		out->start.kind = TZ_RULE_M;
		out->start.month = 3;
		out->start.week = 2;
		out->start.wday = 0;
		out->start.secs = 2 * 3600;
		out->end.kind = TZ_RULE_M;
		out->end.month = 11;
		out->end.week = 1;
		out->end.wday = 0;
		out->end.secs = 2 * 3600;
	}
	return *p ? -1 : 0;
}

/* The wall-clock instant of a rule in `year`, as epoch seconds if the local
 * fields were UTC (callers subtract the offset before the transition). */
static long long tz_rule_instant(const struct tz_rule *r, int year)
{
	long long days, d;
	int day, len, first;

	if (r->kind == TZ_RULE_J) {
		d = tz_days_from_civil(year, 1, 1) + (r->n - 1);
		/* J60 is March 1 in both leap and common years. */
		if (tz_is_leap(year) && r->n >= 60)
			d++;
	} else if (r->kind == TZ_RULE_N) {
		d = tz_days_from_civil(year, 1, 1) + r->n;
	} else {
		days = tz_days_from_civil(year, (unsigned int)r->month, 1u);
		first = (int)((days + 4) % 7); /* 1970-01-01 was a Thursday */
		if (first < 0)
			first += 7;
		day = 1 + ((r->wday - first) + 7) % 7 + (r->week - 1) * 7;
		len = tz_month_len(year, r->month);
		while (day > len)
			day -= 7; /* week 5 means the last such weekday */
		d = days + day - 1;
	}
	return d * 86400LL + r->secs;
}

int tz_zone_offset(const struct tz_zone *z, long long utc, int *isdst,
		   char *abbrev)
{
	int y, i, dst = 0;
	unsigned int m, d;
	long long day;

	if (!z)
		return 0;
	if (z->has_dst) {
		day = tz_floor_div_days(utc + z->std_off);
		tz_civil_from_days(day, &y, &m, &d);
		/* A DST period starts in the year of its rule and may end in the
		 * next one (southern hemisphere), so test the neighbouring
		 * years' periods as well. */
		for (i = -1; i <= 1 && !dst; i++) {
			long long s = tz_rule_instant(&z->start, y + i) -
				      z->std_off;
			long long e = tz_rule_instant(&z->end, y + i) -
				      z->dst_off;

			if (s <= e) {
				if (utc >= s && utc < e)
					dst = 1;
			} else {
				long long e2 = tz_rule_instant(&z->end, y + i + 1) -
					       z->dst_off;

				if (utc >= s && utc < e2)
					dst = 1;
			}
		}
	}
	if (isdst)
		*isdst = dst;
	if (abbrev)
		tz_copy(abbrev, dst ? z->dst_name : z->std_name, TZ_ABBR_MAX);
	return dst ? z->dst_off : z->std_off;
}

int tz_zone_utc_from_local(const struct tz_zone *z, long long local,
			   int isdst_hint, long long *utc, int *isdst,
			   char *abbrev)
{
	long long cs, cd;
	int ds = 0, dd = 0, ok_s, ok_d = 0;

	if (!z || !utc)
		return -1;
	cs = local - z->std_off;
	(void)tz_zone_offset(z, cs, &ds, 0);
	ok_s = ds == 0;
	if (z->has_dst) {
		cd = local - z->dst_off;
		(void)tz_zone_offset(z, cd, &dd, 0);
		ok_d = dd == 1;
	}
	if (ok_s && ok_d) {
		/* The hour repeated at the end of DST: the hint decides, and
		 * the standard interpretation is the default. */
		int use_dst = isdst_hint > 0;

		*utc = use_dst ? cd : cs;
		if (isdst)
			*isdst = use_dst;
		if (abbrev)
			tz_copy(abbrev, use_dst ? z->dst_name : z->std_name,
				TZ_ABBR_MAX);
		return 0;
	}
	if (ok_d) {
		*utc = cd;
		if (isdst)
			*isdst = 1;
		if (abbrev)
			tz_copy(abbrev, z->dst_name, TZ_ABBR_MAX);
		return 0;
	}
	/* ok_s, or a local time in the spring gap: treat it as standard time,
	 * which lands after the transition (forward, like mktime()). */
	*utc = cs;
	if (isdst)
		*isdst = 0;
	if (abbrev)
		tz_copy(abbrev, z->std_name, TZ_ABBR_MAX);
	return 0;
}
