/* ext2/ext3/ext4 filesystem driver.
 *
 * The on-disk formats share one superblock (magic 0xEF53 at offset 0x438)
 * and inode/directory layout.  ext4 adds 64-byte group descriptors, extent
 * trees and hash-indexed directories; read support handles all three, while
 * writing is limited to the ext4-lite feature set the formatter creates
 * (extents, no journal, no metadata checksum, no directory index).
 *
 * One struct ext_fs holds the parsed superblock and the small per-mount
 * caches; the VFS keeps a pointer to it in vfs_mount_t.  The driver's block
 * buffers and the per-mount state pool are page-allocated (the kernel image
 * must stay below its low-memory wall) and every operation runs in the VFS's
 * non-preemptible filesystem section, so the static state is safe.
 */

#ifndef EXT_H
#define EXT_H

#include "blkdev.h"

#define EXT_NAME_MAX 255

struct fs_ops;
struct ext_fs;

/* Mount the ext2/3/4 filesystem at part_lba (512-byte sectors) into *fs.
 * Returns 0 on success, -1 when there is no valid/usable ext superblock,
 * -2 on a disk read error. */
int ext_mount(blk_dev_t *dev, unsigned int part_lba, struct ext_fs *fs);

/* Per-VFS-mount state slots, indexed by the mount table slot.  Allocated
 * lazily from the frame allocator so the kernel BSS stays small. */
struct ext_fs *ext_pool_slot(unsigned int index);

/* Mount-listing values. */
unsigned int ext_total_sectors(const struct ext_fs *fs);
const char *ext_label(const struct ext_fs *fs);
const char *ext_type_name(const struct ext_fs *fs);

/* 1 when the mounted filesystem can be written (ext4-lite feature set,
 * clean, no journal/checksum/index). */
int ext_is_writable(const struct ext_fs *fs);

/* The VFS operation table. */
extern const struct fs_ops ext_ops;

#endif
