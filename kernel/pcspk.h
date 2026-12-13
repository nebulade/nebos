/* PC speaker tone backend: the PIT channel-2 square wave as a last-resort
 * "sound card".  Tone only — there is no PCM path, so a player reports that
 * the machine has no PCM device instead of playing noise. */
#ifndef PCSPK_H
#define PCSPK_H

struct audio_dev;

/* Probe: the speaker has no presence bit, so this always succeeds. */
struct audio_dev *pcspk_dev(void);

/* Square wave on the speaker for `ms` milliseconds (blocks). */
int pcspk_tone(unsigned int hz, unsigned int ms);

/* Stop the speaker (after a kexec/reboot, or a failed play). */
void pcspk_off(void);

#endif
