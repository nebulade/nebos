/* Whole-file WAV/MP3 decoding with a seek index (see afile.h). */

#include <stdlib.h>
#include <string.h>

#include "minimp3.h"
#include "afile.h"

/* ---- MP3 frame headers ---- */

struct mp3_hdr {
	unsigned int rate;
	unsigned int channels;
	unsigned int samples;   /* per channel */
	unsigned int len;       /* frame bytes */
};

static const unsigned short br_v1l3[16] = {
	0, 32, 40, 48, 56, 64, 80, 96, 112, 128, 160, 192, 224, 256, 320, 0
};
static const unsigned short br_v2l3[16] = {
	0, 8, 16, 24, 32, 40, 48, 56, 64, 80, 96, 112, 128, 144, 160, 0
};
static const unsigned int sr_v1[3] = { 44100, 48000, 32000 };
static const unsigned int sr_v2[3] = { 22050, 24000, 16000 };
static const unsigned int sr_v25[3] = { 11025, 12000, 8000 };

/* Parse one MPEG-1/2/2.5 Layer III frame header at p.  0 on success. */
static int mp3_header(const unsigned char *p, unsigned int avail,
		      struct mp3_hdr *h)
{
	unsigned int b1, b2, b3;
	unsigned int version, layer, br_idx, sr_idx, pad, bitrate;

	if (avail < 4 || p[0] != 0xFF || (p[1] & 0xE0) != 0xE0)
		return -1;
	b1 = p[1];
	b2 = p[2];
	b3 = p[3];
	version = (b1 >> 3) & 3;
	layer = (b1 >> 1) & 3;
	if (version == 1 || layer != 1)       /* reserved version, or not Layer III */
		return -1;
	br_idx = (b2 >> 4) & 0xF;
	sr_idx = (b2 >> 2) & 3;
	pad = (b2 >> 1) & 1;
	if (br_idx == 0 || br_idx == 15 || sr_idx == 3)
		return -1;

	bitrate = (version == 3 ? br_v1l3[br_idx] : br_v2l3[br_idx]) * 1000u;
	h->rate = version == 3 ? sr_v1[sr_idx] :
		  version == 2 ? sr_v2[sr_idx] : sr_v25[sr_idx];
	h->samples = version == 3 ? 1152 : 576;
	h->channels = ((b3 >> 6) & 3) == 3 ? 1 : 2;
	h->len = ((h->samples / 8) * bitrate) / h->rate + pad;
	if (!h->len || h->len > avail)
		return -1;
	return 0;
}

/* ID3v2 header at the start of the file ("ID3" + syncsafe size). */
static unsigned int id3_skip(const unsigned char *d, unsigned int len)
{
	if (len < 10 || d[0] != 'I' || d[1] != 'D' || d[2] != '3')
		return 0;
	return 10u + ((unsigned int)(d[6] & 0x7F) << 21) +
	       ((unsigned int)(d[7] & 0x7F) << 14) +
	       ((unsigned int)(d[8] & 0x7F) << 7) + (unsigned int)(d[9] & 0x7F);
}

static int idx_push(struct afile *f, unsigned int byte, unsigned int frame)
{
	struct afile_idx *n;

	if (f->nidx && f->nidx < 4096 && f->idx[f->nidx - 1].frame == frame)
		return 0;
	if ((f->nidx & 31) == 0) {
		/* Grow in 32-entry steps; 4096 entries is over an hour. */
		n = (struct afile_idx *)realloc(f->idx,
				(f->nidx + 32) * sizeof(*n));
		if (!n)
			return -1;
		f->idx = n;
	}
	f->idx[f->nidx].byte = byte;
	f->idx[f->nidx].frame = frame;
	f->nidx++;
	return 0;
}

/* ---- WAV ---- */

static unsigned int rd32(const unsigned char *p)
{
	return (unsigned int)p[0] | ((unsigned int)p[1] << 8) |
	       ((unsigned int)p[2] << 16) | ((unsigned int)p[3] << 24);
}

static unsigned int rd16(const unsigned char *p)
{
	return (unsigned int)p[0] | ((unsigned int)p[1] << 8);
}

static int open_wav(struct afile *f)
{
	unsigned int pos = 12, fmt = 0, ch = 0, rate = 0, bits = 0;
	unsigned int pcm = 0, pcm_len = 0;

	if (f->len < 12 || memcmp(f->data, "RIFF", 4) ||
	    memcmp(f->data + 8, "WAVE", 4))
		return -1;
	while (pos + 8 <= f->len) {
		unsigned int id = rd32(f->data + pos);
		unsigned int sz = rd32(f->data + pos + 4);
		const unsigned char *body = f->data + pos + 8;

		if (pos + 8 + sz > f->len)
			sz = f->len - pos - 8;
		if (id == 0x20746D66u /* "fmt " */ && sz >= 16) {
			fmt = rd16(body);
			ch = rd16(body + 2);
			rate = rd32(body + 4);
			bits = rd16(body + 14);
		} else if (id == 0x61746164u /* "data" */) {
			pcm = pos + 8;
			pcm_len = sz;
		}
		pos += 8 + sz + (sz & 1);
	}
	if (fmt != 1 || (ch != 1 && ch != 2) || !rate ||
	    (bits != 8 && bits != 16) || !pcm_len)
		return -1;
	f->kind = AFILE_WAV;
	f->rate = rate;
	f->channels = ch;
	f->bits = bits;
	f->pcm_off = pcm;
	f->pcm_len = pcm_len;
	f->total_frames = pcm_len / (ch * (bits / 8));
	f->wav_frame = 0;
	return 0;
}

static int wav_read(struct afile *f, short *dst, unsigned int max_frames)
{
	unsigned int bpf = f->channels * (f->bits / 8);
	unsigned int n = f->total_frames - f->wav_frame;
	unsigned int i;
	const unsigned char *p;

	if (n > max_frames)
		n = max_frames;
	if (!n)
		return 0;
	p = f->data + f->pcm_off + f->wav_frame * bpf;
	if (f->bits == 16) {
		for (i = 0; i < n * f->channels; i++)
			dst[i] = (short)(p[i * 2] | (p[i * 2 + 1] << 8));
	} else {
		for (i = 0; i < n * f->channels; i++)
			dst[i] = (short)(((int)p[i] - 128) << 8);
	}
	f->wav_frame += n;
	return (int)n;
}

/* ---- MP3 ---- */

static int open_mp3(struct afile *f)
{
	unsigned int pos = id3_skip(f->data, f->len);
	unsigned int frame = 0, since = 0;
	unsigned int rate = 0, ch = 0;

	while (pos + 4 <= f->len) {
		struct mp3_hdr h;

		if (mp3_header(f->data + pos, f->len - pos, &h) != 0) {
			/* Resync: tags and padding between frames. */
			pos++;
			continue;
		}
		if (!rate) {
			rate = h.rate;
			ch = h.channels;
		}
		if (!f->nidx || since >= rate) {
			if (idx_push(f, pos, frame) != 0)
				return -1;
			since = 0;
		}
		frame += h.samples;
		since += h.samples;
		pos += h.len;
	}
	if (!f->nidx || !frame)
		return -1;
	f->kind = AFILE_MP3;
	f->rate = rate;
	f->channels = ch;
	f->total_frames = frame;
	f->loop_pos = f->idx[0].byte;
	f->pos = f->loop_pos;
	f->frame_pos = 0;
	f->dec = malloc(sizeof(mp3dec_t));
	if (!f->dec)
		return -1;
	mp3dec_init((mp3dec_t *)f->dec);
	return 0;
}

static int mp3_read(struct afile *f, short *dst, unsigned int max_frames)
{
	static mp3d_sample_t frame[MINIMP3_MAX_SAMPLES_PER_FRAME];
	mp3dec_t *dec = (mp3dec_t *)f->dec;
	mp3dec_frame_info_t info;
	int n;

	for (;;) {
		if (f->pos + 4 > f->len)
			return 0;
		n = mp3dec_decode_frame(dec, f->data + f->pos,
					(int)(f->len - f->pos), frame, &info);
		if (!info.frame_bytes)
			return 0;
		f->pos += (unsigned int)info.frame_bytes;
		if (!n)
			continue;      /* ID3/Xing/Info frame */
		f->rate = (unsigned int)info.hz;
		f->channels = (unsigned int)info.channels;
		if (n > (int)max_frames)
			n = (int)max_frames;
		memcpy(dst, frame, (size_t)n * f->channels * sizeof(short));
		f->frame_pos += (unsigned int)n;
		return n;
	}
}

/* ---- public ---- */

int afile_open(struct afile *f, const unsigned char *data, unsigned int len)
{
	memset(f, 0, sizeof(*f));
	f->data = data;
	f->len = len;
	if (len >= 12 && !memcmp(data, "RIFF", 4) &&
	    !memcmp(data + 8, "WAVE", 4))
		return open_wav(f);
	if (open_mp3(f) == 0)
		return 0;
	afile_close(f);
	return -1;
}

int afile_read(struct afile *f, short *dst, unsigned int max_frames)
{
	if (f->kind == AFILE_WAV)
		return wav_read(f, dst, max_frames);
	if (f->kind == AFILE_MP3)
		return mp3_read(f, dst, max_frames);
	return -1;
}

int afile_seek(struct afile *f, unsigned int frame)
{
	if (f->kind == AFILE_WAV) {
		if (frame > f->total_frames)
			frame = f->total_frames;
		f->wav_frame = frame;
		return 0;
	}
	if (f->kind != AFILE_MP3)
		return -1;
	if (frame > f->total_frames)
		frame = f->total_frames;
	{
		unsigned int i = 0;
		mp3dec_t *dec = (mp3dec_t *)f->dec;

		/* The newest index entry at or before the target. */
		while (i + 1 < f->nidx && f->idx[i + 1].frame <= frame)
			i++;
		f->loop_pos = f->idx[i].byte;
		f->pos = f->loop_pos;
		f->frame_pos = f->idx[i].frame;
		mp3dec_init(dec);
		/* Decode forward until the target falls in the next frame. */
		while (f->frame_pos + AFILE_MAX_FRAME <= frame) {
			short tmp[MINIMP3_MAX_SAMPLES_PER_FRAME];
			int n = mp3_read(f, tmp, AFILE_MAX_FRAME);

			if (n <= 0)
				break;
		}
	}
	return 0;
}

void afile_close(struct afile *f)
{
	if (!f)
		return;
	free(f->dec);
	free(f->idx);
	f->dec = 0;
	f->idx = 0;
	f->nidx = 0;
}

unsigned int afile_seconds(unsigned int frames, unsigned int rate)
{
	return rate ? frames / rate : 0;
}
