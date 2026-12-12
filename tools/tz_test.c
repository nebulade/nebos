/* Host test for the POSIX TZ engine (common/tz.c), shared by the kernel and
 * ring-3 libc.  Build and run with `make test-tz`. */

#include <stdio.h>
#include <string.h>

#include "tz.h"
#include "tz_zones.h"

static int failures;

static void check(const char *what, int cond)
{
	if (!cond) {
		printf("FAIL %s\n", what);
		failures++;
	}
}

static long long at(int y, int mo, int d, int h, int mi, int s)
{
	return tz_days_from_civil(y, (unsigned)mo, (unsigned)d) * 86400LL +
	       (long long)h * 3600 + (long long)mi * 60 + s;
}

static int parse_ok(const char *spec)
{
	struct tz_zone z;

	return tz_parse_zone(spec, &z) == 0;
}

static void test_civil(void)
{
	int y;
	unsigned m, d;

	check("civil epoch", tz_days_from_civil(1970, 1, 1) == 0);
	check("civil 2000-03-01", tz_days_from_civil(2000, 3, 1) == 11017);
	tz_civil_from_days(11017, &y, &m, &d);
	check("civil back 2000-03-01", y == 2000 && m == 3 && d == 1);
	tz_civil_from_days(-1, &y, &m, &d);
	check("civil 1969-12-31", y == 1969 && m == 12 && d == 31);
	check("floor days 0", tz_floor_div_days(0) == 0);
	check("floor days 86399", tz_floor_div_days(86399) == 0);
	check("floor days 86400", tz_floor_div_days(86400) == 1);
	check("floor days -1", tz_floor_div_days(-1) == -1);
	check("floor days -86400", tz_floor_div_days(-86400) == -1);
	check("floor days big", tz_floor_div_days(4102444800LL) == 47482);
	check("floor days neg big", tz_floor_div_days(-4102444801LL) == -47483);
}

static void test_parse(void)
{
	struct tz_zone z;

	check("parse UTC0", tz_parse_zone("UTC0", &z) == 0);
	check("UTC0 fields", z.std_off == 0 && !z.has_dst &&
	      strcmp(z.std_name, "UTC") == 0);

	check("parse CET", tz_parse_zone("CET-1CEST,M3.5.0,M10.5.0/3", &z) == 0);
	check("CET fields", z.std_off == 3600 && z.dst_off == 7200 &&
	      z.has_dst && strcmp(z.std_name, "CET") == 0 &&
	      strcmp(z.dst_name, "CEST") == 0 &&
	      z.start.month == 3 && z.start.week == 5 && z.start.wday == 0 &&
	      z.start.secs == 2 * 3600 &&
	      z.end.month == 10 && z.end.week == 5 && z.end.wday == 0 &&
	      z.end.secs == 3 * 3600);

	check("parse EST default rules", tz_parse_zone("EST5EDT", &z) == 0);
	check("EST fields", z.std_off == -5 * 3600 &&
	      z.dst_off == -4 * 3600 && z.has_dst &&
	      z.start.month == 3 && z.start.week == 2 &&
	      z.end.month == 11 && z.end.week == 1);

	check("parse IST-5:30", tz_parse_zone("IST-5:30", &z) == 0);
	check("IST fields", z.std_off == 5 * 3600 + 1800 && !z.has_dst);

	check("parse quoted", tz_parse_zone("<+0530>-5:30", &z) == 0);
	check("quoted name", strcmp(z.std_name, "+0530") == 0 &&
	      z.std_off == 5 * 3600 + 1800);

	check("parse NST", tz_parse_zone("NST3:30NDT,M3.2.0,M11.1.0", &z) == 0);
	check("NST fields", z.std_off == -(3 * 3600 + 1800) &&
	      z.dst_off == -(2 * 3600 + 1800));

	check("parse Dublin (negative DST)",
	      tz_parse_zone("IST-1GMT0,M10.5.0,M3.5.0/1", &z) == 0);
	check("Dublin fields", z.std_off == 3600 && z.dst_off == 0 &&
	      strcmp(z.std_name, "IST") == 0 &&
	      strcmp(z.dst_name, "GMT") == 0);

	check("parse Julian", tz_parse_zone("AAA3BBB,J60/1,J300", &z) == 0);
	check("Julian fields", z.start.kind == TZ_RULE_J && z.start.n == 60 &&
	      z.start.secs == 3600 && z.end.kind == TZ_RULE_J &&
	      z.end.n == 300);

	check("parse day 0..365", tz_parse_zone("AAA3BBB,59,300/1:30", &z) == 0);
	check("day fields", z.start.kind == TZ_RULE_N && z.start.n == 59 &&
	      z.end.secs == 5400);

	check("reject empty", !parse_ok(""));
	check("reject short name", !parse_ok("CE-1"));
	check("reject no offset", !parse_ok("CET"));
	check("reject bad offset", !parse_ok("CET-25"));
	check("reject bad rule", !parse_ok("CET-1CEST,M13.1.0,M1.1.0"));
	check("reject trailing", !parse_ok("CET-1CEST,M3.5.0,M10.5.0/3xyz"));
	check("reject half rule", !parse_ok("CET-1CEST,M3.5.0"));
	check("reject J0", !parse_ok("AAA3BBB,J0,J1"));
	check("reject empty abbr", !parse_ok("<>3"));
}

static void test_transitions(void)
{
	struct tz_zone berlin, ny, sydney, dublin, stj, adelaide;
	char abbr[TZ_ABBR_MAX];
	int dst;

	check("parse berlin",
	      tz_parse_zone("CET-1CEST,M3.5.0,M10.5.0/3", &berlin) == 0);
	check("parse new york",
	      tz_parse_zone("EST5EDT,M3.2.0,M11.1.0", &ny) == 0);
	check("parse sydney",
	      tz_parse_zone("AEST-10AEDT,M10.1.0,M4.1.0/3", &sydney) == 0);
	check("parse dublin",
	      tz_parse_zone("IST-1GMT0,M10.5.0,M3.5.0/1", &dublin) == 0);
	check("parse st johns",
	      tz_parse_zone("NST3:30NDT,M3.2.0,M11.1.0", &stj) == 0);
	check("parse adelaide",
	      tz_parse_zone("ACST-9:30ACDT,M10.1.0,M4.1.0/3", &adelaide) == 0);

	/* Berlin: starts 2026-03-29 01:00 UTC, ends 2026-10-25 01:00 UTC. */
	check("berlin winter",
	      tz_zone_offset(&berlin, at(2026, 1, 15, 12, 0, 0), &dst, abbr) ==
	      3600 && !dst && strcmp(abbr, "CET") == 0);
	check("berlin before start",
	      tz_zone_offset(&berlin, at(2026, 3, 29, 0, 59, 59), &dst, 0) ==
	      3600 && !dst);
	check("berlin at start",
	      tz_zone_offset(&berlin, at(2026, 3, 29, 1, 0, 0), &dst, abbr) ==
	      7200 && dst && strcmp(abbr, "CEST") == 0);
	check("berlin before end",
	      tz_zone_offset(&berlin, at(2026, 10, 25, 0, 59, 59), &dst, 0) ==
	      7200 && dst);
	check("berlin at end",
	      tz_zone_offset(&berlin, at(2026, 10, 25, 1, 0, 0), &dst, 0) ==
	      3600 && !dst);

	/* US: 2026-03-08 07:00 UTC and 2026-11-01 06:00 UTC. */
	check("ny winter",
	      tz_zone_offset(&ny, at(2026, 1, 15, 12, 0, 0), &dst, 0) ==
	      -5 * 3600 && !dst);
	check("ny at start",
	      tz_zone_offset(&ny, at(2026, 3, 8, 7, 0, 0), &dst, 0) ==
	      -4 * 3600 && dst);
	check("ny just before start",
	      tz_zone_offset(&ny, at(2026, 3, 8, 6, 59, 59), &dst, 0) ==
	      -5 * 3600 && !dst);
	check("ny at end",
	      tz_zone_offset(&ny, at(2026, 11, 1, 6, 0, 0), &dst, 0) ==
	      -5 * 3600 && !dst);

	/* Sydney (southern): starts 2026-10-03 16:00 UTC, ends 2026-04-04
	 * 16:00 UTC; January is in DST and July is not. */
	check("sydney jan",
	      tz_zone_offset(&sydney, at(2026, 1, 15, 12, 0, 0), &dst, abbr) ==
	      11 * 3600 && dst && strcmp(abbr, "AEDT") == 0);
	check("sydney jul",
	      tz_zone_offset(&sydney, at(2026, 7, 15, 12, 0, 0), &dst, 0) ==
	      10 * 3600 && !dst);
	check("sydney before start",
	      tz_zone_offset(&sydney, at(2026, 10, 3, 15, 59, 59), &dst, 0) ==
	      10 * 3600 && !dst);
	check("sydney at start",
	      tz_zone_offset(&sydney, at(2026, 10, 3, 16, 0, 0), &dst, 0) ==
	      11 * 3600 && dst);
	check("sydney at end",
	      tz_zone_offset(&sydney, at(2026, 4, 4, 16, 0, 0), &dst, 0) ==
	      10 * 3600 && !dst);
	check("sydney new year",
	      tz_zone_offset(&sydney, at(2027, 1, 1, 0, 0, 0), &dst, 0) ==
	      11 * 3600 && dst);

	/* Dublin: winter is GMT (offset 0, the DST flag), summer is IST. */
	check("dublin jan",
	      tz_zone_offset(&dublin, at(2026, 1, 15, 12, 0, 0), &dst, abbr) ==
	      0 && dst && strcmp(abbr, "GMT") == 0);
	check("dublin jul",
	      tz_zone_offset(&dublin, at(2026, 7, 15, 12, 0, 0), &dst, abbr) ==
	      3600 && !dst && strcmp(abbr, "IST") == 0);

	/* Half-hour offsets with and without DST. */
	check("st johns jan",
	      tz_zone_offset(&stj, at(2026, 1, 15, 12, 0, 0), &dst, 0) ==
	      -(3 * 3600 + 1800) && !dst);
	check("st johns jul",
	      tz_zone_offset(&stj, at(2026, 7, 15, 12, 0, 0), &dst, 0) ==
	      -(2 * 3600 + 1800) && dst);
	check("adelaide jan",
	      tz_zone_offset(&adelaide, at(2026, 1, 15, 12, 0, 0), &dst, 0) ==
	      10 * 3600 + 1800 && dst);
	check("adelaide jul",
	      tz_zone_offset(&adelaide, at(2026, 7, 15, 12, 0, 0), &dst, 0) ==
	      9 * 3600 + 1800 && !dst);
}

static void test_inverse(void)
{
	struct tz_zone berlin, sydney;
	long long utc;
	int dst;

	check("parse berlin 2",
	      tz_parse_zone("CET-1CEST,M3.5.0,M10.5.0/3", &berlin) == 0);
	check("parse sydney 2",
	      tz_parse_zone("AEST-10AEDT,M10.1.0,M4.1.0/3", &sydney) == 0);

	/* Normal local time: 2026-07-01 12:00 CEST -> 10:00 UTC. */
	check("berlin inverse normal",
	      tz_zone_utc_from_local(&berlin, at(2026, 7, 1, 12, 0, 0), -1,
				     &utc, &dst, 0) == 0 &&
	      utc == at(2026, 7, 1, 10, 0, 0) && dst);

	/* Spring gap: 02:30 does not exist; it resolves forward to 01:30 UTC
	 * (03:30 CEST). */
	check("berlin inverse gap",
	      tz_zone_utc_from_local(&berlin, at(2026, 3, 29, 2, 30, 0), -1,
				     &utc, &dst, 0) == 0 &&
	      utc == at(2026, 3, 29, 1, 30, 0));

	/* Autumn fold: 02:30 happens twice.  The default picks standard
	 * time (01:30 UTC); the DST hint picks 00:30 UTC. */
	check("berlin inverse fold std",
	      tz_zone_utc_from_local(&berlin, at(2026, 10, 25, 2, 30, 0), -1,
				     &utc, &dst, 0) == 0 &&
	      utc == at(2026, 10, 25, 1, 30, 0) && !dst);
	check("berlin inverse fold dst",
	      tz_zone_utc_from_local(&berlin, at(2026, 10, 25, 2, 30, 0), 1,
				     &utc, &dst, 0) == 0 &&
	      utc == at(2026, 10, 25, 0, 30, 0) && dst);

	/* Sydney January: 12:00 AEDT -> 01:00 UTC. */
	check("sydney inverse jan",
	      tz_zone_utc_from_local(&sydney, at(2026, 1, 15, 12, 0, 0), -1,
				     &utc, &dst, 0) == 0 &&
	      utc == at(2026, 1, 15, 1, 0, 0) && dst);
	/* Sydney spring gap 02:30 on Oct 4 -> 16:30 UTC Oct 3. */
	check("sydney inverse gap",
	      tz_zone_utc_from_local(&sydney, at(2026, 10, 4, 2, 30, 0), -1,
				     &utc, &dst, 0) == 0 &&
	      utc == at(2026, 10, 3, 16, 30, 0));
}

static void test_table(void)
{
	static const struct tz_zone_entry tab[] = {
#define X(n, s) { n, s },
		TZ_ZONE_LIST(X)
#undef X
	};
	int count = (int)(sizeof(tab) / sizeof(tab[0]));
	int i;

	for (i = 0; i < count; i++)
		check(tab[i].name, parse_ok(tab[i].spec));
	check("lookup UTC", tz_zone_lookup(tab, count, "UTC") == 0);
	check("lookup berlin", tz_zone_lookup(tab, count, "Europe/Berlin") >= 0);
	check("lookup missing", tz_zone_lookup(tab, count, "Mars/Olympus") == -1);
}

int main(void)
{
	test_civil();
	test_parse();
	test_transitions();
	test_inverse();
	test_table();
	if (failures) {
		printf("%d TZ check(s) failed\n", failures);
		return 1;
	}
	printf("tz: all checks passed\n");
	return 0;
}
