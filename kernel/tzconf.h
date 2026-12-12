#ifndef TZCONF_H
#define TZCONF_H

#include "syscall.h"

/* Time-zone state (kernel/tzconf.c).  The CMOS RTC stays UTC; the zone is
 * the POSIX TZ rule applied by SYS_TZ_LOCAL and SYS_RTC_SET_LOCAL. */

/* Install the built-in default (UTC).  Runs early in kernel_main. */
void tzconf_init(void);

/* Apply /data/TZ.CFG (else /share/tz.cfg) after the storage mounts.  A
 * missing or invalid file leaves the current zone alone. */
void tzconf_load_config(void);

/* SYS_TZ_GET / SYS_TZ_SET / SYS_TZ_LOCAL payloads (see syscall.h). */
int tzconf_get(struct sys_tz *out);
int tzconf_set(const struct sys_tz *in);
int tzconf_local_now(struct sys_local_time *out);

/* Interpret `in` as local civil time and write the UTC RTC. */
int tzconf_set_local(const struct sys_datetime *in);

#endif
