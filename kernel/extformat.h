/* Create a fresh ext4-lite filesystem (1K blocks, extents, no journal,
 * no metadata checksums, no directory index).  This is the writable feature
 * set of kernel/ext.c; Linux mounts it read/write as well. */
#ifndef EXTFORMAT_H
#define EXTFORMAT_H

#include "blkdev.h"

/* Format device d: MBR + one Linux (0x83) partition at LBA 2048, like
 * fat_format_limited().  `limit_sectors` (0 = whole device) caps the
 * partition.  Requires at least an 8 MB partition; a tail group is kept when
 * it can hold its inode table, otherwise the size is rounded down.
 * Returns 0 on success, -1 on error. */
int ext_format_limited(blk_dev_t *d, unsigned int limit_sectors);

/* Format one existing partition region (no MBR changes). */
int ext_format_partition(blk_dev_t *d, unsigned int part_lba,
			 unsigned int sectors);

#endif
