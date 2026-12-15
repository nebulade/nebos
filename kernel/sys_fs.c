/* File service for ring-3 commands (see syscall.h for the ABI).
 *
 * Filesystem-agnostic: paths resolve through the VFS (vfs.c), so FAT volumes
 * and the ramfs behave the same.  Two properties shape how these run:
 *   - the FAT driver keeps state in static buffers, so no other process may
 *     run its code concurrently;
 *   - the floppy driver waits for IRQ6, so interrupts must stay enabled.
 * So instead of a lock we disable preemption for the duration: the scheduler
 * will not switch away from the running process while the count is set.
 * That keeps each operation atomic (and immune to Ctrl+C killing the process
 * mid-write) at the cost of a brief stall during disk I/O.  Buffers point
 * into the caller's address space, which is also the active one during the
 * syscall, so no copy in/out is needed.
 *
 * A destructive `format` runs as a kernel thread without the BKL and sets
 * format_busy while it rewrites a disk.  Disk-backed mounts wait for it;
 * the RAM-backed mounts (/ramfs, /share) do not, so the WM's periodic
 * /share stats write and the terminal keep running during a format. */

#include "syscall.h"
#include "fatformat.h"
#include "kmalloc.h"
#include "paging.h"
#include "process.h"
#include "timer.h"
#include "usbmsc.h"
#include "vfs.h"

/* Wait for a destructive format while its filesystem is half-written.
 * Sleeping drops the BKL so the formatter can finish. */
static void fs_format_wait(void)
{
	while (format_busy && current_proc()->pid != format_owner_pid) {
		if (!process_is_alive(format_owner_pid)) {
			format_target[0] = '\0';
			format_busy = 0;
			break;
		}
		process_sleep_ms(10);
	}
}

/* Only the device being formatted is unavailable.  A mount on another disk
 * (the usual /data volume while a USB stick is formatted) keeps working
 * instead of freezing the app that opens it. */
static void fs_format_wait_dev(const char *dev)
{
	while (format_busy && current_proc()->pid != format_owner_pid) {
		if (!format_target_matches(dev))
			return;
		if (!process_is_alive(format_owner_pid)) {
			format_target[0] = '\0';
			format_busy = 0;
			break;
		}
		process_sleep_ms(10);
	}
}

static void fs_format_wait_mount(const struct vfs_mount *m)
{
	fs_format_wait_dev(m ? m->dev : 0);
}

/* A boot-time `storage` scan (or a concurrent storage command) is rebuilding
 * the mount table and reading through the FAT static buffers.  Wait for it
 * instead of racing. */
static void fs_scan_wait(void)
{
	while (vfs_scan_busy && current_proc()->pid != vfs_scan_owner_pid) {
		if (vfs_scan_owner_pid && !process_is_alive(vfs_scan_owner_pid)) {
			vfs_scan_busy = 0;
			break;
		}
		process_sleep_ms(10);
	}
}

static int fs_resolve(const char *path, struct vfs_mount **m,
		      char *rel, unsigned int rel_size);

/* The disk may need its IRQ (floppy), and the FAT driver's static state must
 * not be preempted in the middle of an operation. */static void fs_preempt_enter(void)
{
	struct process *p = current_proc();
	unsigned int f;

	/* Remember the caller's interrupt state: a syscall runs with IF clear
	 * and expects it back, while a kernel thread (the boot storage scan,
	 * ELF spawns) must keep running with interrupts enabled. */
	__asm__ volatile ("pushfl; popl %0" : "=r"(f));
	if (p)
		p->fs_if = f;
	preempt_disable();
	__asm__ volatile ("sti");
}

void sys_fs_enter(void)
{
	/* Used by disk-touching services (the storage scan, ELF loads): wait
	 * for a format and a mount-table rebuild, then take the non-
	 * preemptible section. */
	fs_format_wait();
	fs_scan_wait();
	fs_preempt_enter();
}

/* sys_fs_enter() for an ELF load: a RAM-backed path (the usual
 * /ramfs/bin/<cmd>) neither waits for a rescan nor for a format, so the WM
 * and terminals can launch commands while `storage` probes the disks. */
void sys_fs_enter_path(const char *path)
{
	struct vfs_mount *m;
	char rel[VFS_PATH_MAX];

	if (path && fs_resolve(path, &m, rel, sizeof(rel)) == 0) {
		if (!vfs_mount_is_ram(m)) {
			fs_format_wait_mount(m);
			fs_scan_wait();
		}
	} else {
		/* An unresolved path may be the device being remounted. */
		fs_format_wait();
		fs_scan_wait();
	}
	fs_preempt_enter();
}

/* The `storage` rescan: wait for a format or another scan, but do NOT
 * disable preemption.  The scan publishes vfs_scan_busy (disk file
 * operations wait for it) and its probes sleep through vfs_scan_relax(),
 * so the rest of the system keeps running while the disks are probed. */
void sys_fs_scan(void)
{
	fs_format_wait();
	fs_scan_wait();
	__asm__ volatile ("sti");
	vfs_mount_all(0);
	__asm__ volatile ("cli");
}

void sys_fs_exit(void)
{
	struct process *p = current_proc();

	if (p && (p->fs_if & 0x200u))
		__asm__ volatile ("sti");
	else
		__asm__ volatile ("cli");
	preempt_enable();
}

static int sys_err(int vfs_err)
{
	switch (vfs_err) {
	case VFS_EIO:    return SYS_EIO;
	case VFS_ENOENT: return SYS_ENOENT;
	case VFS_EROFS:  return SYS_EROFS;
	case VFS_ENOSPC: return SYS_ENOSPC;
	case VFS_ESTALE: return SYS_ESTALE;
	case VFS_EEXIST: return SYS_EEXIST;
	case VFS_EISDIR: return SYS_EISDIR;
	case VFS_ENOTDIR: return SYS_ENOTDIR;
	case VFS_EFBIG:  return SYS_EFBIG;
	case VFS_EBADF:  return SYS_EBADF;
	default:         return SYS_EINVAL;
	}
}

/* Resolve an absolute path to (mount, relative path); returns 0 or a SYS_E*
 * code (mirrors the old "no such device" vs "no filesystem" distinction). */
static int fs_resolve(const char *path, struct vfs_mount **m,
		      char *rel, unsigned int rel_size)
{
	char abs[VFS_PATH_MAX * 2];

	if (!path)
		return SYS_ENODEV;

	/* Relative paths resolve against the calling process's cwd (inherited
	 * from the terminal that spawned it); "" means the cwd itself. */
	if (path[0] != '/') {
		if (vfs_join_path(current_proc()->cwd, path, abs, sizeof(abs)) != 0)
			return SYS_EINVAL;
		path = abs;
	}
	if (path[0] == '/' && path[1] == '\0')
		path = "/";     /* the root listing goes through vfs_resolve below */
	if (vfs_resolve(path, m, rel, rel_size) != 0)
		return vfs_device_known(path) ? SYS_ENOFS : SYS_ENODEV;
	return 0;
}

/* Resolve and enter the non-preemptible section for one path operation.
 * Disk-backed mounts wait for a running format; the RAM mounts do not. */
static int sys_fs_begin(const char *path, struct vfs_mount **m,
			char *rel, unsigned int rel_size)
{
	int r;

	/* /ramfs and /share are re-added first by a rescan and stay valid
	 * while it sleeps: only disk paths (and paths that do not resolve
	 * yet, which may be a disk being re-mounted) wait for the scan. */
	r = fs_resolve(path, m, rel, rel_size);
	if (vfs_scan_busy && (r != 0 || !vfs_mount_is_ram(*m))) {
		fs_scan_wait();
		r = fs_resolve(path, m, rel, rel_size);
	}
	if (r != 0)
		return r;
	if (vfs_mount_is_disk(*m)) {
		fs_format_wait_mount(*m);
		/* The mount table (or the mount slot) may have been rebuilt
		 * while sleeping; resolve again before using it. */
		r = fs_resolve(path, m, rel, rel_size);
		if (r != 0)
			return r;
	}
	fs_preempt_enter();
	return 0;
}

/* sys_fs_begin() for a modifying operation: a read-only mount (the ramfs,
 * or a volume with the SYS_MOUNT_RO policy) refuses it up front. */
static int sys_fs_begin_w(const char *path, struct vfs_mount **m,
			  char *rel, unsigned int rel_size)
{
	int r = sys_fs_begin(path, m, rel, rel_size);

	if (r == 0 && (*m)->ro) {
		sys_fs_exit();
		return SYS_EROFS;
	}
	return r;
}

int sys_read_file(const char *path, void *buf, unsigned int max)
{
	struct vfs_mount *m;
	char rel[VFS_PATH_MAX];
	int r = sys_fs_begin(path, &m, rel, sizeof(rel));

	if (r != 0)
		return r;
	r = m->ops->read_file(m, rel, buf, max);
	if (r < 0)
		r = sys_err(r);
	sys_fs_exit();
	return r;
}

/* ---- open file handles (SYS_OPEN/READ/WRITE/SEEK/CLOSE/FSTAT/...) ---- */

static struct vfs_handle *fd_table(int create)
{
	struct process *p = current_proc();
	struct vfs_handle *t;
	unsigned int i;

	if (!p)
		return 0;
	t = p->fds;
	if (!t && create) {
		t = (struct vfs_handle *)kmalloc(VFS_FD_MAX * sizeof(*t));
		if (!t)
			return 0;
		for (i = 0; i < VFS_FD_MAX; i++)
			t[i].mount = VFS_FD_FREE;
		p->fds = t;
	}
	return t;
}

static struct vfs_handle *fd_lookup(int fd)
{
	struct vfs_handle *t = fd_table(0);

	if (!t || fd < 0 || fd >= VFS_FD_MAX || t[fd].mount == VFS_FD_FREE)
		return 0;
	return &t[fd];
}

int sys_open(const char *path, unsigned int flags)
{
	struct vfs_mount *m;
	struct vfs_handle *t;
	char rel[VFS_PATH_MAX];
	unsigned int i;
	int r;

	if (!path)
		return SYS_EINVAL;
	t = fd_table(1);
	if (!t)
		return SYS_EINVAL;
	for (i = 0; i < VFS_FD_MAX; i++)
		if (t[i].mount == VFS_FD_FREE)
			break;
	if (i >= VFS_FD_MAX)
		return SYS_EINVAL;
	r = sys_fs_begin(path, &m, rel, sizeof(rel));
	if (r != 0)
		return r;
	r = vfs_open_handle(&t[i], m, rel, flags);
	sys_fs_exit();
	if (r != 0)
		return sys_err(r);
	return (int)i;
}

/* One short syscall per call, so a chunked reader/writer bounds how long the
 * BKL can be held.  `off` is the absolute file offset. */
static int read_handle_at(struct vfs_handle *h, unsigned int off, void *buf,
			  unsigned int len)
{
	int r;

	if (!paging_user_range_ok(current_proc()->cr3, (unsigned int)buf,
				  len, 1))
		return SYS_EINVAL;
	sys_fs_enter();
	r = vfs_read_handle(h, off, buf, len);
	sys_fs_exit();
	if (r < 0)
		return sys_err(r);
	return r;
}

int sys_read(int fd, void *buf, unsigned int len)
{
	struct vfs_handle *h = fd_lookup(fd);
	int r;

	if (!h)
		return SYS_EBADF;
	if (!len)
		return 0;
	r = read_handle_at(h, h->pos, buf, len);
	if (r > 0)
		h->pos += (unsigned int)r;
	return r;
}

int sys_write(int fd, const void *buf, unsigned int len)
{
	struct vfs_handle *h = fd_lookup(fd);
	unsigned int off;
	int r;

	if (!h)
		return SYS_EBADF;
	if (!len)
		return 0;
	if (!paging_user_range_ok(current_proc()->cr3, (unsigned int)buf,
				  len, 0))
		return SYS_EINVAL;
	sys_fs_enter();
	if (!vfs_handle_valid(h)) {
		r = SYS_ESTALE;
	} else {
		off = h->pos;
		if (h->flags & SYS_O_APPEND) {
			unsigned int size = 0;
			int sr = vfs_stat_handle(h, &size, 0);

			if (sr != 0) {
				r = sys_err(sr);
				goto write_out;
			}
			off = size;
			h->pos = size;
		}
		r = vfs_write_handle(h, off, buf, len);
		if (r < 0) {
			r = sys_err(r);
		} else if (r > 0) {
			h->pos = off + (unsigned int)r;
		}
	}
write_out:
	sys_fs_exit();
	return r;
}

static int rw_request(const struct sys_rw *in, int write)
{
	struct process *p = current_proc();
	struct sys_rw req;
	struct vfs_handle *h;
	int r;

	if (!p || !in)
		return SYS_EINVAL;
	if (!paging_user_range_ok(p->cr3, (unsigned int)in, sizeof(req), 0))
		return SYS_EINVAL;
	req.fd = in->fd;
	req.buf = in->buf;
	req.len = in->len;
	req.off = in->off;
	if (!req.len)
		return 0;
	if (!paging_user_range_ok(p->cr3, (unsigned int)req.buf, req.len,
				  write ? 0 : 1))
		return SYS_EINVAL;
	h = fd_lookup(req.fd);
	if (!h)
		return SYS_EBADF;
	sys_fs_enter();
	if (write)
		r = vfs_write_handle(h, req.off, req.buf, req.len);
	else
		r = vfs_read_handle(h, req.off, req.buf, req.len);
	sys_fs_exit();
	if (r < 0)
		return sys_err(r);
	return r;
}

int sys_pread(const struct sys_rw *in)
{
	return rw_request(in, 0);
}

int sys_pwrite(const struct sys_rw *in)
{
	return rw_request(in, 1);
}

int sys_seek(int fd, int off, int whence)
{
	struct vfs_handle *h = fd_lookup(fd);
	long long np;

	if (!h)
		return SYS_EBADF;
	if (whence == SYS_SEEK_SET)
		np = off;
	else if (whence == SYS_SEEK_CUR)
		np = (long long)h->pos + off;
	else if (whence == SYS_SEEK_END)
		np = (long long)h->size + off;
	else
		return SYS_EINVAL;
	if (np < 0)
		return SYS_EINVAL;
	/* The return value is a signed int, matching the 32-bit VFS size
	 * fields; positions beyond 2 GiB need a new ABI call. */
	if (np > 0x7FFFFFFFll)
		return SYS_EFBIG;
	h->pos = (unsigned int)np;
	return (int)h->pos;
}

int sys_ftruncate(int fd, unsigned int size)
{
	struct vfs_handle *h = fd_lookup(fd);
	int r;

	if (!h)
		return SYS_EBADF;
	sys_fs_enter();
	r = vfs_truncate_handle(h, size);
	sys_fs_exit();
	if (r < 0)
		return sys_err(r);
	return 0;
}

int sys_close(int fd)
{
	struct vfs_handle *h = fd_lookup(fd);

	if (!h)
		return SYS_EBADF;
	sys_fs_enter();
	vfs_close_handle(h);
	sys_fs_exit();
	return 0;
}

int sys_fstat(int fd, struct sys_stat *out)
{
	struct vfs_handle *h;
	unsigned int size = 0;
	int is_dir = 0, r = 0;

	if (!out || !paging_user_range_ok(current_proc()->cr3,
					  (unsigned int)out, sizeof(*out), 1))
		return SYS_EINVAL;
	h = fd_lookup(fd);
	if (!h)
		return SYS_EBADF;
	sys_fs_enter();
	r = vfs_stat_handle(h, &size, &is_dir);
	if (r != 0) {
		r = sys_err(r);
	} else {
		out->size = size;
		out->is_dir = (unsigned int)is_dir;
		out->ro = (unsigned int)vfs_mounts[h->mount].ro;
	}
	sys_fs_exit();
	return r;
}

/* Close every handle of a dead process.  No backend owns memory that needs
 * freeing (ramfs/share borrow their data), so this only has to clear the
 * table and return it to the heap. */
void sys_fs_reap(struct process *p)
{
	unsigned int i;

	if (!p || !p->fds)
		return;
	for (i = 0; i < VFS_FD_MAX; i++)
		if (p->fds[i].mount != VFS_FD_FREE)
			vfs_close_handle(&p->fds[i]);
	kfree(p->fds);
	p->fds = 0;
}

/* Load an ELF/image for SYS_SPAWN through the handle layer in bounded
 * chunks: a big FAT command no longer holds the BKL for the whole file, so
 * the desktop and terminals stay alive while it loads.  The mount generation
 * is revalidated per chunk, so a rescan in between fails the spawn instead of
 * reading through a stale mount. */
#define SYS_FS_LOAD_CHUNK (16u * 1024u)

int sys_fs_load_file(const char *path, struct vfs_file *out)
{
	struct vfs_mount *m;
	struct vfs_handle h;
	char rel[VFS_PATH_MAX];
	unsigned char *buf;
	unsigned int off = 0, last = 0;
	int r;

	if (!path || !out)
		return SYS_EINVAL;
	r = sys_fs_begin(path, &m, rel, sizeof(rel));
	if (r != 0)
		return r;
	r = vfs_open_handle(&h, m, rel, SYS_O_RDONLY);
	sys_fs_exit();
	if (r != 0)
		return sys_err(r);
	if (h.is_dir || !h.size || h.size > VFS_FILE_MAX) {
		sys_fs_enter();
		vfs_close_handle(&h);
		sys_fs_exit();
		return SYS_EINVAL;
	}
	buf = (unsigned char *)kmalloc(h.size);
	if (!buf) {
		sys_fs_enter();
		vfs_close_handle(&h);
		sys_fs_exit();
		return SYS_EINVAL;
	}
	while (off < h.size) {
		unsigned int n = h.size - off;
		char rel2[VFS_PATH_MAX];
		struct vfs_mount *m2;

		if (n > SYS_FS_LOAD_CHUNK)
			n = SYS_FS_LOAD_CHUNK;
		/* Resolve again per chunk (like a ring-3 read does) so the
		 * RAM mounts keep skipping a storage scan's wait, and so a
		 * remount between chunks is seen by the handle's generation
		 * check instead of running through a stale mount. */
		r = sys_fs_begin(path, &m2, rel2, sizeof(rel2));
		if (r != 0) {
			kfree(buf);
			sys_fs_enter();
			vfs_close_handle(&h);
			sys_fs_exit();
			return r;
		}
		(void)m2;
		r = vfs_read_handle(&h, off, buf + off, n);
		sys_fs_exit();
		if (r != (int)n) {
			kfree(buf);
			sys_fs_enter();
			vfs_close_handle(&h);
			sys_fs_exit();
			return r < 0 ? sys_err(r) : SYS_EIO;
		}
		off += n;
		/* Between two chunks the fs section is closed (preemption is
		 * enabled again); yield once a couple of milliseconds went by
		 * so a kernel-thread load cannot starve the desktop. */
		if (off < h.size && get_ticks_ms() - last >= 2) {
			sched_yield();
			last = get_ticks_ms();
		}
	}
	sys_fs_enter();
	vfs_close_handle(&h);
	sys_fs_exit();
	out->data = buf;
	out->size = h.size;
	return 0;
}

int sys_write_file(const char *path, const void *buf, unsigned int len)
{
	struct vfs_mount *m;
	char rel[VFS_PATH_MAX];
	int r = sys_fs_begin_w(path, &m, rel, sizeof(rel));

	if (r != 0)
		return r;
	r = m->ops->write_file(m, rel, buf, len);
	if (r < 0)
		r = sys_err(r);
	sys_fs_exit();
	return r;
}

int sys_unlink(const char *path)
{
	struct vfs_mount *m;
	char rel[VFS_PATH_MAX];
	int r = sys_fs_begin_w(path, &m, rel, sizeof(rel));

	if (r != 0)
		return r;
	r = m->ops->unlink(m, rel);
	if (r < 0)
		r = sys_err(r);
	sys_fs_exit();
	return r;
}

int sys_mkdir(const char *path)
{
	struct vfs_mount *m;
	char rel[VFS_PATH_MAX];
	int r = sys_fs_begin_w(path, &m, rel, sizeof(rel));

	if (r != 0)
		return r;
	r = m->ops->mkdir(m, rel);
	if (r < 0)
		r = sys_err(r);
	sys_fs_exit();
	return r;
}

int sys_rmdir(const char *path)
{
	struct vfs_mount *m;
	char rel[VFS_PATH_MAX];
	int r = sys_fs_begin_w(path, &m, rel, sizeof(rel));

	if (r != 0)
		return r;
	r = m->ops->rmdir(m, rel);
	if (r < 0)
		r = sys_err(r);
	sys_fs_exit();
	return r;
}

/* Rename or move within one filesystem.  A move across mounts is refused
 * with SYS_EXDEV: the Files app turns that into a copy + delete. */
int sys_rename(const char *from, const char *to)
{
	struct vfs_mount *mf, *mt;
	char rfrom[VFS_PATH_MAX], rto[VFS_PATH_MAX];
	int r;

	if (!from || !to)
		return SYS_EINVAL;
	r = sys_fs_begin_w(from, &mf, rfrom, sizeof(rfrom));
	if (r != 0)
		return r;
	if (!mf->ops->rename) {
		sys_fs_exit();
		/* No rename primitive here: let the caller copy + delete. */
		return SYS_EXDEV;
	}
	r = fs_resolve(to, &mt, rto, sizeof(rto));
	if (r == 0) {
		if (mt != mf)
			r = SYS_EXDEV;
		else if (mt->ro)
			r = SYS_EROFS;
		else {
			r = mf->ops->rename(mf, rfrom, rto);
			if (r < 0)
				r = sys_err(r);
		}
	}
	sys_fs_exit();
	return r;
}

int sys_list_dir(const char *path, unsigned int index, struct sys_dirent *out)
{
	struct vfs_mount *m;
	char rel[VFS_PATH_MAX];
	struct vfs_dirent d;
	unsigned int i;
	int r = sys_fs_begin(path, &m, rel, sizeof(rel));

	if (r != 0)
		return r;
	r = m->ops->list_dir(m, rel, index, &d);
	if (r == 1) {
		for (i = 0; i < sizeof(out->name) - 1 && d.name[i]; i++)
			out->name[i] = d.name[i];
		out->name[i] = '\0';
		out->size = d.size;
		out->is_dir = d.is_dir;
		out->raw_83 = d.raw_83;
		r = 1;
	} else if (r < 0) {
		r = sys_err(r);
	} else {
		r = 0;
	}
	sys_fs_exit();
	return r;
}

static void copy_bounded(char *dst, const char *src, unsigned int size)
{
	unsigned int i = 0;

	while (i + 1 < size && src[i]) {
		dst[i] = src[i];
		i++;
	}
	dst[i] = '\0';
}

int sys_list_mounts(unsigned int index, struct sys_mount *out)
{
	if (index >= vfs_mount_count)
		return 0;
	copy_bounded(out->name, vfs_mounts[index].name, sizeof(out->name));
	copy_bounded(out->type, vfs_mounts[index].type, sizeof(out->type));
	out->total_sectors = vfs_mounts[index].total_sectors;
	copy_bounded(out->label, vfs_mounts[index].label, sizeof(out->label));
	out->ro = (unsigned int)vfs_mounts[index].ro;
	copy_bounded(out->dev, vfs_mounts[index].dev, sizeof(out->dev));
	copy_bounded(out->key, vfs_mounts[index].key, sizeof(out->key));
	return 1;
}

/* One raw sector of a block device for the `disks` partition view.  Read
 * into a kernel buffer (some drivers DMA through their own bounce buffers,
 * others write the destination directly), then copy out. */
int sys_blk_read(unsigned int index, unsigned int lba, void *buf)
{
	unsigned char sec[512];
	blk_dev_t *d;
	unsigned int i;
	int r;

	if (!paging_user_range_ok(current_proc()->cr3, (unsigned int)buf,
				  sizeof(sec), 1))
		return SYS_EINVAL;
	fs_scan_wait();
	if (index >= blk_dev_count) {
		__asm__ volatile ("cli");
		return SYS_ENODEV;
	}
	d = &blk_devs[index];
	fs_format_wait_dev(d->name);
	if (d->kind == BLK_USB && usbmsc_slot_failed(d->unit)) {
		/* The boot probe (or an earlier raw read) already failed on
		 * this device; do not time out on it again just to show the
		 * partition view.  `storage` clears the mark and retries. */
		__asm__ volatile ("cli");
		return SYS_EIO;
	}
	/* A raw read does not touch the FAT driver's static buffers, and a USB
	 * disk can make its HCD wait sleep.  Publish it like a scan (disk file
	 * operations wait for it) but keep preemption enabled, so
	 * usb_can_sleep()/vfs_scan_poll() can yield instead of holding the BKL
	 * and preemption through a multi-second device timeout. */
	vfs_scan_owner_pid = current_proc()->pid;
	vfs_scan_busy = 1;
	__asm__ volatile ("sti");
	if (d->kind == BLK_USB)
		usbmsc_set_probe_only(1);
	r = SYS_EIO;
	if (d->present && lba < d->total_sectors && blk_read(d, lba, sec, 1) == 0)
		r = 0;
	if (d->kind == BLK_USB)
		usbmsc_set_probe_only(0);
	__asm__ volatile ("cli");
	vfs_scan_busy = 0;
	if (r == 0)
		for (i = 0; i < sizeof(sec); i++)
			((unsigned char *)buf)[i] = sec[i];
	return r;
}

int sys_mount_ctl(int op, int a2, int a3)
{
	struct sys_mount_policy p;
	int r;

	if (op == SYS_MOUNT_POLICY_GET) {
		if (!paging_user_range_ok(current_proc()->cr3, (unsigned int)a3,
					  sizeof(p), 1))
			return SYS_EINVAL;
		return vfs_policy_get((unsigned int)a2,
				      (struct sys_mount_policy *)a3);
	}
	if (op != SYS_MOUNT_POLICY_SET ||
	    !paging_user_range_ok(current_proc()->cr3, (unsigned int)a2,
				  sizeof(p), 0))
		return SYS_EINVAL;
	p = *(const struct sys_mount_policy *)a2;
	sys_fs_enter();
	r = vfs_policy_set(&p) == 0 ? 0 : SYS_EINVAL;
	sys_fs_exit();
	return r;
}

/* Boot: apply the policies saved by the `disks` app on /data (the boot
 * scan's kernel thread, after vfs_mount_all()).  A missing file is normal. */
struct mount_cfg {
	char magic[8];
	struct sys_mount_policy p[SYS_MOUNT_POLICY_MAX];
	unsigned char slack[512];   /* a FAT read may fill a whole last sector */
};

void sys_mount_load_config(void)
{
	struct mount_cfg *cfg = (struct mount_cfg *)kmalloc(sizeof(*cfg));
	int n, i;

	if (!cfg)
		return;
	n = sys_read_file(SYS_MOUNT_CFG_PATH, cfg,
			  sizeof(*cfg) - sizeof(cfg->slack));
	for (i = 0; n >= 8 && i < 8; i++)
		if (cfg->magic[i] != SYS_MOUNT_CFG_MAGIC[i])
			n = 0;
	n = n >= 8 ? (n - 8) / (int)sizeof(cfg->p[0]) : 0;
	for (i = 0; i < n; i++) {
		cfg->p[i].key[sizeof(cfg->p[i].key) - 1] = '\0';
		sys_fs_enter();
		vfs_policy_set(&cfg->p[i]);
		sys_fs_exit();
	}
	kfree(cfg);
}

/* Stat a path.  Unlike read_file this never touches the disk beyond the FAT
 * directory walk, so the WebDAV server can probe a collection cheaply. */
int sys_stat_path(const char *path, struct sys_stat *out)
{
	struct vfs_mount *m;
	char rel[VFS_PATH_MAX];
	unsigned int size = 0, ro = 0;
	int is_dir = 0, r;

	if (!out)
		return SYS_EINVAL;
	r = sys_fs_begin(path, &m, rel, sizeof(rel));
	if (r != 0)
		return r;
	r = m->ops->stat(m, rel, &size, &is_dir);
	if (r < 0) {
		r = sys_err(r);
	} else {
		ro = (unsigned int)m->ro;
		out->size = size;
		out->is_dir = (unsigned int)is_dir;
		out->ro = ro;
		r = 0;
	}
	sys_fs_exit();
	return r;
}
