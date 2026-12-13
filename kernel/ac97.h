/* AC'97 codec registers and the codec half shared by the VIA and Intel
 * controllers.  The controller-specific link (VIA's command register at
 * BAR0+0x80, Intel's NAM I/O window) is abstracted by struct ac97_bus. */
#ifndef AC97_H
#define AC97_H

/* AC'97 mixer register numbers (byte offsets in the Intel NAM window). */
#define AC97_RESET              0x00
#define AC97_MASTER_VOL         0x02
#define AC97_HEADPHONE_VOL      0x04
#define AC97_MASTER_MONO_VOL    0x06
#define AC97_PC_BEEP_VOL        0x0a
#define AC97_PHONE_VOL          0x0c
#define AC97_MIC_VOL            0x0e
#define AC97_LINE_IN_VOL        0x10
#define AC97_CD_VOL             0x12
#define AC97_VIDEO_VOL          0x14
#define AC97_AUX_VOL            0x16
#define AC97_PCM_OUT_VOL        0x18
#define AC97_RECORD_SELECT      0x1a
#define AC97_RECORD_GAIN       0x1c
#define AC97_GENERAL_PURPOSE    0x20
#define AC97_3D_CONTROL         0x22
#define AC97_POWERDOWN          0x26
#define AC97_EXT_AUDIO_ID       0x28
#define AC97_EXT_AUDIO_CTRL     0x2a
#define AC97_FRONT_DAC_RATE     0x2c
#define AC97_SURR_DAC_RATE      0x2e
#define AC97_LFE_DAC_RATE       0x30
#define AC97_LR_ADC_RATE        0x32
#define AC97_MIC_ADC_RATE       0x34
#define AC97_SPDIF_CTRL         0x3a
#define AC97_VENDOR_ID1         0x7c
#define AC97_VENDOR_ID2         0x7e

/* Extended Audio ID / Control bits. */
#define AC97_EA_VRA             0x0001
#define AC97_EA_VRM             0x0002

/* Powerdown register bits (all zero = everything on). */
#define AC97_PD_ADC             0x0001
#define AC97_PD_DAC             0x0002
#define AC97_PD_ANL             0x0004
#define AC97_PD_REF             0x0008

/* Volume word: bit 15 mute, 14:8 right, 7:0 left; 5-bit 1.5 dB steps,
 * 0 = 0 dB, 31 = -46.5 dB. */
#define AC97_VOL_MUTE           0x8000
#define AC97_VOL_MAX_ATTEN      31

struct ac97_bus {
	unsigned short (*read)(unsigned char reg);
	void (*write)(unsigned char reg, unsigned short val);
};

/* Reset the codec, enable variable rate, unmute the DAC path and set `hz`. */
void ac97_codec_init(const struct ac97_bus *bus, unsigned int hz);

/* Program the front DAC rate; returns 0 when the codec accepted it. */
int ac97_codec_set_rate(const struct ac97_bus *bus, unsigned int hz);

/* Master + PCM out volume, 0..100. */
void ac97_codec_volume(const struct ac97_bus *bus, unsigned int pct);

/* One-line codec identity (vendor, extended id, rate support) for the log. */
void ac97_codec_print(const struct ac97_bus *bus);

#endif
