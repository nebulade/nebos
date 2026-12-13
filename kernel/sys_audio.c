/* Ring-3 audio service: SYS_AUDIO_CTL and SYS_AUDIO_WRITE (see pcm.h).
 * The PCM device is owned by the process that opened it, so the calls here
 * only need the caller's pid and a user-range check. */

#include "paging.h"
#include "pcm.h"
#include "process.h"
#include "sys_audio.h"
#include "syscall.h"

int sys_audio_ctl(int op, int a1, int a2)
{
	unsigned int pid = current_proc()->pid;
	unsigned int cr3 = current_proc()->cr3;

	(void)a2;
	switch (op) {
	case SYS_AUDIO_INFO:
		if (!paging_user_range_ok(cr3, (unsigned int)a1,
					  sizeof(struct sys_audio_info), 1))
			return -1;
		return pcm_info((struct sys_audio_info *)a1);
	case SYS_AUDIO_OPEN:
		return pcm_open(pid, (unsigned int)a1);
	case SYS_AUDIO_SET_RATE:
		return pcm_open(pid, (unsigned int)a1);
	case SYS_AUDIO_VOLUME:
		return pcm_volume(a1);
	case SYS_AUDIO_STOP:
		return pcm_stop(pid);
	case SYS_AUDIO_CLOSE:
		pcm_close(pid);
		return 0;
	case SYS_AUDIO_TONE: {
		struct sys_audio_tone tone;

		if (!paging_user_range_ok(cr3, (unsigned int)a1, sizeof(tone), 0))
			return -1;
		tone.hz = ((const struct sys_audio_tone *)a1)->hz;
		tone.ms = ((const struct sys_audio_tone *)a1)->ms;
		return pcm_tone(pid, tone.hz, tone.ms);
	}
	}
	return SYS_EINVAL;
}

int sys_audio_write(const void *buf, int len)
{
	unsigned int pid = current_proc()->pid;

	if (len <= 0)
		return 0;
	if (!paging_user_range_ok(current_proc()->cr3, (unsigned int)buf,
				  (unsigned int)len, 0))
		return SYS_EINVAL;
	return pcm_write_user(pid, buf, (unsigned int)len);
}
