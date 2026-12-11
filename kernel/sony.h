/* Sony VAIO EC battery/AC and ACPI thermal zone (see sony.c).
 *
 * The VAIO PCG-7D1M's DSDT (OEM "Sony") exposes BAT0 and the THRM thermal
 * zone over the standard ACPI embedded controller, so the same 0x62/0x66
 * protocol ThinkPad and Chrome OS machines use is enough - the register map
 * is the model-specific part.  sony_present() is gated on the SMBIOS vendor,
 * so the EC is only touched on Sony VAIOs.
 */
#ifndef SONY_H
#define SONY_H

#include "power_src.h"

/* 1 when this is a Sony VAIO whose EC answers.  Lazily probed. */
int sony_present(void);

/* THRM._TMP source (EC TS1R) in degrees Celsius, or -1 when there is no Sony
 * EC or the sample is implausible.  Safe to call from process context only:
 * it does EC port I/O. */
int sony_temp_c(void);

/* AC adapter and BAT0/_BIF/_BST snapshot.  detail adds the pack strings. */
void sony_power_read(struct power_info *out, int detail);

#endif
