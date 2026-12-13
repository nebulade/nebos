/* SDL3 audio backend for the Linux harness (see linux/audio.c). */
#ifndef LINUX_AUDIO_H
#define LINUX_AUDIO_H

int linux_audio_ctl(int op, int a1, int a2);
int linux_audio_write(const void *buf, int len);

#endif
