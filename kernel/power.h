/* Intel P-state and deep C-state management. */
#ifndef POWER_H
#define POWER_H

#define POWER_CPUFREQ_AUTO  0
#define POWER_CPUFREQ_MIN   1
#define POWER_CPUFREQ_MAX   2
#define POWER_CPUFREQ_FIXED 3
#define POWER_CPUFREQ_OFF   4

/* Probe the CPU and MSRs.  Nehalem/Westmere and Airmont/Braswell run the
 * race-to-idle P-state governor; Airmont uses the Linux Atom VID encoding
 * (pstate in 15:8, interpolated VID in 7:0) and caps at max non-turbo.
 * Called once on the BSP before idle_init(); logs to COM1 and is a no-op on
 * CPUs outside the allowlist. */
void power_init(void);

/* Once per scheduler tick with the CPU's idle flag and the tick length. */
void power_tick(int idle, unsigned int ms);

/* Deep C-state hint for idle.c's automatic mode: -1 = use HLT, otherwise
 * the MWAIT hint.  Airmont returns C6N (0x58), or -1 on an AP without ARAT;
 * Nehalem returns C6 (0x20), or C1E on an AP whose local timer stops. */
int power_idle_hint(void);

/* Legacy ACPI C-state entry (Pentium M, no MONITOR/MWAIT): the state idle.c
 * may enter by reading the PM1 block, 0 when this CPU has no such path. */
int power_port_cstate(void);

/* Deepest state idle.c's automatic mode should use on that path (0 = HLT).
 * C3 is validated on the PCG-7D1M; `idle c2`/`idle c3` remain explicit test
 * modes. */
int power_auto_cstate(void);

/* Put the CPU back at its maximum ratio before a kexec.  The new kernel
 * reads the maximum ratio from IA32_PERF_STATUS at boot (a cold boot is at
 * the firmware's maximum), so a reload from a throttled idle state would
 * otherwise mistake the minimum ratio for the part's top ratio. */
void power_kexec_prepare(void);

/* `power` / `cpufreq` command support (terminal.c). */
void power_print(void);
int power_cpufreq_command(const char *arg);
const char *power_cpufreq_name(void);

/* Ring-3 policy control (SYS_CPUFREQ): -1 when P-state writes are
 * unavailable, otherwise POWER_CPUFREQ_AUTO/MIN/MAX/OFF. */
int power_cpufreq_mode(void);
int power_cpufreq_set_mode(int mode);

#endif
