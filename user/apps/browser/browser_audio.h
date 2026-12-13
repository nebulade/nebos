/* Ring-3 audio engine for the browser's <audio> elements.
 *
 * One track at a time, because the kernel PCM device has one stream.  The
 * caller (browser.c) resolves the element's source, fetches or reads the
 * bytes and hands them to ba_load(); the engine parses WAV (RIFF PCM 8/16-bit)
 * or MP3 (vendored minimp3), owns the buffer until ba_stop(), and plays it
 * through SYS_AUDIO_CTL/SYS_AUDIO_WRITE.
 *
 * The engine is pull based and non-blocking: ba_pump() runs from the browser
 * main loop, asks the kernel how much of its 128 KiB ring is still queued and
 * decodes/writes only while there is room, so an audio frame never blocks the
 * UI.  The device is opened on play and closed again on pause/stop/end, so a
 * terminal `play` can take it over between tracks.
 *
 * Position comes from the kernel's consumed-byte counter (SYS_AUDIO_INFO
 * `played`), so it follows the real hardware pace even while resampling. */
#ifndef BROWSER_AUDIO_H
#define BROWSER_AUDIO_H

struct ba_info {
	int state;              /* BA_IDLE .. BA_ERROR */
	int loaded;             /* a header was parsed for this node */
	int paused;             /* no PCM stream is running */
	int ended;              /* played to the end (and not looping) */
	int volume;             /* per-element 0..100 */
	int muted;
	unsigned int pos_ms;
	unsigned int dur_ms;
	unsigned int rate;      /* source sample rate */
	unsigned int channels;
	const char *type;       /* "MP3", "WAV" */
	const char *error;      /* NULL when none */
};

enum {
	BA_IDLE = 0,
	BA_READY,
	BA_PLAYING,
	BA_PAUSED,
	BA_ENDED,
	BA_ERROR
};

/* Probe the PCM device once (SYS_AUDIO_CTL INFO); 1 when it can play PCM. */
void ba_init(void);
int  ba_pcm_present(void);

/* The node owning the loaded track, 0 when none. */
unsigned int ba_node(void);
int  ba_loaded(unsigned int node);

/* Parse `data` (malloc'ed by the caller) as WAV or MP3 and adopt it for
 * `node`; the engine owns the buffer and frees it when the track is replaced
 * or stopped (also when parsing fails).  Replaces any previous track.
 * 0 on success, -1 with ba_error() set. */
int  ba_load(unsigned int node, unsigned char *data, unsigned int len,
	     int loop);

/* Start or resume the loaded track.  0 on success (-1 with ba_error()). */
int  ba_play(unsigned int node);
void ba_pause(void);
/* Toggle for a control click: starts a paused/ended track, pauses a playing
 * one; returns the new playing state. */
int  ba_toggle(unsigned int node);
int  ba_seek(unsigned int node, unsigned int ms);
void ba_set_volume(unsigned int node, int vol, int muted);

/* Fill `out` for `node` (state BA_IDLE and paused when it is not the active
 * track).  Returns 1 when the node owns the track. */
int  ba_state(unsigned int node, struct ba_info *out);

/* Decode and queue while the ring has room.  Call from every loop pass. */
void ba_pump(void);

/* Stop, close the device and free the track (navigation, window close). */
void ba_stop(void);

int  ba_playing(void);
/* The engine's last error message, or NULL when there is none (cleared by
 * ba_clear_error() once it has been reported). */
const char *ba_error(void);
void ba_clear_error(void);

#endif
