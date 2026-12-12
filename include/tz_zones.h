/* Named time zones for the Settings editor and the `tz` command.
 *
 * Each zone is a POSIX TZ string (see common/tz.h), so there is no
 * zoneinfo/tzdata file in the image: the recurring DST rules travel with the
 * name.  Offsets are those of the POSIX string (west positive).  Append only;
 * the names are what a saved /data/TZ.CFG carries. */
#ifndef TZ_ZONES_H
#define TZ_ZONES_H

struct tz_zone_entry {
	const char *name;
	const char *spec;
};

#define TZ_ZONE_LIST(X) \
	X("UTC",                  "UTC0") \
	X("Europe/London",        "GMT0BST,M3.5.0/1,M10.5.0") \
	X("Europe/Dublin",        "IST-1GMT0,M10.5.0,M3.5.0/1") \
	X("Europe/Lisbon",        "WET0WEST,M3.5.0/1,M10.5.0") \
	X("Europe/Berlin",        "CET-1CEST,M3.5.0,M10.5.0/3") \
	X("Europe/Athens",        "EET-2EEST,M3.5.0/3,M10.5.0/4") \
	X("Europe/Moscow",        "MSK-3") \
	X("America/St_Johns",     "NST3:30NDT,M3.2.0,M11.1.0") \
	X("America/New_York",     "EST5EDT,M3.2.0,M11.1.0") \
	X("America/Chicago",      "CST6CDT,M3.2.0,M11.1.0") \
	X("America/Los_Angeles",  "PST8PDT,M3.2.0,M11.1.0") \
	X("America/Sao_Paulo",    "<-03>3") \
	X("Asia/Dubai",           "<+04>-4") \
	X("Asia/Kolkata",         "IST-5:30") \
	X("Asia/Shanghai",        "CST-8") \
	X("Asia/Tokyo",           "JST-9") \
	X("Australia/Perth",      "AWST-8") \
	X("Australia/Sydney",     "AEST-10AEDT,M10.1.0,M4.1.0/3") \
	X("Pacific/Auckland",     "NZST-12NZDT,M9.5.0,M4.1.0/3")

#define TZ_ZONE_ENTRY(name, spec) { name, spec },
#define TZ_ZONE_COUNT_ENTRY(name, spec) +1

/* Index of `name` in a TZ_ZONE_LIST-built table, or -1. */
static inline int tz_zone_lookup(const struct tz_zone_entry *tab, int count,
				 const char *name)
{
	int i;
	int j;

	if (!tab || !name)
		return -1;
	for (i = 0; i < count; i++) {
		const char *a = tab[i].name;
		const char *b = name;

		for (j = 0; a[j] && a[j] == b[j]; j++)
			;
		if (a[j] == '\0' && b[j] == '\0')
			return i;
	}
	return -1;
}

#endif
