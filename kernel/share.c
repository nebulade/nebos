/* /share: a small writable in-memory filesystem.
 *
 * Files live in whole pages from the frame allocator (identity mapped, so a
 * borrowed pointer works), and the directory namespace is the full relative
 * path of every entry, like the pack ramfs.  That keeps mkdir/list/rmdir
 * simple without an inode tree.  A directory exists as an entry of its own,
 * so empty directories survive.  Everything is volatile.
 */

#include "vfs.h"
#include "share.h"
#include "kmalloc.h"
#include "mm.h"

struct share_ent {
	char path[SHARE_PATH_MAX];
	unsigned int base;     /* first page, 0 when the file has no pages */
	unsigned int size;
	unsigned int cap;      /* allocated bytes (page multiple) */
	unsigned int id;       /* stable identity for open handles */
	unsigned int is_dir;
};

static struct share_ent *ents;
static unsigned int ent_count;
static unsigned int used_bytes;
static unsigned int next_id = 1;

static unsigned int share_new_id(void)
{
	unsigned int id = next_id++;

	if (!id)
		id = next_id++;
	return id;
}

static int id_lookup(unsigned int id)
{
	unsigned int i;

	for (i = 0; i < ent_count; i++)
		if (ents[i].id == id)
			return (int)i;
	return -1;
}

static int s_eq(const char *a, const char *b)
{
	unsigned int i = 0;

	while (a[i] && b[i] && a[i] == b[i])
		i++;
	return a[i] == '\0' && b[i] == '\0';
}

static unsigned int s_len(const char *s)
{
	unsigned int n = 0;

	while (s[n])
		n++;
	return n;
}

static void s_copy(char *d, const char *s, unsigned int cap)
{
	unsigned int i = 0;

	while (i + 1 < cap && s[i]) {
		d[i] = s[i];
		i++;
	}
	d[i] = '\0';
}

static void mem_copy(void *d, const void *s, unsigned int n)
{
	unsigned char *dd = d;
	const unsigned char *ss = s;

	while (n--)
		*dd++ = *ss++;
}

/* A relative path: components separated by '/', no leading/trailing slash,
 * no "." or "..", no control characters, total length < SHARE_PATH_MAX. */
static int path_ok(const char *path)
{
	unsigned int i = 0, comp = 0;

	if (!path || !path[0])
		return 0;
	while (path[i]) {
		char c = path[i];

		if (c == '/') {
			if (comp == 0)
				return 0;
			if (comp == 1 && path[i - 1] == '.')
				return 0;
			if (comp == 2 && path[i - 1] == '.' &&
			    path[i - 2] == '.')
				return 0;
			comp = 0;
		} else {
			if ((unsigned char)c < 0x20)
				return 0;
			if (++comp > SHARE_PATH_MAX - 2)
				return 0;
		}
		if (++i >= SHARE_PATH_MAX)
			return 0;
	}
	if (comp == 0)
		return 0;
	if (comp == 1 && path[i - 1] == '.')
		return 0;
	if (comp == 2 && path[i - 1] == '.' && path[i - 2] == '.')
		return 0;
	return 1;
}

static void parent_of(const char *path, char *parent)
{
	int i = (int)s_len(path) - 1;

	while (i >= 0 && path[i] != '/')
		i--;
	if (i < 0) {
		parent[0] = '\0';
		return;
	}
	s_copy(parent, path, (unsigned int)i + 1);
	parent[i] = '\0';
}

static int lookup(const char *path)
{
	unsigned int i;

	for (i = 0; i < ent_count; i++)
		if (s_eq(ents[i].path, path))
			return (int)i;
	return -1;
}

static void free_data(unsigned int base, unsigned int cap)
{
	unsigned int pages = (cap + 0xFFFu) >> 12;
	unsigned int i;

	if (!base)
		return;
	for (i = 0; i < pages; i++)
		mm_free_page(base + i * 0x1000);
}

static void remove_ent(unsigned int idx)
{
	free_data(ents[idx].base, ents[idx].cap);
	used_bytes -= ents[idx].size;
	ent_count--;
	if (idx != ent_count)
		ents[idx] = ents[ent_count];
}

/* Full path of the child of `dir` containing `p`, into `name`.  Returns 0
 * when the entry is not directly inside `dir`. */
static int child_name(const char *p, const char *dir, char *name,
		      unsigned int cap)
{
	unsigned int dl = s_len(dir), n = 0, i;
	const char *rest;

	if (dl) {
		for (i = 0; i < dl; i++)
			if (p[i] != dir[i])
				return 0;
		if (p[dl] != '/')
			return 0;
		rest = p + dl + 1;
	} else {
		rest = p;
	}
	if (!rest[0])
		return 0;
	while (rest[n] && rest[n] != '/')
		n++;
	if (n >= cap)
		return 0;
	mem_copy(name, rest, n);
	name[n] = '\0';
	return 1;
}

/* ---- fs_ops ---- */

static int share_op_read_file(struct vfs_mount *m, const char *path,
			      void *buf, unsigned int max)
{
	int idx;

	(void)m;
	idx = lookup(path);
	if (idx < 0)
		return VFS_ENOENT;
	if (ents[idx].is_dir)
		return VFS_EINVAL;
	if (ents[idx].size > max)
		return (int)max;
	mem_copy(buf, (const void *)ents[idx].base, ents[idx].size);
	return (int)ents[idx].size;
}

static int share_op_load_file(struct vfs_mount *m, const char *path,
			      struct vfs_file *out)
{
	int idx;

	(void)m;
	idx = lookup(path);
	if (idx < 0)
		return VFS_ENOENT;
	if (ents[idx].is_dir)
		return VFS_EINVAL;
	out->data = (const void *)ents[idx].base;
	out->size = ents[idx].size;
	return 0;
}

static void share_op_release_file(struct vfs_mount *m, struct vfs_file *f)
{
	(void)m;
	(void)f;
}

static int share_op_stat(struct vfs_mount *m, const char *path,
			 unsigned int *size, int *is_dir)
{
	int idx;

	(void)m;
	if (path[0] == '\0') {
		if (size)
			*size = 0;
		if (is_dir)
			*is_dir = 1;
		return 0;
	}
	idx = lookup(path);
	if (idx < 0)
		return VFS_ENOENT;
	if (size)
		*size = ents[idx].is_dir ? 0 : ents[idx].size;
	if (is_dir)
		*is_dir = (int)ents[idx].is_dir;
	return 0;
}

static int share_op_write_file(struct vfs_mount *m, const char *path,
			       const void *buf, unsigned int len)
{
	char parent[SHARE_PATH_MAX];
	unsigned int base = 0, cap = 0, old_size = 0;
	int idx, pidx;

	(void)m;
	if (!path_ok(path))
		return VFS_EINVAL;

	idx = lookup(path);
	if (idx >= 0 && ents[idx].is_dir)
		return VFS_EINVAL;

	parent_of(path, parent);
	if (parent[0]) {
		pidx = lookup(parent);
		if (pidx < 0 || !ents[pidx].is_dir)
			return VFS_EINVAL;
	}

	if (idx >= 0)
		old_size = ents[idx].size;
	if (used_bytes - old_size + len > SHARE_MAX_BYTES)
		return VFS_ENOSPC;

	if (len) {
		unsigned int pages = (len + 0xFFFu) >> 12;

		base = mm_alloc_pages(pages);
		if (!base)
			return VFS_ENOSPC;
		cap = pages * 4096u;
		mem_copy((void *)base, buf, len);
	}

	if (idx < 0) {
		if (ent_count >= SHARE_MAX_ENTRIES) {
			free_data(base, cap);
			return VFS_ENOSPC;
		}
		idx = (int)ent_count++;
		s_copy(ents[idx].path, path, sizeof(ents[idx].path));
		ents[idx].base = 0;
		ents[idx].size = 0;
		ents[idx].cap = 0;
		ents[idx].id = share_new_id();
		ents[idx].is_dir = 0;
	}

	free_data(ents[idx].base, ents[idx].cap);
	used_bytes -= ents[idx].size;
	ents[idx].base = base;
	ents[idx].cap = cap;
	ents[idx].size = len;
	ents[idx].is_dir = 0;
	used_bytes += len;
	/* Content writes keep the entry id (and mount generation) stable so
	 * open handles stay coherent. */
	return 0;
}

static int share_op_unlink(struct vfs_mount *m, const char *path)
{
	int idx = lookup(path);

	if (idx < 0)
		return VFS_ENOENT;
	if (ents[idx].is_dir)
		return VFS_EINVAL;
	remove_ent((unsigned int)idx);
	vfs_mount_changed(m);
	return 0;
}

static int share_op_mkdir(struct vfs_mount *m, const char *path)
{
	char parent[SHARE_PATH_MAX];
	unsigned int i;
	int pidx;

	(void)m;
	if (!path_ok(path) || lookup(path) >= 0)
		return VFS_EINVAL;

	parent_of(path, parent);
	if (parent[0]) {
		pidx = lookup(parent);
		if (pidx < 0 || !ents[pidx].is_dir)
			return VFS_EINVAL;
	}

	/* Do not create a directory whose path is already a file prefix. */
	for (i = 0; i < ent_count; i++) {
		unsigned int pl = s_len(path);

		if (s_len(ents[i].path) > pl &&
		    ents[i].path[pl] == '/') {
			unsigned int j;

			for (j = 0; j < pl && ents[i].path[j] == path[j]; j++)
				;
			if (j == pl)
				return VFS_EINVAL;
		}
	}

	if (ent_count >= SHARE_MAX_ENTRIES)
		return VFS_ENOSPC;
	i = ent_count++;
	s_copy(ents[i].path, path, sizeof(ents[i].path));
	ents[i].base = 0;
	ents[i].size = 0;
	ents[i].cap = 0;
	ents[i].id = share_new_id();
	ents[i].is_dir = 1;
	vfs_mount_changed(m);
	return 0;
}

static int share_op_rmdir(struct vfs_mount *m, const char *path)
{
	unsigned int i, pl;
	int idx = lookup(path);

	(void)m;
	if (idx < 0)
		return VFS_ENOENT;
	if (!ents[idx].is_dir)
		return VFS_EINVAL;

	pl = s_len(path);
	for (i = 0; i < ent_count; i++) {
		unsigned int j;

		if (s_len(ents[i].path) <= pl || ents[i].path[pl] != '/')
			continue;
		for (j = 0; j < pl && ents[i].path[j] == path[j]; j++)
			;
		if (j == pl)
			return VFS_EINVAL;      /* not empty */
	}
	remove_ent((unsigned int)idx);
	vfs_mount_changed(m);
	return 0;
}

/* 1 when p is `prefix` itself or a path below it. */
static int path_is_prefix(const char *p, const char *prefix)
{
	unsigned int i, n = s_len(prefix);

	if (!n)
		return 0;
	for (i = 0; i < n; i++)
		if (!p[i] || p[i] != prefix[i])
			return 0;
	return p[n] == '\0' || p[n] == '/';
}

/* Rename is a prefix rewrite of the full-path namespace: every entry at or
 * below `from` moves with it, so directory trees stay consistent. */
static int share_op_rename(struct vfs_mount *m, const char *from, const char *to)
{
	char parent[SHARE_PATH_MAX];
	unsigned int i, olen, nlen;
	int idx, pidx;

	(void)m;
	if (!path_ok(from) || !path_ok(to))
		return VFS_EINVAL;
	idx = lookup(from);
	if (idx < 0)
		return VFS_ENOENT;
	if (lookup(to) >= 0)
		return VFS_EINVAL;

	parent_of(to, parent);
	if (parent[0]) {
		pidx = lookup(parent);
		if (pidx < 0 || !ents[pidx].is_dir)
			return VFS_EINVAL;
	}

	olen = s_len(from);
	nlen = s_len(to);
	if (nlen > olen && to[olen] == '/' &&
	    path_is_prefix(to, from))
		return VFS_EINVAL;          /* into its own subtree */

	for (i = 0; i < ent_count; i++) {
		if (!path_is_prefix(ents[i].path, from))
			continue;
		if (nlen + s_len(ents[i].path + olen) + 1 >
		    SHARE_PATH_MAX)
			return VFS_ENOSPC;
	}
	for (i = 0; i < ent_count; i++) {
		char tmp[SHARE_PATH_MAX];
		unsigned int n = 0;

		if (!path_is_prefix(ents[i].path, from))
			continue;
		s_copy(tmp, to, sizeof(tmp));
		n = s_len(tmp);
		if (ents[i].path[olen]) {   /* keep "/..." (or nothing) */
			unsigned int k;

			for (k = olen; ents[i].path[k] && n + 1 < sizeof(tmp);
			     k++)
				tmp[n++] = ents[i].path[k];
		}
		tmp[n] = '\0';
		s_copy(ents[i].path, tmp, sizeof(ents[i].path));
	}
	vfs_mount_changed(m);
	return 0;
}

/* ---- fd API (open/read/write/truncate/close) ---- */

static int share_op_open(struct vfs_mount *m, const char *path,
			 unsigned int flags, struct vfs_handle *h)
{
	char parent[SHARE_PATH_MAX];
	unsigned int i;
	int idx, pidx;

	(void)m;
	if (path[0] == '\0') {
		h->is_dir = 1;
		h->u.share.id = 0;
		return 0;
	}
	if (!path_ok(path))
		return VFS_EINVAL;
	idx = lookup(path);
	if (idx >= 0) {
		if ((flags & SYS_O_CREAT) && (flags & SYS_O_EXCL))
			return VFS_EEXIST;
		h->is_dir = ents[idx].is_dir;
		h->size = ents[idx].is_dir ? 0 : ents[idx].size;
		h->u.share.id = ents[idx].id;
		return 0;
	}
	if (!(flags & SYS_O_CREAT))
		return VFS_ENOENT;
	parent_of(path, parent);
	if (parent[0]) {
		pidx = lookup(parent);
		if (pidx < 0 || !ents[pidx].is_dir)
			return VFS_EINVAL;
	}
	/* A path that is already a directory prefix cannot become a file. */
	for (i = 0; i < ent_count; i++) {
		unsigned int pl = s_len(path);

		if (s_len(ents[i].path) > pl && ents[i].path[pl] == '/') {
			unsigned int j;

			for (j = 0; j < pl && ents[i].path[j] == path[j]; j++)
				;
			if (j == pl)
				return VFS_EINVAL;
		}
	}
	if (ent_count >= SHARE_MAX_ENTRIES)
		return VFS_ENOSPC;
	idx = (int)ent_count++;
	s_copy(ents[idx].path, path, sizeof(ents[idx].path));
	ents[idx].base = 0;
	ents[idx].size = 0;
	ents[idx].cap = 0;
	ents[idx].id = share_new_id();
	ents[idx].is_dir = 0;
	h->is_dir = 0;
	h->size = 0;
	h->u.share.id = ents[idx].id;
	return 0;
}

static int share_op_read(struct vfs_mount *m, struct vfs_handle *h,
			 unsigned int off, void *buf, unsigned int len)
{
	int idx;

	(void)m;
	idx = id_lookup(h->u.share.id);
	if (idx < 0)
		return VFS_ESTALE;
	if (ents[idx].is_dir)
		return VFS_EISDIR;
	h->size = ents[idx].size;
	if (off >= ents[idx].size || !len)
		return 0;
	if (len > ents[idx].size - off)
		len = ents[idx].size - off;
	mem_copy(buf, (const unsigned char *)ents[idx].base + off, len);
	return (int)len;
}

static int share_ensure_cap(unsigned int idx, unsigned int need)
{
	unsigned int pages, ncap, nbase;

	if (need <= ents[idx].cap)
		return 0;
	pages = (need + 0xFFFu) >> 12;
	ncap = pages * 4096u;
	nbase = mm_alloc_pages(pages);
	if (!nbase)
		return VFS_ENOSPC;
	if (ents[idx].base && ents[idx].size)
		mem_copy((void *)nbase, (const void *)ents[idx].base,
			 ents[idx].size);
	free_data(ents[idx].base, ents[idx].cap);
	ents[idx].base = nbase;
	ents[idx].cap = ncap;
	return 0;
}

static int share_op_write(struct vfs_mount *m, struct vfs_handle *h,
			  unsigned int off, const void *buf, unsigned int len)
{
	int idx;
	unsigned int old_size, new_size;
	int r;

	(void)m;
	idx = id_lookup(h->u.share.id);
	if (idx < 0)
		return VFS_ESTALE;
	if (ents[idx].is_dir)
		return VFS_EISDIR;
	if (off > 0xFFFFFFFFu - len)
		return VFS_EFBIG;
	old_size = ents[idx].size;
	new_size = old_size;
	if (off + len > new_size)
		new_size = off + len;
	if (used_bytes - old_size + new_size > SHARE_MAX_BYTES)
		return VFS_ENOSPC;
	if (new_size) {
		r = share_ensure_cap((unsigned int)idx, new_size);
		if (r != 0)
			return r;
	}
	if (off > old_size)
		{
			unsigned char *p = (unsigned char *)ents[idx].base;
			unsigned int k;

			for (k = old_size; k < off; k++)
				p[k] = 0;
		}
	mem_copy((unsigned char *)ents[idx].base + off, buf, len);
	used_bytes = used_bytes - old_size + new_size;
	ents[idx].size = new_size;
	h->size = new_size;
	return (int)len;
}

static int share_op_truncate(struct vfs_mount *m, struct vfs_handle *h,
			     unsigned int size)
{
	int idx, r;
	unsigned int old_size;

	(void)m;
	idx = id_lookup(h->u.share.id);
	if (idx < 0)
		return VFS_ESTALE;
	if (ents[idx].is_dir)
		return VFS_EISDIR;
	old_size = ents[idx].size;
	if (size > old_size) {
		if (used_bytes - old_size + size > SHARE_MAX_BYTES)
			return VFS_ENOSPC;
		r = share_ensure_cap((unsigned int)idx, size);
		if (r != 0)
			return r;
		{
			unsigned char *p = (unsigned char *)ents[idx].base;
			unsigned int k;

			for (k = old_size; k < size; k++)
				p[k] = 0;
		}
	}
	used_bytes = used_bytes - old_size + size;
	ents[idx].size = size;
	h->size = size;
	return 0;
}

static int share_op_fstat(struct vfs_mount *m, struct vfs_handle *h,
			  unsigned int *size, int *is_dir)
{
	int idx = id_lookup(h->u.share.id);

	(void)m;
	if (idx < 0)
		return VFS_ESTALE;
	h->is_dir = ents[idx].is_dir;
	h->size = ents[idx].is_dir ? 0 : ents[idx].size;
	if (size)
		*size = h->size;
	if (is_dir)
		*is_dir = (int)h->is_dir;
	return 0;
}

static void share_op_close(struct vfs_mount *m, struct vfs_handle *h)
{
	(void)m;
	(void)h;
}

static int share_op_list_dir(struct vfs_mount *m, const char *path,
			     unsigned int index, struct vfs_dirent *out)
{
	char name[SHARE_PATH_MAX], seen_name[SHARE_PATH_MAX];
	unsigned int i, seen = 0;
	int idx;

	(void)m;
	if (path[0]) {
		idx = lookup(path);
		if (idx < 0)
			return VFS_ENOENT;
		if (!ents[idx].is_dir)
			return VFS_EINVAL;
	}

	for (i = 0; i < ent_count; i++) {
		unsigned int j;
		int dup = 0, exact;
		char full[SHARE_PATH_MAX];

		if (!child_name(ents[i].path, path, name, sizeof(name)))
			continue;
		for (j = 0; j < i; j++) {
			if (child_name(ents[j].path, path, seen_name,
				       sizeof(seen_name)) &&
			    s_eq(seen_name, name)) {
				dup = 1;
				break;
			}
		}
		if (dup)
			continue;
		if (seen++ != index)
			continue;

		/* The child is a directory when its own entry says so. */
		if (path[0]) {
			unsigned int k = 0;

			for (; path[k] && k + 1 < sizeof(full); k++)
				full[k] = path[k];
			if (k + 1 < sizeof(full))
				full[k++] = '/';
			for (j = 0; name[j] && k + 1 < sizeof(full); j++)
				full[k++] = name[j];
			full[k] = '\0';
		} else {
			s_copy(full, name, sizeof(full));
		}
		exact = lookup(full);
		s_copy(out->name, name, sizeof(out->name));
		out->size = (exact >= 0 && !ents[exact].is_dir) ?
			    ents[exact].size : 0;
		out->is_dir = (exact >= 0 && ents[exact].is_dir) ? 1 : 0;
		out->raw_83 = 0;
		return 1;
	}
	return 0;
}

const struct fs_ops share_ops = {
	.raw_83 = 0,
	.read_file = share_op_read_file,
	.load_file = share_op_load_file,
	.release_file = share_op_release_file,
	.stat = share_op_stat,
	.open = share_op_open,
	.read = share_op_read,
	.write = share_op_write,
	.truncate = share_op_truncate,
	.fstat = share_op_fstat,
	.close = share_op_close,
	.write_file = share_op_write_file,
	.unlink = share_op_unlink,
	.mkdir = share_op_mkdir,
	.rmdir = share_op_rmdir,
	.rename = share_op_rename,
	.list_dir = share_op_list_dir,
};

int share_init(void)
{
	if (ents)
		return 0;
	ents = kmalloc(sizeof(*ents) * SHARE_MAX_ENTRIES);
	if (!ents)
		return -1;
	ent_count = 0;
	used_bytes = 0;
	return 0;
}
