/* EC hotkeys (the Sony VAIO's Fn keys); see hotkey.c. */
#ifndef HOTKEY_H
#define HOTKEY_H

/* Enable the embedded controller's SCI (GPE) and remember its registers.
 * Lazily run by hotkey_poll(); a machine without ACPI or without an EC GPE
 * simply stays inactive. */
void hotkey_init(void);

/* Read and dispatch pending events.  Cheap enough for the kworker's 2 ms
 * housekeeping loop: two I/O port reads when nothing happened, and one EC
 * query per event.  The SCI itself stays masked at the PIC; the status bit
 * latches and is polled here. */
void hotkey_poll(void);

/* Last EC event: the query code (the firmware's _Qxx number) and a count
 * that changes per event.  For `keytest` and diagnostics. */
int hotkey_last(unsigned char *code, unsigned int *seq);

/* Diagnostic dump (GPE status/enable bytes, EC status port, counters) for
 * `backlight probe`. */
void hotkey_debug(void);

#endif
