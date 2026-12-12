#ifndef RTC_H
#define RTC_H

#include "syscall.h"

/* Format date/time fields into buf: "YYYY-MM-DD HH:MM:SS" (19 chars + NUL).
 * The caller chooses the fields, so the local wall clock (tzconf_local_now)
 * and the raw UTC RTC share the formatting. */
void rtc_format_datetime(char *buf, const struct sys_datetime *dt);

/* Read the full date/time.  The two-digit RTC year is expanded with a
 * 1970-2069 window (70-99 -> 1900s, 00-69 -> 2000s), so a dead-battery
 * default such as 1980 or 1990 stays in the past.  A failed read keeps the
 * last good value. */
void rtc_read_datetime_full(struct sys_datetime *out);

/* Validate and write the RTC; returns 0 on success, -1 on a bad field or a
 * write that could not be sequenced (see rtc.c).  Accepts 1970-2069. */
int rtc_set_datetime(const struct sys_datetime *in);

#endif
