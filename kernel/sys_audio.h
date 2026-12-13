/* Ring-3 audio service (see sys_audio.c). */
#ifndef SYS_AUDIO_H
#define SYS_AUDIO_H

int sys_audio_ctl(int op, int a1, int a2);
int sys_audio_write(const void *buf, int len);

#endif
