/* Sony Notebook Control (SNC) SMI mailbox and brightness (see snc.c).
 *
 * The VAIO PCG-7D1M's panel backlight is behind the Sony SMM handler, not
 * the Intel display PWM that backlight.c drives on the Chromebook and Yoga:
 * the DSDT's SNY5001 SNC device exposes GBRT/SBRT, which are a two-step
 * command protocol over a shared RAM block at 0x7FEFAB38 plus an SMI on
 * port 0xFE00.  This module reimplements that protocol.
 */
#ifndef SNC_H
#define SNC_H

/* 1 when the SMI mailbox answers a brightness query.  Lazily probed. */
int snc_present(void);

/* Current brightness level, 1..8, or -1 when there is no SNC. */
int snc_brightness_get(void);

/* Set a 1..8 level (clamped).  Returns 0 on success, -1 when there is no
 * SNC or the SMM handler did not answer. */
int snc_brightness_set(int level);

/* Print the mailbox state and one raw query (for `backlight probe`). */
void snc_debug(void);

/* Raw SNC command for bring-up (`backlight snc get|set`): PHSB(cmd, val)
 * when has_val, PHS(cmd) otherwise.  Returns 0 and the mailbox word, -1 when
 * the SMM handler does not answer. */
int snc_raw(unsigned int cmd, int has_val, unsigned int val, unsigned int *out);

#endif
