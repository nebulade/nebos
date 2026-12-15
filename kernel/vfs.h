/* Virtual filesystem: filesystems mounted under `/`.  Two implementations:
 * FAT on block devices (probed by vfs_mount_all) and the read-only ramfs
 * backed by the command pack (ramfs.c, mounted at /ramfs). */
#ifndef VFS_H
#define VFS_H

#include "blkdev.h"
#include "fat.h"
#include "syscall.h"

/* Largest file the shell will load from a filesystem into a kernel buffer.
 * The buffer is allocated from the kernel heap (not a static BSS array), so a
 * large ELF on a FAT mount can be spawned without moving the low-memory wall. */
#define VFS_FILE_MAX (2u * 1024u * 1024u)

struct vfs_mount;
struct fs_ops;
struct ext_fs;

struct vfs_file {
	const void *data;
	unsigned int size;
};

/* Open file handles (SYS_OPEN/READ/WRITE/SEEK/...).  A handle is a cursor
 * into one file: the mount slot and its generation identify the filesystem,
 * `pos` is the implicit read/write position, `flags` keeps the access mode
 * and append/creation flags, and the union holds whatever the backend needs
 * to identify the file and continue sequential I/O without re-resolving the
 * path.  Handles live in a per-process table (VFS_FD_MAX entries), are not
 * inherited by children, and die with the process. */
#define VFS_FD_MAX 16
#define VFS_FD_FREE 0xFFFFFFFFu

struct vfs_handle {
	unsigned int mount;     /* index into vfs_mounts, or VFS_FD_FREE */
	unsigned int gen;       /* mount generation at open (remount/share rewrite) */
	unsigned int pos;       /* current implicit file position */
	unsigned int size;
	unsigned int is_dir;
	unsigned int flags;     /* SYS_O_* at open */
	union {
		struct fat_handle fat;
		struct {
			unsigned int ino;
		} ext;
		struct {
			const void *data;       /* borrowed pointer (ramfs) */
		} ram;
		struct {
			unsigned int id;        /* stable entry id (/share) */
		} share;
	} u;
};

/* One directory entry.  `name` is the raw 8.3 field for short-only FAT
 * entries (space padded, `raw_83` set) or the plain file name for VFAT
 * long-name entries and the name-string filesystems (up to 255 bytes). */
struct vfs_dirent {
	char name[256];
	unsigned int size;
	unsigned int is_dir;
	unsigned int raw_83;
};

/* Per-filesystem error codes (0 = success; the read/list calls additionally
 * return positive byte/entry counts).  Mapped to SYS_E* by sys_fs.c. */
#define VFS_EIO    (-1)
#define VFS_ENOENT (-2)
#define VFS_EINVAL (-3)
#define VFS_EROFS  (-4)
#define VFS_ENOSPC (-5)
#define VFS_ESTALE (-6)   /* the mount was remounted/changed under the handle */
#define VFS_EEXIST (-7)
#define VFS_EISDIR (-8)
#define VFS_ENOTDIR (-9)
#define VFS_EFBIG  (-10)
#define VFS_EBADF  (-11)

/* Per-filesystem operations.  Paths are relative to the mount (no leading
 * '/'); "" is the mount root.  Implementations never print; list_dir returns
 * 1 (entry filled), 0 (end) or a negative VFS_E*. */
struct fs_ops {
	int raw_83;   /* dirent names are raw 8.3 (FAT) and need display fixing */
	int (*read_file)(struct vfs_mount *m, const char *path,
			 void *buf, unsigned int max);
	int (*load_file)(struct vfs_mount *m, const char *path,
			 struct vfs_file *out);
	void (*release_file)(struct vfs_mount *m, struct vfs_file *f);
	int (*stat)(struct vfs_mount *m, const char *path,
		    unsigned int *size, int *is_dir);
	/* Open/read/write/truncate/close for the fd API.  open() resolves the
	 * path, applies create/exclusive semantics from the SYS_O_* flags and
	 * fills size/is_dir/u; read() and write() act at an absolute offset
	 * and may update the handle's backend cursor and size; truncate()
	 * changes size; fstat() refreshes size/is_dir from the backend;
	 * close() releases any backend state. */
	int (*open)(struct vfs_mount *m, const char *path, unsigned int flags,
		    struct vfs_handle *h);
	int (*read)(struct vfs_mount *m, struct vfs_handle *h,
		    unsigned int off, void *buf, unsigned int len);
	int (*write)(struct vfs_mount *m, struct vfs_handle *h,
		     unsigned int off, const void *buf, unsigned int len);
	int (*truncate)(struct vfs_mount *m, struct vfs_handle *h,
			unsigned int size);
	int (*fstat)(struct vfs_mount *m, struct vfs_handle *h,
		     unsigned int *size, int *is_dir);
	void (*close)(struct vfs_mount *m, struct vfs_handle *h);
	int (*write_file)(struct vfs_mount *m, const char *path,
			  const void *buf, unsigned int len);
	int (*unlink)(struct vfs_mount *m, const char *path);
	int (*mkdir)(struct vfs_mount *m, const char *path);
	int (*rmdir)(struct vfs_mount *m, const char *path);
	int (*rename)(struct vfs_mount *m, const char *from, const char *to);
	int (*list_dir)(struct vfs_mount *m, const char *path,
			unsigned int index, struct vfs_dirent *out);
};

typedef struct vfs_mount {
	char name[16];
	char dev[16];                /* block device name for pN mounts */
	char key[16];                /* default name (mount-policy key) */
	const struct fs_ops *ops;
	int mounted;
	int ro;
	unsigned int gen;            /* bumped on (re)mount and share mutation */
	fat_fs_t fs;                 /* FAT mounts only */
	struct ext_fs *ext;          /* ext2/3/4 mounts only */
	unsigned int total_sectors;  /* for the mount listing */
	char type[8];                /* "FAT12"/"FAT16"/"FAT32"/"ext4"/"ramfs" */
	char label[17];              /* FAT 8.3 or ext 16-byte volume name */
} vfs_mount_t;

#define VFS_MAX_MOUNTS 24
#define VFS_PATH_MAX   256
extern vfs_mount_t vfs_mounts[VFS_MAX_MOUNTS];
extern unsigned int vfs_mount_count;

/* Scan devices and mount all detected FAT filesystems.  The ramfs/share
 * mounts are kept available throughout the scan; file syscalls that run on
 * another CPU wait until it completes (see vfs_scan_busy).  skip_usb defers
 * BLK_USB devices to vfs_mount_usb(), so a slow card reader cannot hold up
 * the boot scan or the other volumes. */
void vfs_mount_all(int skip_usb);
/* Mount the USB block devices registered by the boot scan, appending to the
 * existing table.  Runs after the boot scan window has closed; safe to call
 * more than once (already-mounted devices are skipped). */
void vfs_mount_usb(void);
/* Re-mount only one block device after it was formatted. */
void vfs_remount_device(blk_dev_t *d);

/* Mount policies (SYS_MOUNT_CTL): per-volume mount point name, read-only and
 * "do not mount", keyed by the default mount name ("ide0p1").  mount_one()
 * applies them on every (re)scan.  vfs_policy_set() validates and stores
 * one (an empty policy deletes it) and remounts its device; -1 on a bad
 * policy, an unknown device or a full table.  The caller holds the fs
 * section (sys_fs_enter).  vfs_policy_get() copies entry `index`. */
struct sys_mount_policy;
int vfs_policy_set(const struct sys_mount_policy *p);
int vfs_policy_get(unsigned int index, struct sys_mount_policy *out);

/* Set while vfs_mount_all() owns the mount table and the FAT sector buffer.
 * sys_fs.c waits for it; the owner (the calling `storage` syscall) is exempt. */
extern volatile int vfs_scan_busy;
extern volatile unsigned int vfs_scan_owner_pid;

/* 1 for the RAM-backed mounts (/ramfs, /share).  They are re-added first and
 * stay valid while a rescan sleeps, so their file operations do not wait. */
int vfs_mount_is_ram(const vfs_mount_t *m);

/* Called from the wait loops of the storage probes (floppy, ATA, AHCI,
 * SDHCI).  When the scan belongs to a sleepable process (the `storage`
 * command) it sleeps for `ms` instead of spinning, which drops the BKL so
 * the WM and other processes keep running; at boot (idle context) and in
 * normal I/O it is a no-op and the caller keeps busy-waiting. */
int vfs_scan_relax(unsigned int ms);
/* For a driver wait loop that started at tick t0: once it has waited 2 ms
 * or more, relax (sleep 1 ms) if a sleepable rescan owns the disks.  Fast
 * handshakes and normal I/O never sleep. */
void vfs_scan_poll(unsigned int t0);

/* Mount the command pack (ramfs) at /ramfs; no-op when no pack is loaded. */
void vfs_mount_ramfs(void);

/* Mount the writable in-memory /share store (no-op if it cannot be set up). */
void vfs_mount_share(void);

/* Update the ramfs mount's reported size after ramfs_replace(). */
void vfs_refresh_ramfs(void);

/* Find a mount by name (NULL if not found). */
vfs_mount_t *vfs_find(const char *name);

/* Print the mount list (for `ls /`). */
void vfs_list_root(void);

/* Resolve an absolute path "/<mount>/<path>" into the mount and a normalized
 * path relative to it ("" for the mount root) in the caller's buffer.  `.`
 * components are dropped, repeated slashes collapsed and a trailing slash
 * removed, so directory paths from Tab completion ("/ramfs/bin/") work.
 * Returns 0 or -1 (bad path / unknown mount). */
int vfs_resolve(const char *path, struct vfs_mount **m,
		char *rel_path, unsigned int rel_size);

/* Load a whole file (borrowed pointer for ramfs, the static buffer for FAT);
 * release it with vfs_release_file() after use. */
int vfs_load_file(const char *path, struct vfs_file *out,
		  struct vfs_mount **m_out);
void vfs_release_file(struct vfs_mount *m, struct vfs_file *f);

/* ---- open file handles (SYS_OPEN/READ/PREAD/SEEK/CLOSE/FSTAT) ----
 * vfs_open_handle() resolves `rel` inside a mount the caller already picked
 * (sys_fs.c does the path resolution) and records the mount generation.
 * vfs_read_handle() validates that generation again on every call, so a
 * remount, format or /share rewrite between two chunks fails with
 * VFS_ESTALE instead of reading through a stale mount.  The caller holds the
 * fs section (sys_fs_enter) around each call. */
int vfs_open_handle(struct vfs_handle *h, struct vfs_mount *m,
		    const char *rel, unsigned int flags);
int vfs_read_handle(struct vfs_handle *h, unsigned int off, void *buf,
		    unsigned int len);
int vfs_write_handle(struct vfs_handle *h, unsigned int off,
		     const void *buf, unsigned int len);
int vfs_truncate_handle(struct vfs_handle *h, unsigned int size);
int vfs_stat_handle(struct vfs_handle *h, unsigned int *size, int *is_dir);
void vfs_close_handle(struct vfs_handle *h);
/* 1 when the handle's mount is still the one it was opened on. */
int vfs_handle_valid(const struct vfs_handle *h);
/* Invalidate every handle on a mount (bumped generation). */
void vfs_mount_changed(struct vfs_mount *m);

/* Convenience wrappers for the shell and completion. */
int vfs_stat(const char *path, unsigned int *size, int *is_dir);
int vfs_list_dir(const char *path, unsigned int index, struct vfs_dirent *out);

/* Join `arg` onto `cwd` (arg may be absolute or relative) and normalize the
 * result into `out` as an absolute VFS path. "." and duplicate slashes are
 * dropped; ".." pops the previous component (popping the mount name yields
 * "/", and ".." at "/" stays "/"). Returns 0 on success, -1 if it doesn't fit. */
int vfs_join_path(const char *cwd, const char *arg, char *out, unsigned int out_size);

/* After a failed vfs_resolve, returns 1 if the path's first component names a
 * known block device (i.e. it exists but has no mounted filesystem). */
int vfs_device_known(const char *path);

/* 1 when the mount is backed by a block device (the FAT driver), 0 for the
 * RAM-backed ramfs/share mounts.  The file service uses this to block only
 * disk filesystems while a destructive format is running. */
int vfs_mount_is_disk(const vfs_mount_t *m);

#endif
