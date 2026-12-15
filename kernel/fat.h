/* FAT12/16/32 filesystem with subdirectory support and VFAT long names,
 * device-parameterized.  A "directory" is identified by a cluster: 0 = root
 * for FAT12/16, root_cluster (2) = root for FAT32, else a subdirectory's
 * first cluster.  Error conventions: 0 = success, -1 = not found / not ready
 * / full / invalid, -2 = disk I/O error. */

#ifndef FAT_H
#define FAT_H

#include "blkdev.h"
#include "syscall.h"

#define FAT_NAME_MAX 255

typedef enum { FAT_NONE, FAT12, FAT16, FAT32 } fat_type_t;

/* `lfn` is 1 when `name` came from VFAT long-name entries (the name is then
 * already a display name); 0 means it is a plain short entry that the caller
 * should render with u_fat_name(). */
typedef void (*fat_root_callback_t)(const char *name, int is_dir,
				    unsigned int size, int lfn);

typedef struct {
	blk_dev_t *dev;
	unsigned int part_lba;          /* LBA of the filesystem (partition) start */
	fat_type_t type;
	unsigned int bytes_per_sector;
	unsigned int sectors_per_cluster;
	unsigned int reserved;
	unsigned int num_fats;
	unsigned int sec_per_fat;
	unsigned int root_entries;      /* 0 for FAT32 */
	unsigned int root_dir_sectors;
	unsigned int root_cluster;      /* FAT32 root (2); 0 otherwise */
	unsigned int root_start;        /* LBA of root dir (FAT12/16) */
	unsigned int data_start;        /* LBA of first data cluster */
	unsigned int total_sectors;
	unsigned int max_cluster;
	unsigned int next_free;         /* allocation hint (FAT32: from FSInfo) */
	char label[12];                /* trimmed 8.3 volume label + NUL */
	int mounted;
} fat_fs_t;

/* Mount (parse BPB + validate FAT media byte) a filesystem at part_lba on dev.
 * Returns 0 on success, -1 if no valid FAT, -2 on I/O error. */
int fat_mount(blk_dev_t *dev, unsigned int part_lba, fat_fs_t *fs);

/* Iterate a directory (root or subdir), call callback for each entry. */
int fat_list_dir(fat_fs_t *fs, unsigned int dir_cluster, fat_root_callback_t callback);

/* Read a file by name (long or short) in a directory. */
int fat_read_file_in(fat_fs_t *fs, unsigned int dir_cluster, const char *name,
		     void *buf, unsigned int max_len);

/* Open-handle state for the fd API.  The name + parent directory identify the
 * entry; the remaining fields are refreshed from the directory on every
 * operation so two handles to the same file stay coherent. */
struct fat_handle {
	unsigned int dir;
	char name[FAT_NAME_MAX + 1];
	unsigned int first;
	unsigned int size;
	unsigned int cur;       /* read cluster cursor */
	unsigned int cur_off;
	int is_dir;
	/* Cached short directory slot: refresh and updates read/write one
	 * sector instead of walking the whole directory for every chunk. */
	unsigned int entry_lba;
	unsigned int entry_off;
	unsigned char short_name[11];
	unsigned char attr;
	int entry_valid;
	/* Cached chain metadata and sequential write cursor.  Appending a
	 * scan in chunks used to walk the whole cluster chain twice and
	 * allocate one FAT entry at a time from scratch on every write. */
	unsigned int w_first;
	unsigned int w_size;
	unsigned int w_count;
	unsigned int w_last;
	unsigned int w_cur;
	unsigned int w_cur_off;
	int w_valid;
};

/* fd-API error extensions (the older functions use -1/-2 only). */
#define FAT_ENOSPC  (-3)
#define FAT_EEXIST  (-4)
#define FAT_EISDIR  (-5)
#define FAT_ESTALE  (-6)

/* Open (and with SYS_O_CREAT create) a file entry for the fd API. */
int fat_handle_open(fat_fs_t *fs, struct fat_handle *h,
		    unsigned int dir_cluster, const char *name,
		    unsigned int flags);
/* Re-read the directory entry into h (size/first/is_dir). */
int fat_handle_refresh(fat_fs_t *fs, struct fat_handle *h);
int fat_handle_read(fat_fs_t *fs, struct fat_handle *h,
		    unsigned int off, void *buf, unsigned int len);
/* Returns the bytes written (possibly short on ENOSPC), or a negative error
 * (FAT_ENOSPC when nothing could be written). */
int fat_handle_write(fat_fs_t *fs, struct fat_handle *h,
		     unsigned int off, const void *buf, unsigned int len);
int fat_handle_truncate(fat_fs_t *fs, struct fat_handle *h,
			unsigned int size);

/* Resolve one entry for the fd API: first cluster, size and directory flag. */
int fat_open_in(fat_fs_t *fs, unsigned int dir_cluster, const char *name,
		unsigned int *first, unsigned int *size, int *is_dir);

/* Read `len` bytes at file offset `off` from a file opened with
 * fat_open_in().  The caller keeps a cluster cursor (cur, cur_off: the
 * cluster that holds file offset cur_off); it keeps a sequential read from
 * walking the chain again for every chunk.  Returns the byte count, 0 at
 * EOF, or -2 on an I/O error. */
int fat_read_at(fat_fs_t *fs, unsigned int first, unsigned int size,
		unsigned int *cur, unsigned int *cur_off,
		unsigned int off, void *buf, unsigned int len);

/* Write / delete / mkdir / rmdir (FAT12/16/32, with VFAT long names). */
int fat_write_file_in(fat_fs_t *fs, unsigned int dir_cluster, const char *name,
		      const void *buf, unsigned int size);
int fat_delete_file_in(fat_fs_t *fs, unsigned int dir_cluster, const char *name);
int fat_mkdir(fat_fs_t *fs, unsigned int parent_cluster, const char *name);
int fat_rmdir(fat_fs_t *fs, unsigned int parent_cluster, const char *name);
/* Rename or move an entry.  Both paths are relative and the destination
 * parent directory must exist; an existing destination is refused. */
int fat_rename(fat_fs_t *fs, const char *from, const char *to);

/* Resolve a path "a/b/c" into (parent dir cluster, final component name). */
int fat_resolve_path(fat_fs_t *fs, const char *path, unsigned int *dir_cluster,
		     char name[FAT_NAME_MAX + 1]);

/* Resolve a full path (all components directories) to a directory cluster.
 * An empty path resolves to the root. */
int fat_resolve_dir(fat_fs_t *fs, const char *path, unsigned int *dir_cluster);

/* Stat a path: sets *is_dir and *size (file size; 0 for directories).
 * Returns 0, -1 not found, -2 on I/O error. */
int fat_stat(fat_fs_t *fs, const char *path, unsigned int *size, int *is_dir);

#endif
