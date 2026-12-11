/* AC/battery backend selection; see power_src.h. */
#include "power_src.h"
#include "cros_ec.h"
#include "ideapad.h"
#include "sony.h"
#include "tpec.h"

void power_source_read(struct power_info *out, int detail)
{
	if (tpec_present()) {
		tpec_power_read(out, detail);
		return;
	}
	if (ideapad_present()) {
		ideapad_power_read(out, detail);
		return;
	}
	if (sony_present()) {
		sony_power_read(out, detail);
		return;
	}
	cros_ec_power_read(out, detail);
}
