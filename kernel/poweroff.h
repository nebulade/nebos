/* Power off: ACPI S5, then the emulator fallbacks.  See poweroff.c. */
#ifndef POWEROFF_H
#define POWEROFF_H

/* Run the shutdown path.  Returns only when every path failed, so the caller
 * can log the reason. */
void poweroff_do(void);

/* Kernel command entry (`poweroff`, also spawned by the WM menu). */
void program_poweroff_main(const char *arg);

#endif
