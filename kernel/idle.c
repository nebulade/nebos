/* CPU idle: automatic deep C-states on Nehalem/Westmere and Airmont/Braswell,
 * HLT elsewhere.
 *
 * The default is IDLE_AUTO, which asks power.c for the MWAIT hint of the
 * CPU: C6 (0x20) on the Arrandale/Nehalem family, C6N (0x58) on Braswell,
 * and -1 (HLT) on the older Atom, where the old USB-legacy SMM hang made
 * deep states risky.  The explicit c1e/c3/c6 modes remain for testing; the
 * c3ap/c6ap variants only apply to the APs.
 *
 * Arrandale MWAIT state hints (coreboot model_2065x): C1 0x00, C1E 0x01,
 * C3 0x10, C6 0x20.  Airmont uses the Cherry Trail C6N hint 0x58.  The
 * MWAIT ECX bit 0 (interrupts break the state) is set so a wake-up never
 * waits for the full hint duration.
 *
 * A CPU without MONITOR/MWAIT (the Pentium M) enters C2/C3 through the
 * chipset's legacy ACPI port path instead: a read of PM1_CNT is P_LVL2 and a
 * read of PM1_CNT+1 is P_LVL3 (FADT P_LVL2_LAT/P_LVL3_LAT); C3 is taken only
 * while PM1_STS.BM_STS says no bus master ran since the last check.  That
 * path needs interrupts enabled, which is how the idle loop always runs.
 */
#include "idle.h"
#include "acpi.h"
#include "bootcon.h"
#include "io.h"
#include "pci.h"
#include "power.h"
#include "sched.h"

#define MWAIT_C1E 0x01
#define MWAIT_C3  0x10
#define MWAIT_C6  0x20

static int has_mwait;
static int has_mwait_ext;
static int acpi_c2;
static int acpi_c3;
static int current_mode = IDLE_AUTO;

static void cpuid_idle(unsigned int leaf, unsigned int *eax, unsigned int *ebx,
		       unsigned int *ecx, unsigned int *edx)
{
	__asm__ volatile ("cpuid"
		: "=a"(*eax), "=b"(*ebx), "=c"(*ecx), "=d"(*edx)
		: "a"(leaf), "c"(0));
}

void idle_init(void)
{
	unsigned int eax, ebx, ecx, edx;
	unsigned int max_leaf;

	has_mwait = 0;
	has_mwait_ext = 0;
	acpi_c2 = 0;
	acpi_c3 = 0;
	current_mode = IDLE_AUTO;

	cpuid_idle(0, &max_leaf, &ebx, &ecx, &edx);
	if (max_leaf < 1)
		return;

	cpuid_idle(1, &eax, &ebx, &ecx, &edx);
	has_mwait = (ecx & (1u << 3)) ? 1 : 0;

	if (has_mwait && max_leaf >= 5) {
		cpuid_idle(5, &eax, &ebx, &ecx, &edx);
		has_mwait_ext = (ecx & 1u) ? 1 : 0;
	}

	/* Legacy ACPI C-state entry, for a CPU without MONITOR/MWAIT.  The
	 * latency fields gate C2 (<= 100 us) and C3 (<= 1000 us); a firmware
	 * that publishes 0xFFFF has no such state. */
	if (!has_mwait && power_port_cstate() > 0 && acpi_pm1a_cnt_blk()) {
		if (acpi_p_lvl2_lat() <= 100)
			acpi_c2 = 1;
		if (acpi_c2 && acpi_p_lvl3_lat() <= 1000)
			acpi_c3 = 1;
	}
	if (acpi_c2) {
		bootcon_puts(acpi_c3 ? "idle: acpi c2/c3\n" :
					 "idle: acpi c2\n");
	}
}

int idle_acpi_cstates(void)
{
	return acpi_c2;
}

int idle_set_mode(int mode)
{
	if (mode == IDLE_AUTO || mode == IDLE_C1) {
		current_mode = mode;
		return 0;
	}
	if (mode == IDLE_C2) {
		if (!acpi_c2)
			return -1;
		current_mode = mode;
		return 0;
	}
	if (mode == IDLE_C3) {
		if (has_mwait && has_mwait_ext) {
			current_mode = mode;
			return 0;
		}
		if (!acpi_c3)
			return -1;
		current_mode = mode;
		return 0;
	}
	if (!has_mwait || !has_mwait_ext)
		return -1;
	if (mode >= IDLE_C1E && mode <= IDLE_C6_AP) {
		current_mode = mode;
		return 0;
	}
	return -1;
}

int idle_mode(void)
{
	return current_mode;
}

int idle_mwait_supported(void)
{
	return has_mwait && has_mwait_ext;
}

const char *idle_mode_name(int mode)
{
	switch (mode) {
	case IDLE_C1E:
		return "mwait c1e";
	case IDLE_C2:
		return "acpi c2";
	case IDLE_C3:
		return (has_mwait && has_mwait_ext) ? "mwait c3" : "acpi c3";
	case IDLE_C6:
		return "mwait c6";
	case IDLE_C3_AP:
		return "mwait c3 (APs)";
	case IDLE_C6_AP:
		return "mwait c6 (APs)";
	case IDLE_AUTO:
		return "auto";
	default:
		return "hlt";
	}
}

/* Enter C2 (n == 2) or C3 (n == 3) through the chipset's legacy ACPI port
 * path.  The read is the entry command; the timer tick wakes the CPU.  A
 * pending bus master has to finish first, so C3 falls back to C2 for this
 * pass (never to a spin). */
static void idle_acpi_cstate(int n)
{
	unsigned int blk = acpi_pm1a_cnt_blk();

	if (!blk || blk > 0xFFFEu) {
		__asm__ volatile ("hlt");
		return;
	}
	if (n >= 3) {
		if (!acpi_c3) {
			n = 2;
		} else if (acpi_bm_sts()) {
			n = 2;
		}
	}
	(void)port_inb((unsigned short)(blk + (n >= 3 ? 1u : 0u)));
}

void cpu_idle(void)
{
	static unsigned int wake_addr;
	int mode = current_mode;
	int hint = -1;
	int port = 0;

	if (mode == IDLE_AUTO) {
		hint = power_idle_hint();
		if (hint >= 0 && (!has_mwait || !has_mwait_ext))
			hint = -1;
		/* A CPU without MONITOR/MWAIT (the Pentium M) gets the ACPI
		 * port C-state from power.c instead. */
		if (hint < 0 && acpi_c2) {
			int auto_state = power_auto_cstate();

			if (auto_state >= 2)
				port = auto_state;
		}
	} else if (mode == IDLE_C1) {
		/* HLT below. */
	} else if (mode == IDLE_C2) {
		port = acpi_c2 ? 2 : 0;
	} else if (mode == IDLE_C3 && !(has_mwait && has_mwait_ext)) {
		port = 3;
	} else {
		int ap_only = (mode == IDLE_C3_AP || mode == IDLE_C6_AP);

		if (!has_mwait || !has_mwait_ext ||
		    (ap_only && this_cpu()->id == 0)) {
			__asm__ volatile ("hlt");
			return;
		}
		if (mode == IDLE_C1E)
			hint = MWAIT_C1E;
		else if (mode == IDLE_C3 || mode == IDLE_C3_AP)
			hint = MWAIT_C3;
		else
			hint = MWAIT_C6;
	}

	if (hint >= 0) {
		/* MONITOR/MWAIT on a cacheable address; ECX=1 in MWAIT lets
		 * an interrupt break the state immediately. */
		__asm__ volatile ("monitor"
				  : : "a"(&wake_addr), "c"(0), "d"(0));
		__asm__ volatile ("mwait" : : "a"((unsigned int)hint),
				  "c"(1));
		return;
	}
	if (port > 0) {
		idle_acpi_cstate(port);
		return;
	}
	__asm__ volatile ("hlt");
}
