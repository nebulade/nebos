/* Sony VAIO EC battery/AC and the ACPI thermal zone (see sony.h).
 *
 * The PCG-7D1M (VGN-FS series) DSDT, OEM "Sony", declares
 *
 *   Device (EC) { OperationRegion (ECF2, EmbeddedControl, 0, 0xFF) ... }
 *   Device (BAT0)  _BIF / _BST      ThermalZone (THRM) _TMP
 *
 * and reads these EC RAM bytes (high byte first, exactly as the DSDT's
 * `(HI << 8) | LO` sequences):
 *
 *   0x00 bit 6 BATP   battery present      bit 7 RPWR  AC adapter online
 *   0x01 bit 4 CHGE   charging
 *   0x24 BDCL/BDCH    design capacity      0x26 BDVL/BDVH  design voltage
 *   0x28 BAVL/BAVH    present voltage      0x2A BACL/BACH  present current
 *   0x2C RSCL/RSCH    relative charge %    0x2E BRCL/BRCH  remaining capacity
 *   0x30 FCCL/FCCH    last full capacity   0x35 OMFH  bit 7: mWh/mW, else mAh
 *   0x40 TS1R         thermal-zone temperature in C
 *
 * Everything except the flag bytes is a little-endian pair.  OMFH bit 7
 * selects the ACPI power unit; capacities are then scaled by 10 (the DSDT's
 * MULV), which is also what its _BIF/_BST report.  _TMP returns
 * 273.2 K + TS1R, i.e. TS1R is the temperature in degrees Celsius, and
 * returns a fixed 26.85 C while the EC is not in ACPI mode, so reading the
 * register directly is both simpler and more accurate.
 *
 * The SMBIOS vendor gates the probe: the register map is Sony-specific and
 * the EC is never touched on other machines.  _BIF reports the pack as
 * "Sony Corp." with no model or serial, and _BST reports no rate or voltage;
 * we keep those two from the cached SBS values (BACL/BAVL) because they are
 * real readings, while the percentage is computed from remaining/full the
 * same way _BST/_BIF pair up.
 */
#include "sony.h"
#include "ec.h"
#include "serial.h"
#include "smbios.h"

#define SON_EC_FLAGS0 0x00
#define SON_EC_FLAGS1 0x01
#define SON_EC_BDC    0x24
#define SON_EC_BDV    0x26
#define SON_EC_BAV    0x28
#define SON_EC_BAC    0x2A
#define SON_EC_RSC    0x2C
#define SON_EC_BRC    0x2E
#define SON_EC_FCC    0x30
#define SON_EC_OMF    0x35
#define SON_EC_TS1R   0x40

#define SON_BATP 0x40   /* flags0 bit 6 */
#define SON_RPWR 0x80   /* flags0 bit 7 */
#define SON_CHGE 0x10   /* flags1 bit 4 */
#define SON_UNIT 0x80   /* OMFH bit 7: 0 = mAh/mA, 1 = mWh/mW */

static int sony_state = -1;     /* -1 unprobed, 0 absent, 1 present */
static char sony_vendor[16];
static char sony_product[32];

static int str_has_ci(const char *hay, const char *needle)
{
	const char *h;
	const char *n;

	for (; *hay; hay++) {
		h = hay;
		n = needle;
		while (*h && *n) {
			char a = *h, b = *n;

			if (a >= 'A' && a <= 'Z')
				a = (char)(a - 'A' + 'a');
			if (b >= 'A' && b <= 'Z')
				b = (char)(b - 'A' + 'a');
			if (a != b)
				break;
			h++;
			n++;
		}
		if (!*n)
			return 1;
	}
	return 0;
}

int sony_present(void)
{
	char version[32];
	unsigned char b;

	if (sony_state >= 0)
		return sony_state > 0;
	sony_state = 0;
	if (smbios_type1(sony_vendor, sony_product, version) != 0)
		return 0;
	/* Sony's SMBIOS vendor is "Sony Corporation"; the DSDT OEM id is
	 * "Sony".  The VGN/PCG product names are a second chance. */
	if (!str_has_ci(sony_vendor, "sony") &&
	    !str_has_ci(sony_product, "VGN-") &&
	    !str_has_ci(sony_product, "PCG-"))
		return 0;
	/* A machine with the EC ports absent must not report a battery. */
	if (ec_read(SON_EC_FLAGS0, &b) != 0)
		return 0;
	sony_state = 1;
	serial_puts(SERIAL_COM1, "sony: EC battery/thermal (");
	serial_puts(SERIAL_COM1, sony_vendor);
	if (sony_product[0]) {
		serial_puts(SERIAL_COM1, " ");
		serial_puts(SERIAL_COM1, sony_product);
	}
	serial_puts(SERIAL_COM1, ")\n");
	return 1;
}

int sony_temp_c(void)
{
	unsigned char t;

	if (!sony_present())
		return -1;
	if (ec_read(SON_EC_TS1R, &t) != 0)
		return -1;
	/* The DSDT's _TMP treats the whole 0..255 range as valid (TS1R is the
	 * temperature in C), so only reject a sample above the Pentium M's
	 * throttle point: 0x80 and 0xFF are the usual "absent" markers and a
	 * transient zero at boot must not disable the sensor for the session. */
	if (t > 110)
		return -1;
	return (int)t;
}

static void copy_str(char *dst, unsigned int size, const char *src)
{
	unsigned int i = 0;

	while (i + 1 < size && src[i]) {
		dst[i] = src[i];
		i++;
	}
	dst[i] = '\0';
}

void sony_power_read(struct power_info *out, int detail)
{
	struct power_battery *b = &out->battery[0];
	unsigned int i, mulv = 1;
	unsigned char f0 = 0, f1 = 0, omf = 0;
	unsigned int design = 0, full = 0, remaining = 0;
	unsigned int bav = 0, bac = 0, rsc = 0;
	int have_design = 0, have_full = 0, have_rem = 0, have_rsc = 0;

	for (i = 0; i < sizeof(*out); i++)
		((unsigned char *)out)[i] = 0;
	out->ac_online = -1;
	if (!sony_present())
		return;

	out->present = 1;
	out->source = SYS_POWER_SRC_SONY;
	copy_str(out->vendor, sizeof(out->vendor), "Sony");
	copy_str(out->product, sizeof(out->product), sony_product);

	if (ec_read(SON_EC_FLAGS0, &f0) != 0) {
		b->error = 1;
		return;
	}
	if (ec_read(SON_EC_FLAGS1, &f1) != 0) {
		b->error = 1;
		return;
	}
	out->ac_online = (f0 & SON_RPWR) ? 1 : 0;
	b->status = f0;
	b->present = (f0 & SON_BATP) ? 1 : 0;
	b->charging = (f1 & SON_CHGE) ? 1 : 0;
	b->discharging = b->charging ? 0 : 1;
	if (!b->present)
		return;
	out->battery_count = 1;

	/* The DSDT's power-unit selection and capacity scale. */
	if (ec_read(SON_EC_OMF, &omf) == 0) {
		b->unit_known = 1;
		b->unit_mwh = (omf & SON_UNIT) ? 1 : 0;
		if (b->unit_mwh)
			mulv = 10;
	} else {
		b->error = 1;
	}

	if (ec_read16(SON_EC_BDC, &design) == 0) {
		b->design = design * mulv;
		have_design = 1;
	}
	if (ec_read16(SON_EC_FCC, &full) == 0) {
		b->full = full * mulv;
		have_full = 1;
	}
	if (ec_read16(SON_EC_BRC, &remaining) == 0) {
		b->remaining = remaining * mulv;
		have_rem = 1;
	}
	if (ec_read16(SON_EC_BAV, &bav) == 0)
		b->voltage_mv = bav;
	if (ec_read16(SON_EC_BAC, &bac) == 0 && bac < 0x8000u) {
		b->rate = (int)bac;
		if (!b->charging)
			b->rate = -b->rate;
	}
	if (ec_read16(SON_EC_RSC, &rsc) == 0 && rsc <= 100)
		have_rsc = 1;
	if (!have_design || !have_full || !have_rem)
		b->error = 1;

	if (have_rem && have_full && b->full > 0) {
		b->percent = (int)((b->remaining * 100u + b->full / 2u) / b->full);
		if (b->percent > 100)
			b->percent = 100;
		b->percent_valid = 1;
	} else if (have_rsc) {
		b->percent = (int)rsc;
		b->percent_valid = 1;
	}

	if (!detail)
		return;
	/* _BIF's model and serial strings are empty; its OEM field is the only
	 * identification the firmware provides ("LiOn" there is the cell
	 * technology, not a model). */
	copy_str(b->manufacturer, sizeof(b->manufacturer), "Sony Corp.");
}
