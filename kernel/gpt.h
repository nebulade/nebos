/* Minimal read-only GUID partition table reader.
 *
 * NebOS still installs and boots from an MBR image; GPT support only makes
 * data disks that Linux formatted with GPT visible to the mount scan.  The
 * protective MBR (type 0xEE) is detected first, then the primary GPT header
 * at LBA 1 and its partition entry array.  The header/entry CRCs are not
 * verified; every LBA and length is bounds-checked against the device. */
#ifndef GPT_H
#define GPT_H

#include "blkdev.h"
#include "fatdetect.h"

/* Return 1 when the 512-byte sector 0 is a protective MBR. */
int gpt_detect(const unsigned char *mbr);

/* Fill up to max non-empty GPT partitions.  Returns the count (0 when the
 * header is missing or unusable). */
int gpt_parse(blk_dev_t *d, mbr_part_t *parts, int max);

#endif
