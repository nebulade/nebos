/* afile: whole-file WAV/MP3 decoding with seeking, shared by the CLI `play`
 * and the `player` GUI app.
 *
 * The caller reads the file into memory (SYS_FS_STAT + SYS_READ_FILE) and
 * hands over the buffer; it stays owned by the caller and must outlive the
 * afile.  WAV is RIFF PCM (8/16-bit, mono/stereo); MP3 is vendored minimp3
 * (third_party/minimp3).  Channels are returned as stored (1 or 2) and
 * samples as signed 16-bit little-endian, so a mono file reads as one
 * interleaved value per frame.
 *
 * Seeking is sample-accurate for WAV and frame-accurate for MP3: the open
 * pass walks the MP3 frame headers (no decoding) and records a byte
 * offset/frame pair about once a second, so a seek decodes at most a second
 * of audio to reach the target. */
#ifndef AFILE_H
#define AFILE_H

#define AFILE_WAV 1
#define AFILE_MP3 2

#define AFILE_MAX_FRAME 1152   /* one MP3 frame's samples per channel */

struct afile_idx {
	unsigned int byte;     /* offset of the frame in the file */
	unsigned int frame;    /* first output frame at that offset */
};

struct afile {
	int kind;              /* AFILE_WAV / AFILE_MP3 */
	unsigned int rate;     /* sample rate of the current frame */
	unsigned int channels; /* 1 or 2 */
	unsigned int total_frames;

	const unsigned char *data;  /* caller's buffer, borrowed */
	unsigned int len;

	/* WAV */
	unsigned int pcm_off, pcm_len, bits;
	unsigned int wav_frame;

	/* MP3 */
	void *dec;             /* mp3dec_t * */
	unsigned int pos;      /* next byte to decode */
	unsigned int frame_pos;/* frames produced by the decoder so far */
	struct afile_idx *idx;
	unsigned int nidx;
	unsigned int loop_pos; /* decoder restart offset for the current run */
};

/* Sniff and index `data`.  0 on success, -1 for an unsupported/corrupt file. */
int afile_open(struct afile *f, const unsigned char *data, unsigned int len);

/* Decode into `dst` (interleaved 16-bit).  `dst` must hold at least
 * AFILE_MAX_FRAME * channels shorts (an MP3 frame decodes whole, so passing
 * a smaller max_frames would drop the rest of it); `max_frames` limits a
 * WAV read.  Returns the number of frames (0 = end of file), or -1. */
int afile_read(struct afile *f, short *dst, unsigned int max_frames);

/* Move to `frame` (clamped to the file); 0 on success. */
int afile_seek(struct afile *f, unsigned int frame);

/* Free the decoder and the seek index; the data buffer stays with the caller. */
void afile_close(struct afile *f);

/* Seconds helper (rounded down). */
unsigned int afile_seconds(unsigned int frames, unsigned int rate);

#endif
