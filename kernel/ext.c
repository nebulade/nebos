/* ext2/ext3/ext4 filesystem driver.
 *
 * Read-only support covers the on-disk feature set that Linux's mke2fs
 * produces by default: 1K/2K/4K blocks, 32- or 64-byte group descriptors,
 * direct/indirect block maps and extent trees, plain and hash-indexed
 * (htree) directories, sparse files and fast/slow symlinks.  Metadata
 * checksums are not verified for reads; an unclean journal is not replayed,
 * so such a volume is mounted read-only with a warning (Linux's
 * "norecovery" behaviour).
 *
 * Writing (below) is limited to the ext4-lite feature set this driver's
 * formatter creates: extents, no journal, no metadata checksum, no
 * directory index.  Volumes with unsupported write features stay read-only.
 *
 * All state lives in a struct ext_fs (one per VFS mount slot, allocated from
 * the frame allocator) plus two page-sized block buffers.  Every VFS
 * operation runs in the file service's non-preemptible section, so the
 * static buffers cannot be re-entered from another process.
 */

#include "ext.h"
#include "vfs.h"
#include "kmalloc.h"
#include "mm.h"
#include "serial.h"

/* ---- on-disk constants ---- */

#define EXT_MAGIC              0xEF53
#define EXT_ROOT_INO           2
#define EXT_INODE_SIZE_MIN     128
#define EXT_INODE_SIZE_MAX     1024

#define EXT_FEATURE_COMPAT_RESIZE_INODE  0x0010
#define EXT_FEATURE_COMPAT_HAS_JOURNAL   0x0004
#define EXT_FEATURE_COMPAT_DIR_INDEX     0x0020

#define EXT_FEATURE_INCOMPAT_COMPRESSION 0x0001
#define EXT_FEATURE_INCOMPAT_FILETYPE    0x0002
#define EXT_FEATURE_INCOMPAT_RECOVER     0x0004
#define EXT_FEATURE_INCOMPAT_JOURNAL_DEV 0x0008
#define EXT_FEATURE_INCOMPAT_META_BG     0x0010
#define EXT_FEATURE_INCOMPAT_EXTENTS     0x0040
#define EXT_FEATURE_INCOMPAT_64BIT       0x0080
#define EXT_FEATURE_INCOMPAT_MMP         0x0100
#define EXT_FEATURE_INCOMPAT_FLEX_BG     0x0200
#define EXT_FEATURE_INCOMPAT_EA_INODE    0x0400
#define EXT_FEATURE_INCOMPAT_DIRDATA     0x1000
#define EXT_FEATURE_INCOMPAT_CSUM_SEED   0x2000
#define EXT_FEATURE_INCOMPAT_LARGEDIR    0x4000
#define EXT_FEATURE_INCOMPAT_INLINE_DATA 0x8000
#define EXT_FEATURE_INCOMPAT_ENCRYPT     0x10000
#define EXT_FEATURE_INCOMPAT_CASEFOLD    0x20000

#define EXT_FEATURE_RO_SPARSE_SUPER      0x0001
#define EXT_FEATURE_RO_LARGE_FILE        0x0002
#define EXT_FEATURE_RO_HUGE_FILE         0x0008
#define EXT_FEATURE_RO_GDT_CSUM          0x0010
#define EXT_FEATURE_RO_DIR_NLINK         0x0020
#define EXT_FEATURE_RO_EXTRA_ISIZE       0x0040
#define EXT_FEATURE_RO_HAS_SNAPSHOT      0x0080
#define EXT_FEATURE_RO_QUOTA             0x0100
#define EXT_FEATURE_RO_BIGALLOC          0x0200
#define EXT_FEATURE_RO_METADATA_CSUM     0x0400
#define EXT_FEATURE_RO_REPLICA           0x0800
#define EXT_FEATURE_RO_READONLY          0x1000
#define EXT_FEATURE_RO_PROJECT           0x2000
#define EXT_FEATURE_RO_SHARED_BLOCKS     0x4000
#define EXT_FEATURE_RO_VERITY            0x8000
#define EXT_FEATURE_RO_ORPHAN_PRESENT    0x10000

/* Read-only-compatible features the writer understands.  Any other bit
 * keeps the volume read-only (an unknown ro_compat feature is by definition
 * not safe to modify). */
#define EXT_RO_RW_OK (EXT_FEATURE_RO_SPARSE_SUPER | \
		      EXT_FEATURE_RO_LARGE_FILE | \
		      EXT_FEATURE_RO_HUGE_FILE | \
		      EXT_FEATURE_RO_GDT_CSUM | \
		      EXT_FEATURE_RO_DIR_NLINK | \
		      EXT_FEATURE_RO_EXTRA_ISIZE | \
		      EXT_FEATURE_RO_ORPHAN_PRESENT)

/* Group descriptor flags (defined when GDT_CSUM is set). */
#define EXT_BG_INODE_UNINIT     0x0001
#define EXT_BG_BLOCK_UNINIT     0x0002
#define EXT_BG_INODE_ZEROED     0x0004

#define EXT_INDEX_FL            0x00001000
#define EXT_EXTENTS_FL          0x00080000
#define EXT_INLINE_DATA_FL      0x10000000

#define EXT_EXTENT_MAGIC        0xF30A
#define EXT_EXTENT_DEPTH_MAX    5

#define EXT_IO_CHUNK_SECTORS    64      /* 32 KB per direct run read */

/* ---- per-mount state ---- */

struct ext_inode {
	unsigned int ino;
	unsigned int mode;
	unsigned int size_lo;
	unsigned int size_hi;
	unsigned int flags;
	unsigned int links;
	unsigned int blocks_lo;
	unsigned int blocks_hi;
	unsigned int dtime;
	unsigned int generation;
	unsigned int file_acl_lo;
	unsigned int file_acl_hi;
	unsigned int block[15];
	unsigned int extra_isize;
};

struct ext_group {
	unsigned long long block_bitmap;
	unsigned long long inode_bitmap;
	unsigned long long inode_table;
	unsigned int free_blocks;
	unsigned int free_inodes;
	unsigned int used_dirs;
	unsigned int flags;
	unsigned int itable_unused;
};

struct ext_dir_cursor {
	unsigned int lblk;
	unsigned int off;
};

struct ext_dirent {
	unsigned int ino;
	unsigned int size;
	unsigned int is_dir;
	unsigned int name_len;
	char name[EXT_NAME_MAX + 1];
};

struct ext_fs {
	blk_dev_t *dev;
	unsigned int part_lba;
	unsigned int block_size;
	unsigned int block_shift;
	unsigned int sectors_per_block;
	unsigned int first_data_block;
	unsigned int blocks_per_group;
	unsigned int inodes_per_group;
	unsigned int inode_size;
	unsigned int desc_size;
	unsigned int group_count;
	unsigned int inodes_count;
	unsigned int rev_level;
	unsigned int feature_compat;
	unsigned int feature_incompat;
	unsigned int feature_ro_compat;
	unsigned int checksum_seed;
	unsigned int free_blocks_count;
	unsigned int free_inodes_count;
	unsigned int alloc_group_hint;
	unsigned int inode_group_hint;
	unsigned int next_generation;
	unsigned int type;              /* 2, 3 or 4 */
	unsigned int mounted;
	unsigned int clean;             /* state clean and no pending recovery */
	unsigned int writable;          /* ext4-lite feature set */
	unsigned int generation;
	unsigned long long blocks_count;
	unsigned int total_sectors;     /* clamped to 32 bits for the mount list */
	unsigned char uuid[16];
	char label[17];
	/* cached block-group descriptor */
	unsigned int desc_group;
	int desc_valid;
	unsigned char desc[64];
	/* directory listing cursor (resume by index) */
	unsigned int cur_ino;
	unsigned int cur_index;
	unsigned int cur_lblk;
	unsigned int cur_off;
	unsigned int cur_gen;
	/* block buffer holding the cursor's directory block */
	unsigned int dir_buf_lblk;
	unsigned int dir_buf_ino;
	int dir_buf_valid;
};

static unsigned char *ext_buf_a;      /* directory/data blocks */
static unsigned char *ext_buf_b;      /* inode table, indirect, extent nodes */
static unsigned char *ext_buf_c;      /* bitmaps, group descriptors, superblock */
static struct ext_fs *ext_pool;
static unsigned int ext_generation;

/* Path-resolution scratch: the driver is serialized by the file service. */
static char ext_work[VFS_PATH_MAX];
static char ext_prefix[VFS_PATH_MAX];
static char ext_new[VFS_PATH_MAX];
static char ext_target[EXT_NAME_MAX + 1];

/* ---- small helpers ---- */

static void ext_memzero(void *p, unsigned int n)
{
	unsigned char *d = (unsigned char *)p;

	while (n--)
		*d++ = 0;
}

static void ext_memcopy(void *dst, const void *src, unsigned int n)
{
	unsigned char *d = (unsigned char *)dst;
	const unsigned char *s = (const unsigned char *)src;

	while (n--)
		*d++ = *s++;
}

static unsigned int ext_rd16(const unsigned char *p)
{
	return (unsigned int)p[0] | ((unsigned int)p[1] << 8);
}

static unsigned int ext_rd32(const unsigned char *p)
{
	return (unsigned int)p[0] | ((unsigned int)p[1] << 8) |
	       ((unsigned int)p[2] << 16) | ((unsigned int)p[3] << 24);
}

static unsigned int ext_strlen(const char *s)
{
	unsigned int n = 0;

	while (s[n])
		n++;
	return n;
}

static int ext_streq(const char *a, unsigned int alen, const char *b)
{
	unsigned int i;

	for (i = 0; i < alen; i++)
		if (!b[i] || a[i] != b[i])
			return 0;
	return b[alen] == '\0';
}

static void ext_copy_str(char *dst, unsigned int size, const char *src)
{
	unsigned int i = 0;

	while (i + 1 < size && src[i]) {
		dst[i] = src[i];
		i++;
	}
	dst[i] = '\0';
}

static void ext_log(const char *s)
{
	serial_puts(SERIAL_COM1, s);
}

static void ext_log_hex(unsigned int v)
{
	serial_puthex(SERIAL_COM1, v);
}

/* ---- block and inode access ---- */

static int ext_read_block(struct ext_fs *fs, unsigned long long blk, void *buf)
{
	unsigned long long lba, end;

	if (blk >= fs->blocks_count)
		return VFS_EIO;
	lba = (unsigned long long)fs->part_lba + blk * fs->sectors_per_block;
	end = lba + fs->sectors_per_block;
	if (lba > 0xFFFFFFFFull || end > 0x100000000ull)
		return VFS_EIO;
	if (fs->dev->total_sectors && end > fs->dev->total_sectors)
		return VFS_EIO;
	if (blk_read(fs->dev, (unsigned int)lba, buf,
		     fs->sectors_per_block) != 0)
		return VFS_EIO;
	return 0;
}

static int ext_write_block(struct ext_fs *fs, unsigned long long blk,
			   const void *buf)
{
	unsigned long long lba, end;

	if (blk >= fs->blocks_count)
		return VFS_EIO;
	lba = (unsigned long long)fs->part_lba + blk * fs->sectors_per_block;
	end = lba + fs->sectors_per_block;
	if (lba > 0xFFFFFFFFull || end > 0x100000000ull)
		return VFS_EIO;
	if (fs->dev->total_sectors && end > fs->dev->total_sectors)
		return VFS_EIO;
	if (blk_write(fs->dev, (unsigned int)lba, buf,
		      fs->sectors_per_block) != 0)
		return VFS_EIO;
	return 0;
}

static int ext_group_desc(struct ext_fs *fs, unsigned int group,
			  struct ext_group *out)
{
	unsigned long long byte, block;
	unsigned int off;
	unsigned char *p;

	if (group >= fs->group_count)
		return VFS_EINVAL;
	if (fs->desc_valid && fs->desc_group == group) {
		p = fs->desc;
	} else {
		byte = (unsigned long long)(fs->first_data_block + 1) *
		       fs->block_size + (unsigned long long)group * fs->desc_size;
		block = byte >> fs->block_shift;
		off = (unsigned int)(byte & (fs->block_size - 1));
		if (off + fs->desc_size > fs->block_size)
			return VFS_EINVAL;
		if (ext_read_block(fs, block, ext_buf_b) != 0)
			return VFS_EIO;
		ext_memcopy(fs->desc, ext_buf_b + off, fs->desc_size);
		fs->desc_group = group;
		fs->desc_valid = 1;
		p = fs->desc;
	}
	out->block_bitmap = ext_rd32(p);
	out->inode_bitmap = ext_rd32(p + 4);
	out->inode_table = ext_rd32(p + 8);
	out->free_blocks = ext_rd16(p + 12);
	out->free_inodes = ext_rd16(p + 14);
	out->used_dirs = ext_rd16(p + 16);
	out->flags = ext_rd16(p + 0x12);
	out->itable_unused = ext_rd16(p + 0x1C);
	if (fs->feature_incompat & EXT_FEATURE_INCOMPAT_64BIT) {
		out->block_bitmap |= (unsigned long long)ext_rd32(p + 0x20) << 32;
		out->inode_bitmap |= (unsigned long long)ext_rd32(p + 0x24) << 32;
		out->inode_table |= (unsigned long long)ext_rd32(p + 0x28) << 32;
	}
	return 0;
}

static unsigned long long ext_inode_size_of(const struct ext_inode *in)
{
	return (unsigned long long)in->size_lo |
	       ((unsigned long long)in->size_hi << 32);
}

static int ext_inode_read(struct ext_fs *fs, unsigned int ino,
			  struct ext_inode *out)
{
	unsigned int group, idx, off;
	unsigned long long byte, block;
	struct ext_group gd;
	const unsigned char *p;

	if (!ino || ino > fs->inodes_count)
		return VFS_ENOENT;
	group = (ino - 1) / fs->inodes_per_group;
	idx = (ino - 1) % fs->inodes_per_group;
	if (ext_group_desc(fs, group, &gd) != 0)
		return VFS_EIO;
	byte = gd.inode_table * fs->block_size +
	       (unsigned long long)idx * fs->inode_size;
	block = byte >> fs->block_shift;
	off = (unsigned int)(byte & (fs->block_size - 1));
	if (off + 128 > fs->block_size || fs->inode_size > fs->block_size)
		return VFS_EIO;
	if (ext_read_block(fs, block, ext_buf_b) != 0)
		return VFS_EIO;
	p = ext_buf_b + off;
	ext_memzero(out, sizeof(*out));
	out->ino = ino;
	out->mode = ext_rd16(p);
	out->size_lo = ext_rd32(p + 4);
	out->dtime = ext_rd32(p + 0x14);
	out->links = ext_rd16(p + 0x1A);
	out->blocks_lo = ext_rd32(p + 0x1C);
	out->flags = ext_rd32(p + 0x20);
	{
		unsigned int i;

		for (i = 0; i < 15; i++)
			out->block[i] = ext_rd32(p + 0x28 + i * 4);
	}
	out->generation = ext_rd32(p + 0x64);
	out->size_hi = ext_rd32(p + 0x6C);
	out->blocks_hi = ext_rd16(p + 0x74);
	out->file_acl_lo = ext_rd32(p + 0x68);
	out->file_acl_hi = ext_rd16(p + 0x76);
	if (fs->inode_size >= 130 && off + 0x82 <= fs->block_size)
		out->extra_isize = ext_rd16(p + 0x80);
	return 0;
}

static int ext_inode_is_dir(const struct ext_inode *in)
{
	return (in->mode & 0xF000) == 0x4000;
}

static int ext_inode_is_reg(const struct ext_inode *in)
{
	return (in->mode & 0xF000) == 0x8000;
}

static int ext_inode_is_link(const struct ext_inode *in)
{
	return (in->mode & 0xF000) == 0xA000;
}

/* ---- block mapping ---- */

static int ext_map_indirect(struct ext_fs *fs, unsigned int block,
			    unsigned int index, unsigned int *next)
{
	if (!block)
		return 0;       /* hole */
	if (block >= fs->blocks_count)
		return VFS_EIO;
	if (index >= fs->block_size / 4)
		return VFS_EINVAL;
	if (ext_read_block(fs, block, ext_buf_b) != 0)
		return VFS_EIO;
	*next = ext_rd32(ext_buf_b + index * 4);
	return 0;
}

static int ext_map_block_map(struct ext_fs *fs, const struct ext_inode *in,
			     unsigned int lblk, unsigned int *run)
{
	unsigned int per = fs->block_size / 4;
	unsigned int i1, i2, i3, b1, b2, phys;
	int r;

	*run = 1;
	if (lblk < 12) {
		*run = 1;
		return (int)in->block[lblk];
	}
	lblk -= 12;
	if (lblk < per) {
		r = ext_map_indirect(fs, in->block[12], lblk, &phys);
		return r ? r : (int)phys;
	}
	lblk -= per;
	if (lblk < per * per) {
		i1 = lblk / per;
		i2 = lblk % per;
		r = ext_map_indirect(fs, in->block[13], i1, &b1);
		if (r || !b1)
			return r;
		r = ext_map_indirect(fs, b1, i2, &phys);
		return r ? r : (int)phys;
	}
	lblk -= per * per;
	if (lblk < per * per * per) {
		i1 = lblk / (per * per);
		i2 = (lblk / per) % per;
		i3 = lblk % per;
		r = ext_map_indirect(fs, in->block[14], i1, &b1);
		if (r || !b1)
			return r;
		r = ext_map_indirect(fs, b1, i2, &b2);
		if (r || !b2)
			return r;
		r = ext_map_indirect(fs, b2, i3, &phys);
		return r ? r : (int)phys;
	}
	return VFS_EINVAL;
}

/* Parse one extent-tree node.  Returns the physical block (0 for a hole) and
 * the number of contiguous logical blocks from lblk. */
static int ext_extent_node(struct ext_fs *fs, const unsigned char *node,
			   unsigned int lblk, unsigned int *run,
			   int *unwritten)
{
	unsigned int entries, max, depth, i, level = 0;
	const unsigned char *p = node;

	for (;;) {
		unsigned int magic = ext_rd16(p);
		entries = ext_rd16(p + 2);
		max = ext_rd16(p + 4);
		depth = ext_rd16(p + 6);
		if (magic != EXT_EXTENT_MAGIC || depth > EXT_EXTENT_DEPTH_MAX ||
		    !max || entries > max || max > (fs->block_size - 12) / 12)
			return VFS_EIO;
		if (!depth) {
			unsigned int best_lblk = 0;
			unsigned long long best_phys = 0;
			unsigned int best_len = 0;
			int found = 0;

			for (i = 0; i < entries; i++) {
				const unsigned char *e = p + 12 + i * 12;
				unsigned int elblk = ext_rd32(e);
				unsigned int elen = ext_rd16(e + 4);
				unsigned int range = elen > 32768 ?
						    elen - 32768 : elen;
				unsigned long long ephys =
					((unsigned long long)ext_rd16(e + 6) << 32) |
					ext_rd32(e + 8);

				if (!range || lblk < elblk ||
				    lblk >= elblk + range)
					continue;
				best_lblk = elblk;
				best_len = elen;
				best_phys = ephys;
				found = 1;
				break;
			}
			if (!found) {
				*run = 1;
				*unwritten = 0;
				return 0;       /* sparse hole */
			}
			if (best_len > 32768) {
				best_len -= 32768;
				*unwritten = 1;
			} else {
				*unwritten = 0;
			}
			if (!best_len || best_phys > 0x7FFFFFFFull ||
			    best_phys >= fs->blocks_count ||
			    best_phys + best_len > fs->blocks_count)
				return VFS_EIO;
			*run = best_len - (lblk - best_lblk);
			return (int)(best_phys + (lblk - best_lblk));
		}
		if (++level > EXT_EXTENT_DEPTH_MAX + 1)
			return VFS_EIO;
		/* Index node: pick the last entry whose first logical block is
		 * <= lblk.  The child is a block number. */
		{
			unsigned long long child_blk = 0;

			for (i = 0; i < entries; i++) {
				const unsigned char *e = p + 12 + i * 12;
				unsigned int first = ext_rd32(e);

				if (first > lblk)
					break;
				child_blk =
					((unsigned long long)ext_rd16(e + 8) << 32) |
					ext_rd32(e + 4);
			}
			if (!child_blk) {
				/* A hole before the first extent. */
				*run = 1;
				*unwritten = 0;
				return 0;
			}
			if (ext_read_block(fs, child_blk, ext_buf_b) != 0)
				return VFS_EIO;
			p = ext_buf_b;
		}
	}
}

static int ext_map_block(struct ext_fs *fs, const struct ext_inode *in,
			 unsigned int lblk, unsigned int *run, int *unwritten)
{
	if (in->flags & EXT_EXTENTS_FL) {
		int r = ext_extent_node(fs, (const unsigned char *)in->block,
					lblk, run, unwritten);
		if (r < 0)
			return r;
		return r;
	}
	*unwritten = 0;
	return ext_map_block_map(fs, in, lblk, run);
}

/* ---- file data ---- */

static int ext_read_data(struct ext_fs *fs, const struct ext_inode *in,
			 unsigned long long off, void *dst, unsigned int len)
{
	unsigned long long size = ext_inode_size_of(in);
	unsigned char *out = (unsigned char *)dst;
	unsigned int done = 0;

	if (off >= size)
		return 0;
	if ((unsigned long long)len > size - off)
		len = (unsigned int)(size - off);
	while (done < len) {
		unsigned long long loff = off + done;
		unsigned int lblk, boff, run, n, phys;
		int unwritten, r;

		if (loff >> 32)
			return VFS_EINVAL;
		lblk = (unsigned int)(loff >> fs->block_shift);
		boff = (unsigned int)(loff & (fs->block_size - 1));
		r = ext_map_block(fs, in, lblk, &run, &unwritten);
		if (r < 0)
			return r;
		phys = (unsigned int)r;
		if (!phys || unwritten) {
			n = fs->block_size - boff;
			if (n > len - done)
				n = len - done;
			ext_memzero(out + done, n);
		} else if (boff == 0 && len - done >= fs->block_size &&
			   run > 1) {
			unsigned int maxblk = (len - done) >> fs->block_shift;
			unsigned int cap = EXT_IO_CHUNK_SECTORS /
					   fs->sectors_per_block;

			if (!cap)
				cap = 1;
			unsigned long long lba, sectors;

			n = run;
			if (n > maxblk)
				n = maxblk;
			if (n > cap)
				n = cap;
			if ((unsigned long long)phys + n > fs->blocks_count)
				return VFS_EIO;
			sectors = (unsigned long long)n * fs->sectors_per_block;
			lba = (unsigned long long)fs->part_lba +
			      (unsigned long long)phys * fs->sectors_per_block;
			if (lba > 0xFFFFFFFFull || lba + sectors > 0x100000000ull)
				return VFS_EIO;
			if (fs->dev->total_sectors &&
			    lba + sectors > fs->dev->total_sectors)
				return VFS_EIO;
			if (blk_read(fs->dev, (unsigned int)lba, out + done,
				     (unsigned int)sectors) != 0)
				return VFS_EIO;
			n <<= fs->block_shift;
		} else {
			if (ext_read_block(fs, phys, ext_buf_a) != 0)
				return VFS_EIO;
			fs->dir_buf_valid = 0;
			n = fs->block_size - boff;
			if (n > len - done)
				n = len - done;
			ext_memcopy(out + done, ext_buf_a + boff, n);
		}
		done += n;
	}
	return (int)done;
}

/* ---- directories ---- */

/* Map and read one logical directory block.  A hole reads as zeros (an
 * empty directory block). */
static int ext_dir_load(struct ext_fs *fs, const struct ext_inode *dir,
			unsigned int lblk, void *buf)
{
	unsigned int run = 1, phys;
	int unwritten = 0, r;

	r = ext_map_block(fs, dir, lblk, &run, &unwritten);
	if (r < 0)
		return r;
	phys = (unsigned int)r;
	if (!phys || unwritten) {
		ext_memzero(buf, fs->block_size);
		return 0;
	}
	return ext_read_block(fs, phys, buf);
}

/* Read the directory entry at the cursor and advance it.  Returns 1 with a
 * non-dot entry, 0 at the end, or a negative VFS_E* on an I/O error. */
static int ext_dir_next(struct ext_fs *fs, const struct ext_inode *dir,
			struct ext_dir_cursor *cur, struct ext_dirent *de,
			int want_meta, int keep_dots)
{
	unsigned long long nblocks64;
	unsigned int nblocks;

	nblocks64 = (ext_inode_size_of(dir) + fs->block_size - 1) >>
		    fs->block_shift;
	if (nblocks64 > 0xFFFFFFFFull)
		nblocks = 0xFFFFFFFFu;
	else
		nblocks = (unsigned int)nblocks64;

	for (;;) {
		const unsigned char *p;
		unsigned int ino, rec, nl, off;
		int filetype = (fs->feature_incompat &
				EXT_FEATURE_INCOMPAT_FILETYPE) != 0;

		if (cur->lblk >= nblocks)
			return 0;
		if (!fs->dir_buf_valid || fs->dir_buf_lblk != cur->lblk ||
		    fs->dir_buf_ino != dir->ino) {
			if (ext_dir_load(fs, dir, cur->lblk, ext_buf_a) != 0)
				return VFS_EIO;
			fs->dir_buf_lblk = cur->lblk;
			fs->dir_buf_ino = dir->ino;
			fs->dir_buf_valid = 1;
		}
		off = cur->off;
		if (off + 8 > fs->block_size) {
			cur->lblk++;
			cur->off = 0;
			continue;
		}
		p = ext_buf_a + off;
		ino = ext_rd32(p);
		rec = ext_rd16(p + 4);
		nl = filetype ? (unsigned int)p[6] : ext_rd16(p + 6);
		if (rec < 8 || (rec & 3) || off + rec > fs->block_size ||
		    nl > EXT_NAME_MAX || 8 + nl > rec) {
			/* A malformed entry: skip the rest of this block. */
			cur->lblk++;
			cur->off = 0;
			continue;
		}
		cur->off = off + rec;
		if (!ino || !nl)
			continue;
		if (!keep_dots && nl == 1 && p[8] == '.')
			continue;
		if (!keep_dots && nl == 2 && p[8] == '.' && p[9] == '.')
			continue;
		if (ino > fs->inodes_count)
			continue;
		if (de) {
			ext_memcopy(de->name, p + 8, nl);
			de->name[nl] = '\0';
			de->name_len = nl;
			de->ino = ino;
			de->size = 0;
			de->is_dir = 0;
		}
		if (want_meta) {
			struct ext_inode child;

			if (ext_inode_read(fs, ino, &child) != 0)
				return VFS_EIO;
			if (!child.links || child.dtime)
				continue;
			if (de) {
				de->is_dir = (unsigned int)ext_inode_is_dir(&child);
				if (ext_inode_is_reg(&child) ||
				    ext_inode_is_link(&child)) {
					unsigned long long sz =
						ext_inode_size_of(&child);
					de->size = sz > 0xFFFFFFFFull ?
						   0xFFFFFFFFu : (unsigned int)sz;
				}
			}
		}
		return 1;
	}
}

static int ext_find_in_dir(struct ext_fs *fs, const struct ext_inode *dir,
			   const char *name, unsigned int *out_ino)
{
	struct ext_dir_cursor cur = { 0, 0 };
	struct ext_dirent de;
	unsigned int nlen = ext_strlen(name);
	int dots = (nlen == 1 && name[0] == '.') ||
		   (nlen == 2 && name[0] == '.' && name[1] == '.');

	for (;;) {
		int r = ext_dir_next(fs, dir, &cur, &de, 0, dots);

		if (r < 0)
			return r;
		if (!r)
			return VFS_ENOENT;
		if (de.name_len == nlen && ext_streq(de.name, nlen, name)) {
			*out_ino = de.ino;
			return 0;
		}
	}
}

/* ---- path resolution (follows symlinks) ---- */

static int ext_read_link(struct ext_fs *fs, const struct ext_inode *in,
			 char *out, unsigned int max)
{
	unsigned long long size = ext_inode_size_of(in);

	if (size >= max || in->flags & EXT_INLINE_DATA_FL)
		return VFS_EINVAL;
	/* Fast symlink: the target lives in i_block and i_blocks is zero. */
	if (!in->blocks_lo && !in->blocks_hi && size <= 60) {
		ext_memcopy(out, in->block, (unsigned int)size);
	} else {
		int r = ext_read_data(fs, in, 0, out, (unsigned int)size);

		if (r < 0)
			return r;
	}
	out[size] = '\0';
	return (int)size;
}

static void ext_prefix_push(char *prefix, unsigned int *len, const char *comp)
{
	unsigned int clen = ext_strlen(comp);
	unsigned int n = *len;

	if (n) {
		if (n + 1 >= VFS_PATH_MAX)
			return;
		prefix[n++] = '/';
	}
	if (n + clen + 1 > VFS_PATH_MAX)
		return;
	ext_memcopy(prefix + n, comp, clen);
	n += clen;
	prefix[n] = '\0';
	*len = n;
}

static void ext_prefix_pop(char *prefix, unsigned int *len)
{
	unsigned int n = *len;

	while (n > 0 && prefix[n - 1] != '/')
		n--;
	if (n > 0)
		n--;
	prefix[n] = '\0';
	*len = n;
}

static int ext_resolve(struct ext_fs *fs, const char *path,
		       unsigned int *out_ino)
{
	unsigned int loops;

	if (!path || path[0] == '\0') {
		*out_ino = EXT_ROOT_INO;
		return 0;
	}
	ext_copy_str(ext_work, sizeof(ext_work), path);
	for (loops = 0; loops < 16; loops++) {
		const char *p = ext_work;
		unsigned int ino = EXT_ROOT_INO;
		unsigned int plen = 0;

		ext_prefix[0] = '\0';
		for (;;) {
			const char *comp;
			char cbuf[EXT_NAME_MAX + 1];
			unsigned int clen;
			struct ext_inode cur, child;
			unsigned int child_ino;

			while (*p == '/')
				p++;
			if (!*p) {
				*out_ino = ino;
				return 0;
			}
			comp = p;
			while (*p && *p != '/')
				p++;
			clen = (unsigned int)(p - comp);
			if (clen > EXT_NAME_MAX)
				return VFS_ENOENT;
			ext_memcopy(cbuf, comp, clen);
			cbuf[clen] = '\0';
			if (clen == 1 && cbuf[0] == '.')
				continue;
			if (ext_inode_read(fs, ino, &cur) != 0)
				return VFS_EIO;
			if (!ext_inode_is_dir(&cur))
				return VFS_ENOENT;
			if (clen == 2 && cbuf[0] == '.' && cbuf[1] == '.') {
				if (ext_find_in_dir(fs, &cur, "..", &child_ino) != 0)
					return VFS_ENOENT;
				ino = child_ino;
				ext_prefix_pop(ext_prefix, &plen);
				continue;
			}
			{
				int r = ext_find_in_dir(fs, &cur, cbuf,
							&child_ino);

				if (r < 0)
					return r;
			}
			if (ext_inode_read(fs, child_ino, &child) != 0)
				return VFS_EIO;
			if (ext_inode_is_link(&child)) {
				int r = ext_read_link(fs, &child, ext_target,
						      sizeof(ext_target));

				if (r < 0)
					return r;
				if (!ext_target[0])
					return VFS_ENOENT;
				{
					unsigned int o = 0, i;
					const char *rest = p;
					int over = 0;

					if (ext_target[0] != '/') {
						for (i = 0; i < plen; i++) {
							if (o + 1 >= sizeof(ext_new)) {
								over = 1;
								break;
							}
							ext_new[o++] = ext_prefix[i];
						}
						if (!over && o) {
							if (o + 1 >= sizeof(ext_new))
								over = 1;
							else
								ext_new[o++] = '/';
						}
					}
					for (i = 0; ext_target[i] && !over; i++) {
						if (o + 1 >= sizeof(ext_new))
							over = 1;
						else
							ext_new[o++] = ext_target[i];
					}
					while (*rest && !over) {
						if (o + 1 >= sizeof(ext_new))
							over = 1;
						else
							ext_new[o++] = *rest++;
					}
					ext_new[o] = '\0';
					if (over)
						return VFS_EINVAL;
					ext_copy_str(ext_work, sizeof(ext_work),
						     ext_new);
				}
				break;  /* restart resolution */
			}
			ino = child_ino;
			if (plen + clen + 2 > VFS_PATH_MAX)
				return VFS_EINVAL;
			ext_prefix_push(ext_prefix, &plen, cbuf);
		}
	}
	return VFS_EINVAL;      /* symlink loop */
}

/* ---- write support ---- */

static void ext_put16(unsigned char *p, unsigned int v)
{
	p[0] = (unsigned char)(v & 0xFF);
	p[1] = (unsigned char)((v >> 8) & 0xFF);
}

static void ext_put32(unsigned char *p, unsigned int v)
{
	p[0] = (unsigned char)(v & 0xFF);
	p[1] = (unsigned char)((v >> 8) & 0xFF);
	p[2] = (unsigned char)((v >> 16) & 0xFF);
	p[3] = (unsigned char)((v >> 24) & 0xFF);
}

/* Linux crc16 for ext4 group-descriptor checksums (GDT_CSUM). */
static unsigned int ext_crc16(unsigned int crc, const void *buf,
			      unsigned int len)
{
	const unsigned char *p = (const unsigned char *)buf;

	while (len--) {
		unsigned int i;

		crc ^= *p++;
		for (i = 0; i < 8; i++)
			crc = (crc >> 1) ^ ((crc & 1) ? 0xA001u : 0);
	}
	return crc;
}

static unsigned int ext_group_csum(struct ext_fs *fs, unsigned int group,
				   const unsigned char *p)
{
	unsigned char gb[4];
	unsigned int crc;

	gb[0] = (unsigned char)(group & 0xFF);
	gb[1] = (unsigned char)((group >> 8) & 0xFF);
	gb[2] = (unsigned char)((group >> 16) & 0xFF);
	gb[3] = (unsigned char)((group >> 24) & 0xFF);
	crc = ext_crc16(0xFFFF, fs->uuid, sizeof(fs->uuid));
	crc = ext_crc16(crc, gb, sizeof(gb));
	crc = ext_crc16(crc, p, 0x1E);
	if (fs->desc_size > 32)
		crc = ext_crc16(crc, p + 0x20, fs->desc_size - 0x20);
	return crc;
}

static int ext_group_write(struct ext_fs *fs, unsigned int group,
			   const struct ext_group *gd)
{
	unsigned long long byte, block;
	unsigned int off;
	unsigned char *p;

	if (group >= fs->group_count)
		return VFS_EINVAL;
	byte = (unsigned long long)(fs->first_data_block + 1) *
	       fs->block_size + (unsigned long long)group * fs->desc_size;
	block = byte >> fs->block_shift;
	off = (unsigned int)(byte & (fs->block_size - 1));
	if (off + fs->desc_size > fs->block_size)
		return VFS_EINVAL;
	if (ext_read_block(fs, block, ext_buf_c) != 0)
		return VFS_EIO;
	p = ext_buf_c + off;
	ext_put32(p, (unsigned int)gd->block_bitmap);
	ext_put32(p + 4, (unsigned int)gd->inode_bitmap);
	ext_put32(p + 8, (unsigned int)gd->inode_table);
	ext_put16(p + 12, gd->free_blocks);
	ext_put16(p + 14, gd->free_inodes);
	ext_put16(p + 16, gd->used_dirs);
	ext_put16(p + 0x12, gd->flags);
	ext_put16(p + 0x1C, gd->itable_unused);
	if (fs->feature_incompat & EXT_FEATURE_INCOMPAT_64BIT) {
		ext_put32(p + 0x20, (unsigned int)(gd->block_bitmap >> 32));
		ext_put32(p + 0x24, (unsigned int)(gd->inode_bitmap >> 32));
		ext_put32(p + 0x28, (unsigned int)(gd->inode_table >> 32));
		ext_put16(p + 0x2A, 0);
		ext_put16(p + 0x2C, 0);   /* free_blocks_count_hi */
		ext_put16(p + 0x2E, 0);   /* free_inodes_count_hi */
		ext_put16(p + 0x30, 0);   /* used_dirs_count_hi */
		ext_put16(p + 0x32, 0);   /* itable_unused_hi */
	}
	if (fs->feature_ro_compat & EXT_FEATURE_RO_GDT_CSUM) {
		ext_put16(p + 0x1E, 0);
		ext_put16(p + 0x1E, ext_group_csum(fs, group, p));
	}
	if (ext_write_block(fs, block, ext_buf_c) != 0)
		return VFS_EIO;
	fs->desc_valid = 0;
	return 0;
}

static int ext_sb_sync(struct ext_fs *fs)
{
	unsigned char *s;

	if (!fs->writable)
		return 0;
	if (blk_read(fs->dev, fs->part_lba + 2, ext_buf_c, 2) != 0)
		return VFS_EIO;
	s = ext_buf_c;
	ext_put32(s + 0x0C, fs->free_blocks_count);
	ext_put32(s + 0x10, fs->free_inodes_count);
	if (fs->feature_incompat & EXT_FEATURE_INCOMPAT_64BIT)
		ext_put32(s + 0x158, 0);
	ext_put16(s + 0x3A, 1);         /* clean */
	if (blk_write(fs->dev, fs->part_lba + 2, s, 2) != 0)
		return VFS_EIO;
	return 0;
}

static int ext_bitmap_get(const unsigned char *map, unsigned int bit)
{
	return (map[bit >> 3] >> (bit & 7)) & 1;
}

static void ext_bitmap_put(unsigned char *map, unsigned int bit, int set)
{
	if (set)
		map[bit >> 3] |= (unsigned char)(1u << (bit & 7));
	else
		map[bit >> 3] &= (unsigned char)~(1u << (bit & 7));
}

static unsigned int ext_group_blocks(struct ext_fs *fs, unsigned int group)
{
	unsigned int start = group * fs->blocks_per_group +
			     fs->first_data_block;

	if (start >= fs->blocks_count)
		return 0;
	if ((unsigned long long)start + fs->blocks_per_group >
	    fs->blocks_count)
		return (unsigned int)(fs->blocks_count - start);
	return fs->blocks_per_group;
}

/* Same sparse-superblock group set as the formatter. */
static unsigned int ext_sparse_group(unsigned int g)
{
	unsigned int base;

	if (g <= 1)
		return 1;
	for (base = 3; base <= 7; base += 2) {
		unsigned int n = g;

		while (n % base == 0)
			n /= base;
		if (n == 1)
			return 1;
	}
	return 0;
}

/* Build the block bitmap of a BLOCK_UNINIT group.  This is only safe for a
 * layout without flex_bg and resize_inode, where every metadata block of
 * the group lives in the group itself; those are exactly the volumes the
 * in-tree formatter creates.  A Linux flex_bg volume keeps its BLOCK_UNINIT
 * groups out of the allocator (0 = not initialised). */
static int ext_block_bitmap_init(struct ext_fs *fs, unsigned int group,
				 struct ext_group *gd)
{
	unsigned int gstart, gblocks, gdt_blocks, it_blocks;
	unsigned int off, i;

	if (group == 0 ||
	    (fs->feature_incompat & EXT_FEATURE_INCOMPAT_FLEX_BG) ||
	    (fs->feature_compat & EXT_FEATURE_COMPAT_RESIZE_INODE))
		return 0;
	gstart = group * fs->blocks_per_group + fs->first_data_block;
	gblocks = ext_group_blocks(fs, group);
	if (!gblocks)
		return VFS_EIO;
	gdt_blocks = (fs->group_count * fs->desc_size +
		      fs->block_size - 1) / fs->block_size;
	it_blocks = fs->inodes_per_group * fs->inode_size / fs->block_size;
	if ((unsigned long long)it_blocks * fs->block_size !=
	    (unsigned long long)fs->inodes_per_group * fs->inode_size)
		return 0;
	ext_memzero(ext_buf_c, fs->block_size);
	if (ext_sparse_group(group)) {
		for (i = 0; i < 1 + gdt_blocks && i < gblocks; i++)
			ext_bitmap_put(ext_buf_c, i, 1);
	}
	if (gd->block_bitmap < gstart ||
	    gd->block_bitmap - gstart >= gblocks)
		return 0;
	ext_bitmap_put(ext_buf_c, (unsigned int)(gd->block_bitmap - gstart), 1);
	if (gd->inode_bitmap < gstart ||
	    gd->inode_bitmap - gstart >= gblocks)
		return 0;
	ext_bitmap_put(ext_buf_c, (unsigned int)(gd->inode_bitmap - gstart), 1);
	if (gd->inode_table < gstart ||
	    gd->inode_table - gstart + it_blocks > gblocks)
		return 0;
	off = (unsigned int)(gd->inode_table - gstart);
	for (i = 0; i < it_blocks; i++)
		ext_bitmap_put(ext_buf_c, off + i, 1);
	/* Padding bits past the last physical block of the group. */
	for (i = gblocks; i < fs->block_size * 8; i++)
		ext_bitmap_put(ext_buf_c, i, 1);
	if (ext_write_block(fs, gd->block_bitmap, ext_buf_c) != 0)
		return VFS_EIO;
	gd->flags &= ~EXT_BG_BLOCK_UNINIT;
	if (ext_group_write(fs, group, gd) != 0)
		return VFS_EIO;
	return 1;
}

/* Allocate up to want contiguous free blocks.  Returns 1 when it allocated
 * something, 0 when the disk is full, or a negative VFS_E* on I/O error. */
static int ext_alloc_run(struct ext_fs *fs, unsigned int want,
			 unsigned int *start_out, unsigned int *got_out)
{
	unsigned int g;

	if (!want) {
		*got_out = 0;
		return 0;
	}
	for (g = 0; g < fs->group_count; g++) {
		unsigned int group = (fs->alloc_group_hint + g) %
				     fs->group_count;
		struct ext_group gd;
		unsigned int group_start, group_blocks, bit;
		unsigned int best = 0, best_len = 0, run = 0;
		unsigned int run_start = 0;
		unsigned char *map;

		if (ext_group_desc(fs, group, &gd) != 0)
			return VFS_EIO;
		if (!gd.free_blocks)
			continue;
		if (gd.flags & EXT_BG_BLOCK_UNINIT) {
			int br = ext_block_bitmap_init(fs, group, &gd);

			if (br < 0)
				return br;
			if (!br)
				continue;
		}
		group_start = group * fs->blocks_per_group +
			      fs->first_data_block;
		group_blocks = ext_group_blocks(fs, group);
		if (!group_blocks)
			continue;
		if (ext_read_block(fs, gd.block_bitmap, ext_buf_c) != 0)
			return VFS_EIO;
		map = ext_buf_c;
		for (bit = 0; bit < group_blocks; bit++) {
			if (!ext_bitmap_get(map, bit)) {
				if (!run)
					run_start = bit;
				run++;
				if (run >= want)
					break;
			} else {
				if (run > best_len) {
					best_len = run;
					best = run_start;
				}
				run = 0;
			}
		}
		if (run > best_len) {
			best_len = run;
			best = run_start;
		}
		if (!best_len)
			continue;
		if (best_len > want)
			best_len = want;
		for (bit = 0; bit < best_len; bit++)
			ext_bitmap_put(map, best + bit, 1);
		if (ext_write_block(fs, gd.block_bitmap, map) != 0)
			return VFS_EIO;
		if (gd.free_blocks < best_len)
			return VFS_EIO;
		gd.free_blocks -= best_len;
		if (ext_group_write(fs, group, &gd) != 0)
			return VFS_EIO;
		if (fs->free_blocks_count < best_len)
			return VFS_EIO;
		fs->free_blocks_count -= best_len;
		fs->alloc_group_hint = group;
		*start_out = group_start + best;
		*got_out = best_len;
		return 1;
	}
	return 0;
}

static int ext_free_run(struct ext_fs *fs, unsigned int start,
			unsigned int count)
{
	while (count) {
		unsigned int group, bit, n, group_blocks;
		unsigned int start_block = start - fs->first_data_block;
		struct ext_group gd;
		unsigned char *map;

		if (start < fs->first_data_block || start >= fs->blocks_count)
			return VFS_EINVAL;
		group = start_block / fs->blocks_per_group;
		bit = start_block % fs->blocks_per_group;
		group_blocks = ext_group_blocks(fs, group);
		if (bit >= group_blocks)
			return VFS_EINVAL;
		n = count;
		if (n > group_blocks - bit)
			n = group_blocks - bit;
		if (ext_group_desc(fs, group, &gd) != 0)
			return VFS_EIO;
		if (gd.flags & EXT_BG_BLOCK_UNINIT) {
			int br = ext_block_bitmap_init(fs, group, &gd);

			if (br <= 0)
				return br < 0 ? br : VFS_EIO;
		}
		if (ext_read_block(fs, gd.block_bitmap, ext_buf_c) != 0)
			return VFS_EIO;
		map = ext_buf_c;
		{
			unsigned int i, cleared = 0;

			for (i = 0; i < n; i++) {
				if (ext_bitmap_get(map, bit + i)) {
					ext_bitmap_put(map, bit + i, 0);
					cleared++;
				}
			}
			if (cleared) {
				if (ext_write_block(fs, gd.block_bitmap,
						    map) != 0)
					return VFS_EIO;
				gd.free_blocks += cleared;
				if (ext_group_write(fs, group, &gd) != 0)
					return VFS_EIO;
				fs->free_blocks_count += cleared;
			}
		}
		start += n;
		count -= n;
	}
	return 0;
}

/* A group formatted with GDT_CSUM starts with its inode table marked
 * INODE_UNINIT: the formatter skipped the zero fill.  Zero it now, before
 * the first inode is taken from that group, and clear the flag. */
static int ext_inode_table_init(struct ext_fs *fs, unsigned int group,
				struct ext_group *gd)
{
	unsigned int blocks = fs->inodes_per_group * fs->inode_size;
	unsigned int valid = fs->inodes_per_group;
	unsigned int i, nblocks;

	if (!fs->block_size || (blocks % fs->block_size) != 0)
		return VFS_EIO;
	nblocks = blocks / fs->block_size;
	for (i = 0; i < nblocks; i++) {
		ext_memzero(ext_buf_a, fs->block_size);
		if (ext_write_block(fs, gd->inode_table + i,
				    ext_buf_a) != 0)
			return VFS_EIO;
	}
	/* An INODE_UNINIT group's inode bitmap is not initialised either.
	 * Its inodes are all free and the padding bits past the group's
	 * inode count must be set. */
	if (group * fs->inodes_per_group >= fs->inodes_count)
		return VFS_EIO;
	if (valid > fs->inodes_count - group * fs->inodes_per_group)
		valid = fs->inodes_count - group * fs->inodes_per_group;
	if (ext_read_block(fs, gd->inode_bitmap, ext_buf_c) != 0)
		return VFS_EIO;
	ext_memzero(ext_buf_c, fs->block_size);
	for (i = valid; i < fs->block_size * 8; i++)
		ext_bitmap_put(ext_buf_c, i, 1);
	if (ext_write_block(fs, gd->inode_bitmap, ext_buf_c) != 0)
		return VFS_EIO;
	gd->flags &= ~EXT_BG_INODE_UNINIT;
	gd->flags |= EXT_BG_INODE_ZEROED;
	gd->itable_unused = 0;
	return ext_group_write(fs, group, gd);
}

static int ext_inode_bitmap_alloc(struct ext_fs *fs, unsigned int *ino_out)
{
	unsigned int g;

	for (g = 0; g < fs->group_count; g++) {
		unsigned int group = (fs->inode_group_hint + g) %
				     fs->group_count;
		struct ext_group gd;
		unsigned int bit, base;
		unsigned char *map;

		if (ext_group_desc(fs, group, &gd) != 0)
			return VFS_EIO;
		if (!gd.free_inodes)
			continue;
		if (gd.flags & EXT_BG_INODE_UNINIT) {
			if (ext_inode_table_init(fs, group, &gd) != 0)
				return VFS_EIO;
		}
		base = group * fs->inodes_per_group;
		if (base >= fs->inodes_count)
			continue;
		if (ext_read_block(fs, gd.inode_bitmap, ext_buf_c) != 0)
			return VFS_EIO;
		map = ext_buf_c;
		for (bit = 0; bit < fs->inodes_per_group; bit++) {
			if (base + bit + 1 > fs->inodes_count)
				break;
			if (ext_bitmap_get(map, bit))
				continue;
			ext_bitmap_put(map, bit, 1);
			if (ext_write_block(fs, gd.inode_bitmap, map) != 0)
				return VFS_EIO;
			gd.free_inodes--;
			/* The table is fully initialised for this group, so
			 * there is no unused tail e2fsck must skip. */
			gd.itable_unused = 0;
			if (ext_group_write(fs, group, &gd) != 0)
				return VFS_EIO;
			fs->free_inodes_count--;
			fs->inode_group_hint = group;
			*ino_out = base + bit + 1;
			return 1;
		}
	}
	return 0;
}

static int ext_inode_bitmap_free(struct ext_fs *fs, unsigned int ino)
{
	unsigned int group, bit;
	struct ext_group gd;
	unsigned char *map;

	if (!ino || ino > fs->inodes_count)
		return VFS_EINVAL;
	group = (ino - 1) / fs->inodes_per_group;
	bit = (ino - 1) % fs->inodes_per_group;
	if (ext_group_desc(fs, group, &gd) != 0)
		return VFS_EIO;
	if (ext_read_block(fs, gd.inode_bitmap, ext_buf_c) != 0)
		return VFS_EIO;
	map = ext_buf_c;
	if (!ext_bitmap_get(map, bit))
		return 0;
	ext_bitmap_put(map, bit, 0);
	if (ext_write_block(fs, gd.inode_bitmap, map) != 0)
		return VFS_EIO;
	gd.free_inodes++;
	if (ext_group_write(fs, group, &gd) != 0)
		return VFS_EIO;
	fs->free_inodes_count++;
	return 0;
}

static int ext_inode_write(struct ext_fs *fs, unsigned int ino,
			   const struct ext_inode *in, int zero)
{
	unsigned int group, idx, off, i;
	unsigned long long byte, block;
	struct ext_group gd;
	unsigned char *p;

	if (!ino || ino > fs->inodes_count)
		return VFS_EINVAL;
	group = (ino - 1) / fs->inodes_per_group;
	idx = (ino - 1) % fs->inodes_per_group;
	if (ext_group_desc(fs, group, &gd) != 0)
		return VFS_EIO;
	byte = gd.inode_table * fs->block_size +
	       (unsigned long long)idx * fs->inode_size;
	block = byte >> fs->block_shift;
	off = (unsigned int)(byte & (fs->block_size - 1));
	if (off + fs->inode_size > fs->block_size)
		return VFS_EIO;
	if (ext_read_block(fs, block, ext_buf_b) != 0)
		return VFS_EIO;
	p = ext_buf_b + off;
	if (zero) {
		ext_memzero(p, fs->inode_size);
		if (fs->inode_size >= 130)
			ext_put16(p + 0x80, 32);
		ext_put16(p + 0x02, 0);          /* uid */
		ext_put16(p + 0x18, 0);          /* gid */
		ext_put32(p + 0x64, in->generation);
	}
	ext_put16(p, in->mode);
	ext_put32(p + 4, in->size_lo);
	ext_put32(p + 0x14, in->dtime);
	ext_put16(p + 0x1A, in->links);
	ext_put32(p + 0x1C, in->blocks_lo);
	ext_put32(p + 0x20, in->flags);
	for (i = 0; i < 15; i++)
		ext_put32(p + 0x28 + i * 4, in->block[i]);
	ext_put32(p + 0x6C, in->size_hi);
	ext_put32(p + 0x68, in->file_acl_lo);
	ext_put16(p + 0x76, in->file_acl_hi);
	if (fs->feature_incompat & EXT_FEATURE_INCOMPAT_64BIT)
		ext_put16(p + 0x74, (unsigned int)(in->blocks_hi & 0xFFFF));
	return ext_write_block(fs, block, ext_buf_b);
}

static int ext_inode_create(struct ext_fs *fs, unsigned int mode,
			    unsigned int links, unsigned int *ino_out,
			    struct ext_inode *out)
{
	unsigned int ino;
	int r = ext_inode_bitmap_alloc(fs, &ino);

	if (r < 0)
		return r;
	if (!r)
		return VFS_ENOSPC;
	ext_memzero(out, sizeof(*out));
	out->ino = ino;
	out->mode = mode;
	out->links = links;
	out->generation = ++fs->next_generation;
	if (!out->generation)
		out->generation = ++fs->next_generation;
	if (ext_inode_write(fs, ino, out, 1) != 0) {
		ext_inode_bitmap_free(fs, ino);
		return VFS_EIO;
	}
	*ino_out = ino;
	return 0;
}

/* ---- freeing data blocks ---- */

static int ext_free_extent_node(struct ext_fs *fs, unsigned int node_blk,
				unsigned int depth, int is_root,
				const unsigned char *root_data);

static int ext_free_extent_leaf(struct ext_fs *fs, const unsigned char *p,
				unsigned int entries)
{
	unsigned int i;

	for (i = 0; i < entries; i++) {
		const unsigned char *e = p + 12 + i * 12;
		unsigned int len = ext_rd16(e + 4);
		unsigned int start = ext_rd32(e + 8);

		if (ext_rd16(e + 6))
			return VFS_EIO;         /* >32-bit block, unreachable */
		if (len > 32768)
			len -= 32768;
		if (!len)
			continue;
		if (start >= fs->blocks_count ||
		    (unsigned long long)start + len > fs->blocks_count)
			return VFS_EIO;
		if (ext_free_run(fs, start, len) != 0)
			return VFS_EIO;
	}
	return 0;
}

static int ext_free_extent_node(struct ext_fs *fs, unsigned int node_blk,
				unsigned int depth, int is_root,
				const unsigned char *root_data)
{
	unsigned int entries, max, i;
	int r = 0;

	for (i = 0; ; i++) {
		const unsigned char *p;
		unsigned int child = 0;

		if (!is_root) {
			if (ext_read_block(fs, node_blk, ext_buf_b) != 0)
				return VFS_EIO;
			p = ext_buf_b;
		} else {
			p = root_data;
		}
		if (ext_rd16(p) != EXT_EXTENT_MAGIC)
			return VFS_EIO;
		entries = ext_rd16(p + 2);
		max = ext_rd16(p + 4);
		if (depth != ext_rd16(p + 6) || entries > max ||
		    max > (fs->block_size - 12) / 12)
			return VFS_EIO;
		if (i >= entries)
			break;
		if (!depth) {
			r = ext_free_extent_leaf(fs, p, entries);
			break;
		}
		{
			const unsigned char *e = p + 12 + i * 12;

			child = ext_rd32(e + 4);
			if (ext_rd16(e + 8))
				return VFS_EIO;   /* unreachable > 32-bit block */
			if (!child)
				continue;
		}
		r = ext_free_extent_node(fs, child, depth - 1, 0, 0);
		if (r != 0)
			return r;
		if (ext_free_run(fs, child, 1) != 0)
			return VFS_EIO;
	}
	if (!is_root)
		return ext_free_run(fs, node_blk, 1);
	return r;
}

static int ext_free_indirect(struct ext_fs *fs, unsigned int block,
			     unsigned int level)
{
	unsigned int per = fs->block_size / 4;
	unsigned int i;
	int r;

	if (!block)
		return 0;
	if (level) {
		for (i = 0; i < per; i++) {
			unsigned int child;

			if (ext_read_block(fs, block, ext_buf_b) != 0)
				return VFS_EIO;
			child = ext_rd32(ext_buf_b + i * 4);
			if (!child)
				continue;
			if (level > 1) {
				r = ext_free_indirect(fs, child, level - 1);
				if (r != 0)
					return r;
			} else {
				r = ext_free_run(fs, child, 1);
				if (r != 0)
					return r;
			}
		}
	}
	return ext_free_run(fs, block, 1);
}

static int ext_free_inode_data(struct ext_fs *fs, struct ext_inode *in)
{
	unsigned int i;
	int r = 0;

	if (in->flags & EXT_EXTENTS_FL) {
		const unsigned char *p = (const unsigned char *)in->block;

		if (ext_rd16(p) == EXT_EXTENT_MAGIC) {
			unsigned int depth = ext_rd16(p + 6);

			r = ext_free_extent_node(fs, 0, depth, 1, p);
		}
		in->flags &= ~EXT_EXTENTS_FL;
	} else {
		for (i = 0; i < 12; i++)
			if (in->block[i]) {
				r = ext_free_run(fs, in->block[i], 1);
				if (r != 0)
					break;
			}
		if (!r && in->block[12])
			r = ext_free_indirect(fs, in->block[12], 1);
		if (!r && in->block[13])
			r = ext_free_indirect(fs, in->block[13], 2);
		if (!r && in->block[14])
			r = ext_free_indirect(fs, in->block[14], 3);
	}
	if (!r && in->file_acl_lo && !in->file_acl_hi)
		r = ext_free_run(fs, in->file_acl_lo, 1);
	in->file_acl_lo = 0;
	in->file_acl_hi = 0;
	ext_memzero(in->block, sizeof(in->block));
	in->blocks_lo = 0;
	in->blocks_hi = 0;
	in->size_lo = 0;
	in->size_hi = 0;
	return r;
}

/* ---- block-map writers ---- */

static int ext_ensure_indirect(struct ext_fs *fs, unsigned int *slot,
			       unsigned int *meta)
{
	unsigned int phys, got;
	int r;

	if (*slot)
		return 0;
	r = ext_alloc_run(fs, 1, &phys, &got);
	if (r <= 0)
		return r ? r : VFS_ENOSPC;
	ext_memzero(ext_buf_a, fs->block_size);
	fs->dir_buf_valid = 0;
	if (ext_write_block(fs, phys, ext_buf_a) != 0)
		return VFS_EIO;
	*slot = phys;
	(*meta)++;
	return 0;
}

static int ext_set_block(struct ext_fs *fs, struct ext_inode *in,
			 unsigned int lblk, unsigned int phys,
			 unsigned int *meta)
{
	unsigned int per = fs->block_size / 4;
	unsigned int i1, i2, i3, top, mid;
	int r;

	if (lblk < 12) {
		in->block[lblk] = phys;
		return 0;
	}
	lblk -= 12;
	if (lblk < per) {
		r = ext_ensure_indirect(fs, &in->block[12], meta);
		if (r)
			return r;
		if (ext_read_block(fs, in->block[12], ext_buf_b) != 0)
			return VFS_EIO;
		ext_put32(ext_buf_b + lblk * 4, phys);
		return ext_write_block(fs, in->block[12], ext_buf_b);
	}
	lblk -= per;
	if (lblk < per * per) {
		i1 = lblk / per;
		i2 = lblk % per;
		r = ext_ensure_indirect(fs, &in->block[13], meta);
		if (r)
			return r;
		if (ext_read_block(fs, in->block[13], ext_buf_b) != 0)
			return VFS_EIO;
		top = ext_rd32(ext_buf_b + i1 * 4);
		if (!top) {
			r = ext_ensure_indirect(fs, &top, meta);
			if (r)
				return r;
			if (ext_read_block(fs, in->block[13], ext_buf_b) != 0)
				return VFS_EIO;
			ext_put32(ext_buf_b + i1 * 4, top);
			if (ext_write_block(fs, in->block[13], ext_buf_b) != 0)
				return VFS_EIO;
		}
		if (ext_read_block(fs, top, ext_buf_b) != 0)
			return VFS_EIO;
		ext_put32(ext_buf_b + i2 * 4, phys);
		return ext_write_block(fs, top, ext_buf_b);
	}
	lblk -= per * per;
	if (lblk >= per * per * per)
		return VFS_EINVAL;
	i1 = lblk / (per * per);
	i2 = (lblk / per) % per;
	i3 = lblk % per;
	r = ext_ensure_indirect(fs, &in->block[14], meta);
	if (r)
		return r;
	if (ext_read_block(fs, in->block[14], ext_buf_b) != 0)
		return VFS_EIO;
	top = ext_rd32(ext_buf_b + i1 * 4);
	if (!top) {
		r = ext_ensure_indirect(fs, &top, meta);
		if (r)
			return r;
		if (ext_read_block(fs, in->block[14], ext_buf_b) != 0)
			return VFS_EIO;
		ext_put32(ext_buf_b + i1 * 4, top);
		if (ext_write_block(fs, in->block[14], ext_buf_b) != 0)
			return VFS_EIO;
	}
	if (ext_read_block(fs, top, ext_buf_b) != 0)
		return VFS_EIO;
	mid = ext_rd32(ext_buf_b + i2 * 4);
	if (!mid) {
		r = ext_ensure_indirect(fs, &mid, meta);
		if (r)
			return r;
		if (ext_read_block(fs, top, ext_buf_b) != 0)
			return VFS_EIO;
		ext_put32(ext_buf_b + i2 * 4, mid);
		if (ext_write_block(fs, top, ext_buf_b) != 0)
			return VFS_EIO;
	}
	if (ext_read_block(fs, mid, ext_buf_b) != 0)
		return VFS_EIO;
	ext_put32(ext_buf_b + i3 * 4, phys);
	return ext_write_block(fs, mid, ext_buf_b);
}

/* ---- directory entry writers ---- */

static unsigned int ext_dir_rec_len(unsigned int name_len)
{
	return (8 + name_len + 3) & ~3u;
}

static void ext_dir_entry_put_nl(unsigned char *p, unsigned int ino,
				 const char *name, unsigned int nl,
				 unsigned int rec_len, unsigned int type,
				 int filetype)
{
	ext_put32(p, ino);
	ext_put16(p + 4, rec_len);
	if (filetype) {
		p[6] = (unsigned char)(nl & 0xFF);
		p[7] = (unsigned char)type;
	} else {
		ext_put16(p + 6, nl);
	}
	ext_memcopy(p + 8, name, nl);
	if (rec_len > 8 + nl)
		ext_memzero(p + 8 + nl, rec_len - 8 - nl);
}

static int ext_dir_phys(struct ext_fs *fs, const struct ext_inode *dir,
			unsigned int lblk, unsigned int *phys)
{
	unsigned int run = 1;
	int unwritten = 0, r;

	r = ext_map_block(fs, dir, lblk, &run, &unwritten);
	if (r < 0)
		return r;
	if (!r || unwritten)
		return VFS_EIO;
	*phys = (unsigned int)r;
	return 0;
}

/* Append one zeroed block to a directory inode.  The caller writes the
 * directory entry into it and then writes the inode. */
static int ext_inode_add_block(struct ext_fs *fs, struct ext_inode *in,
			       unsigned int *phys_out)
{
	unsigned int lblk = (unsigned int)(ext_inode_size_of(in) >>
					   fs->block_shift);
	unsigned int phys, got, meta = 0;
	int r;

	r = ext_alloc_run(fs, 1, &phys, &got);
	if (r <= 0)
		return r ? r : VFS_ENOSPC;
	(void)got;
	ext_memzero(ext_buf_a, fs->block_size);
	fs->dir_buf_valid = 0;
	if (ext_write_block(fs, phys, ext_buf_a) != 0) {
		ext_free_run(fs, phys, 1);
		return VFS_EIO;
	}
	if (in->flags & EXT_EXTENTS_FL) {
		unsigned char *p = (unsigned char *)in->block;
		unsigned int entries, depth, max;

		if (ext_rd16(p) != EXT_EXTENT_MAGIC) {
			ext_free_run(fs, phys, 1);
			return VFS_EIO;
		}
		entries = ext_rd16(p + 2);
		max = ext_rd16(p + 4);
		depth = ext_rd16(p + 6);
		if (depth || !max || max > 4) {
			ext_free_run(fs, phys, 1);
			return VFS_ENOSPC;
		}
		if (entries) {
			unsigned char *e = p + 12 + (entries - 1) * 12;
			unsigned int last_lblk = ext_rd32(e);
			unsigned int len = ext_rd16(e + 4);
			unsigned int start = ext_rd32(e + 8);

			if (last_lblk + len == lblk && start + len == phys &&
			    len < 32768) {
				ext_put16(e + 4, len + 1);
				goto linked;
			}
		}
		if (entries >= 4 ||
		    (entries && ext_rd32(p + 12 + (entries - 1) * 12) +
				 ext_rd16(p + 12 + (entries - 1) * 12 + 4) !=
				 lblk)) {
			ext_free_run(fs, phys, 1);
			return VFS_ENOSPC;
		}
		{
			unsigned char *e = p + 12 + entries * 12;

			ext_put32(e, lblk);
			ext_put16(e + 4, 1);
			ext_put16(e + 6, 0);
			ext_put32(e + 8, phys);
			ext_put16(p + 2, entries + 1);
		}
	} else {
		r = ext_set_block(fs, in, lblk, phys, &meta);
		if (r != 0) {
			ext_free_run(fs, phys, 1);
			return r;
		}
		in->blocks_lo += meta * fs->sectors_per_block;
	}
linked:
	in->blocks_lo += fs->sectors_per_block;
	in->size_lo += fs->block_size;
	if (in->size_lo < fs->block_size)
		in->size_hi++;
	*phys_out = phys;
	return 0;
}

static int ext_dir_add(struct ext_fs *fs, struct ext_inode *dir,
		       const char *name, unsigned int child_ino,
		       unsigned int type)
{
	unsigned int nl = ext_strlen(name);
	unsigned int need = ext_dir_rec_len(nl);
	unsigned int nblocks = (unsigned int)(ext_inode_size_of(dir) >>
					     fs->block_shift);
	unsigned int lblk;
	int filetype = (fs->feature_incompat &
			EXT_FEATURE_INCOMPAT_FILETYPE) != 0;

	if (!nl || nl > EXT_NAME_MAX)
		return VFS_EINVAL;
	fs->dir_buf_valid = 0;
	/* A hash-indexed directory needs its dx tree updated for a new name;
	 * without hash computation we cannot place the entry safely.  Writes
	 * to a non-indexed directory (the formatter creates those) work. */
	if (dir->flags & EXT_INDEX_FL)
		return VFS_ENOSPC;
	for (lblk = 0; lblk < nblocks; lblk++) {
		unsigned int off = 0, phys;

		if (ext_dir_phys(fs, dir, lblk, &phys) != 0)
			return VFS_EIO;
		if (ext_dir_load(fs, dir, lblk, ext_buf_a) != 0)
			return VFS_EIO;
		while (off + 8 <= fs->block_size) {
			unsigned char *p = ext_buf_a + off;
			unsigned int ino = ext_rd32(p);
			unsigned int rec = ext_rd16(p + 4);
			unsigned int nl0 = filetype ? p[6] : ext_rd16(p + 6);

			if (rec < 8 || (rec & 3) || off + rec > fs->block_size)
				break;
			if (!ino) {
				if (rec >= need) {
					ext_dir_entry_put_nl(p, child_ino, name,
							     nl, need, type,
							     filetype);
					if (rec - need >= 8) {
						ext_dir_entry_put_nl(
							p + need, 0, "", 0,
							rec - need, 0,
							filetype);
					} else {
						ext_put16(p + 4, rec);
					}
					if (ext_write_block(fs, phys,
							    ext_buf_a) != 0)
						return VFS_EIO;
					fs->dir_buf_valid = 0;
					fs->cur_ino = 0;
					return 0;
				}
			} else {
				unsigned int actual =
					ext_dir_rec_len(nl0);

				if (rec >= actual + need) {
					ext_put16(p + 4, actual);
					ext_dir_entry_put_nl(
						p + actual, child_ino, name,
						nl, rec - actual, type,
						filetype);
					if (ext_write_block(fs, phys,
							    ext_buf_a) != 0)
						return VFS_EIO;
					fs->dir_buf_valid = 0;
					fs->cur_ino = 0;
					return 0;
				}
			}
			off += rec;
		}
	}
	/* No room: append a new block.  ext_inode_add_block() allocates and
	 * zeroes it; the free entry then covers the whole block. */
	{
		unsigned int phys;
		int r = ext_inode_add_block(fs, dir, &phys);

		if (r != 0)
			return r;
		if (ext_read_block(fs, phys, ext_buf_a) != 0)
			return VFS_EIO;
		ext_memzero(ext_buf_a, fs->block_size);
		ext_dir_entry_put_nl(ext_buf_a, child_ino, name, nl,
				     fs->block_size, type, filetype);
		if (ext_write_block(fs, phys, ext_buf_a) != 0)
			return VFS_EIO;
		if (ext_inode_write(fs, dir->ino, dir, 0) != 0)
			return VFS_EIO;
		fs->dir_buf_valid = 0;
		fs->cur_ino = 0;
		return 0;
	}
}

static int ext_dir_remove(struct ext_fs *fs, struct ext_inode *dir,
			  const char *name, unsigned int *child_out)
{
	unsigned int nl = ext_strlen(name);
	unsigned int nblocks = (unsigned int)(ext_inode_size_of(dir) >>
					     fs->block_shift);
	unsigned int lblk;
	int filetype = (fs->feature_incompat &
			EXT_FEATURE_INCOMPAT_FILETYPE) != 0;

	fs->dir_buf_valid = 0;
	for (lblk = 0; lblk < nblocks; lblk++) {
		unsigned int off = 0, phys;

		if (ext_dir_phys(fs, dir, lblk, &phys) != 0)
			return VFS_EIO;
		if (ext_dir_load(fs, dir, lblk, ext_buf_a) != 0)
			return VFS_EIO;
		while (off + 8 <= fs->block_size) {
			unsigned char *p = ext_buf_a + off;
			unsigned int ino = ext_rd32(p);
			unsigned int rec = ext_rd16(p + 4);
			unsigned int nl0 = filetype ? p[6] : ext_rd16(p + 6);

			if (rec < 8 || (rec & 3) || off + rec > fs->block_size)
				break;
			if (ino && nl0 == nl &&
			    ext_streq((const char *)(p + 8), nl, name)) {
				*child_out = ino;
				ext_put32(p, 0);
				if (ext_write_block(fs, phys, ext_buf_a) != 0)
					return VFS_EIO;
				fs->dir_buf_valid = 0;
				fs->cur_ino = 0;
				return 0;
			}
			off += rec;
		}
	}
	return VFS_ENOENT;
}

static int ext_dir_set_dotdot(struct ext_fs *fs, struct ext_inode *dir,
			      unsigned int parent)
{
	unsigned int off = 0, phys;
	int filetype = (fs->feature_incompat &
			EXT_FEATURE_INCOMPAT_FILETYPE) != 0;

	fs->dir_buf_valid = 0;
	if (ext_dir_phys(fs, dir, 0, &phys) != 0)
		return VFS_EIO;
	if (ext_dir_load(fs, dir, 0, ext_buf_a) != 0)
		return VFS_EIO;
	while (off + 8 <= fs->block_size) {
		unsigned char *p = ext_buf_a + off;
		unsigned int rec = ext_rd16(p + 4);
		unsigned int nl = filetype ? p[6] : ext_rd16(p + 6);

		if (rec < 8 || (rec & 3) || off + rec > fs->block_size)
			break;
		if (nl == 2 && p[8] == '.' && p[9] == '.') {
			ext_put32(p, parent);
			return ext_write_block(fs, phys, ext_buf_a);
		}
		off += rec;
	}
	return VFS_ENOENT;
}

static int ext_dir_is_empty(struct ext_fs *fs, struct ext_inode *dir)
{
	struct ext_dir_cursor cur = { 0, 0 };
	struct ext_dirent de;
	int r;

	for (;;) {
		r = ext_dir_next(fs, dir, &cur, &de, 0, 0);
		if (r < 0)
			return r;
		if (!r)
			return 1;
		return 0;
	}
}

/* Split "a/b/c" into the resolved parent inode and the final name. */
static int ext_split_parent(struct ext_fs *fs, const char *path,
			    unsigned int *parent_ino, char *name,
			    unsigned int name_size)
{
	unsigned int len = ext_strlen(path);
	unsigned int cut = len;
	unsigned int nl;

	while (cut > 0 && path[cut - 1] != '/')
		cut--;
	nl = len - cut;
	if (!nl || nl + 1 > name_size || nl > EXT_NAME_MAX)
		return VFS_EINVAL;
	if ((nl == 1 && path[cut] == '.') ||
	    (nl == 2 && path[cut] == '.' && path[cut + 1] == '.'))
		return VFS_EINVAL;
	ext_memcopy(name, path + cut, nl);
	name[nl] = '\0';
	if (cut == 0)
		*parent_ino = EXT_ROOT_INO;
	else {
		char parent[VFS_PATH_MAX];

		if (cut >= sizeof(parent))
			return VFS_EINVAL;
		ext_memcopy(parent, path, cut);
		parent[cut] = '\0';
		if (ext_resolve(fs, parent, parent_ino) != 0)
			return VFS_ENOENT;
	}
	return 0;
}

static int ext_write_blocks(struct ext_fs *fs, unsigned int start,
			    const unsigned char *buf, unsigned int first_lblk,
			    unsigned int nblocks, unsigned int len)
{
	unsigned int i;

	for (i = 0; i < nblocks; i++) {
		unsigned int off = (first_lblk + i) << fs->block_shift;
		const unsigned char *src;

		if (off >= len)
			break;
		src = buf + off;
		if (len - off >= fs->block_size) {
			if (ext_write_block(fs, start + i, src) != 0)
				return VFS_EIO;
		} else {
			ext_memzero(ext_buf_a, fs->block_size);
			ext_memcopy(ext_buf_a, src, len - off);
			fs->dir_buf_valid = 0;
			if (ext_write_block(fs, start + i, ext_buf_a) != 0)
				return VFS_EIO;
		}
	}
	return 0;
}

static int ext_inode_write_data(struct ext_fs *fs, struct ext_inode *in,
				const void *buf, unsigned int len)
{
	unsigned int nblocks = (len + fs->block_size - 1) >> fs->block_shift;
	unsigned int lblk = 0, meta = 0;
	int r;

	r = ext_free_inode_data(fs, in);
	if (r != 0)
		return r;
	in->size_lo = len;
	in->size_hi = 0;
	in->blocks_lo = 0;
	in->blocks_hi = 0;
	if (!nblocks)
		return 0;
	if (nblocks <= 32768 &&
	    (fs->feature_incompat & EXT_FEATURE_INCOMPAT_EXTENTS)) {
		unsigned int start = 0, got = 0;

		r = ext_alloc_run(fs, nblocks, &start, &got);
		if (r < 0)
			return r;
		if (r && got == nblocks) {
			unsigned char *p = (unsigned char *)in->block;
			unsigned char *e;

			if (ext_write_blocks(fs, start, (const unsigned char *)buf,
					     0, nblocks, len) != 0) {
				ext_free_run(fs, start, nblocks);
				return VFS_EIO;
			}
			ext_memzero(p, 60);
			ext_put16(p, EXT_EXTENT_MAGIC);
			ext_put16(p + 2, 1);
			ext_put16(p + 4, 4);
			ext_put16(p + 6, 0);
			ext_put32(p + 8, 0);
			e = p + 12;
			ext_put32(e, 0);
			ext_put16(e + 4, nblocks);
			ext_put16(e + 6, 0);
			ext_put32(e + 8, start);
			in->flags |= EXT_EXTENTS_FL;
			in->blocks_lo = nblocks * fs->sectors_per_block;
			return 0;
		}
		if (r && got) {
			unsigned int i;

			if (ext_write_blocks(fs, start, (const unsigned char *)buf,
					     0, got, len) != 0) {
				ext_free_run(fs, start, got);
				return VFS_EIO;
			}
			for (i = 0; i < got; i++) {
				r = ext_set_block(fs, in, i, start + i, &meta);
				if (r != 0)
					return r;
			}
			lblk = got;
		} else if (r < 0) {
			return r;
		}
	}
	while (lblk < nblocks) {
		unsigned int start = 0, got = 0, i;

		r = ext_alloc_run(fs, nblocks - lblk, &start, &got);
		if (r < 0)
			return r;
		if (!r)
			return VFS_ENOSPC;
		if (ext_write_blocks(fs, start, (const unsigned char *)buf,
				     lblk, got, len) != 0) {
			ext_free_run(fs, start, got);
			return VFS_EIO;
		}
		for (i = 0; i < got; i++) {
			r = ext_set_block(fs, in, lblk + i, start + i, &meta);
			if (r != 0)
				return r;
		}
		lblk += got;
	}
	in->blocks_lo = (nblocks + meta) * fs->sectors_per_block;
	in->flags &= ~EXT_EXTENTS_FL;
	return 0;
}

/* Free only the metadata nodes of an extent tree (not the data blocks).
 * node_blk==0 means the inline root in `root`. */
static int ext_free_extent_meta(struct ext_fs *fs, unsigned int node_blk,
				unsigned int depth, const unsigned char *root)
{
	unsigned int entries, max, i;

	if (depth == 0) {
		if (node_blk)
			return ext_free_run(fs, node_blk, 1);
		return 0;
	}
	if (node_blk) {
		if (ext_read_block(fs, node_blk, ext_buf_b) != 0)
			return VFS_EIO;
		root = ext_buf_b;
	}
	if (!root || ext_rd16(root) != EXT_EXTENT_MAGIC ||
	    ext_rd16(root + 6) != depth)
		return VFS_EIO;
	entries = ext_rd16(root + 2);
	max = ext_rd16(root + 4);
	if (entries > max || max > (fs->block_size - 12) / 12)
		return VFS_EIO;
	for (i = 0; i < entries; i++) {
		unsigned int child;
		int r;

		if (node_blk) {
			if (ext_read_block(fs, node_blk, ext_buf_b) != 0)
				return VFS_EIO;
			root = ext_buf_b;
		}
		child = ext_rd32(root + 12 + i * 12 + 4);
		if (ext_rd16(root + 12 + i * 12 + 8))
			return VFS_EIO;
		if (!child)
			continue;
		r = ext_free_extent_meta(fs, child, depth - 1, 0);
		if (r != 0)
			return r;
	}
	if (node_blk)
		return ext_free_run(fs, node_blk, 1);
	return 0;
}

/* Convert an extent-based inode to the direct/indirect block-map form so
 * random writes and truncation can allocate or free individual blocks.  The
 * data blocks stay where they are; only the old extent-tree metadata is
 * released. */
static int ext_inode_to_blockmap(struct ext_fs *fs, struct ext_inode *in)
{
	struct ext_inode orig;
	unsigned long long size;
	unsigned int nblocks, lblk = 0, meta = 0, depth;
	unsigned char *p;
	int r;

	if (!(in->flags & EXT_EXTENTS_FL))
		return 0;
	ext_memcopy(&orig, in, sizeof(orig));
	p = (unsigned char *)orig.block;
	if (ext_rd16(p) != EXT_EXTENT_MAGIC)
		return VFS_EIO;
	depth = ext_rd16(p + 6);
	size = ext_inode_size_of(&orig);
	if ((size + fs->block_size - 1) >> fs->block_shift > 0xFFFFFFFFull)
		return VFS_EFBIG;
	nblocks = (unsigned int)((size + fs->block_size - 1) >>
				 fs->block_shift);
	ext_memzero(in->block, sizeof(in->block));
	in->flags &= ~EXT_EXTENTS_FL;
	in->blocks_lo = 0;
	in->blocks_hi = 0;
	while (lblk < nblocks) {
		unsigned int run = 1, phys, avail, i;
		int unwritten = 0;
		int mr = ext_map_block(fs, &orig, lblk, &run, &unwritten);

		if (mr < 0)
			return mr;
		phys = (unsigned int)mr;
		if (!phys) {
			lblk++;
			continue;
		}
		avail = run;
		if (avail > nblocks - lblk)
			avail = nblocks - lblk;
		for (i = 0; i < avail; i++) {
			if (unwritten) {
				ext_memzero(ext_buf_a, fs->block_size);
				fs->dir_buf_valid = 0;
				if (ext_write_block(fs, phys + i,
						    ext_buf_a) != 0)
					return VFS_EIO;
			}
			r = ext_set_block(fs, in, lblk + i, phys + i, &meta);
			if (r != 0)
				return r;
			in->blocks_lo += fs->sectors_per_block;
		}
		lblk += avail;
	}
	if (meta) {
		unsigned int sectors = meta * fs->sectors_per_block;

		if (in->blocks_lo > 0xFFFFFFFFu - sectors)
			return VFS_EFBIG;
		in->blocks_lo += sectors;
	}
	return ext_free_extent_meta(fs, 0, depth, (const unsigned char *)orig.block);
}

/* Clear one logical block pointer from a block-map inode.  Indirect blocks
 * stay allocated (and counted) as reusable slack. */
static int ext_clear_block(struct ext_fs *fs, struct ext_inode *in,
			   unsigned int lblk)
{
	unsigned int per = fs->block_size / 4;
	unsigned int top, mid;

	if (lblk < 12) {
		in->block[lblk] = 0;
		return 0;
	}
	lblk -= 12;
	if (lblk < per) {
		if (!in->block[12])
			return 0;
		if (ext_read_block(fs, in->block[12], ext_buf_b) != 0)
			return VFS_EIO;
		ext_put32(ext_buf_b + lblk * 4, 0);
		return ext_write_block(fs, in->block[12], ext_buf_b);
	}
	lblk -= per;
	if (lblk < per * per) {
		unsigned int i1 = lblk / per, i2 = lblk % per;

		if (!in->block[13])
			return 0;
		if (ext_read_block(fs, in->block[13], ext_buf_b) != 0)
			return VFS_EIO;
		top = ext_rd32(ext_buf_b + i1 * 4);
		if (!top)
			return 0;
		if (ext_read_block(fs, top, ext_buf_b) != 0)
			return VFS_EIO;
		ext_put32(ext_buf_b + i2 * 4, 0);
		return ext_write_block(fs, top, ext_buf_b);
	}
	lblk -= per * per;
	if (lblk >= per * per * per)
		return VFS_EINVAL;
	{
		unsigned int i1 = lblk / (per * per);
		unsigned int i2 = (lblk / per) % per, i3 = lblk % per;

		if (!in->block[14])
			return 0;
		if (ext_read_block(fs, in->block[14], ext_buf_b) != 0)
			return VFS_EIO;
		top = ext_rd32(ext_buf_b + i1 * 4);
		if (!top)
			return 0;
		if (ext_read_block(fs, top, ext_buf_b) != 0)
			return VFS_EIO;
		mid = ext_rd32(ext_buf_b + i2 * 4);
		if (!mid)
			return 0;
		if (ext_read_block(fs, mid, ext_buf_b) != 0)
			return VFS_EIO;
		ext_put32(ext_buf_b + i3 * 4, 0);
		return ext_write_block(fs, mid, ext_buf_b);
	}
}

/* Zero a byte range in the logical file, skipping holes (they already read
 * as zero). */
static int ext_inode_zero_range(struct ext_fs *fs, const struct ext_inode *in,
				unsigned long long off, unsigned long long len)
{
	while (len) {
		unsigned int lblk = (unsigned int)(off >> fs->block_shift);
		unsigned int boff = (unsigned int)(off & (fs->block_size - 1));
		unsigned int run = 1, phys, n;
		int unwritten = 0, r;

		if (off >> 32)
			return VFS_EINVAL;
		r = ext_map_block(fs, in, lblk, &run, &unwritten);
		if (r < 0)
			return r;
		phys = (unsigned int)r;
		n = fs->block_size - boff;
		if (n > len)
			n = (unsigned int)len;
		if (phys && !unwritten) {
			if (boff == 0 && n == fs->block_size) {
				ext_memzero(ext_buf_a, fs->block_size);
				fs->dir_buf_valid = 0;
				if (ext_write_block(fs, phys, ext_buf_a) != 0)
					return VFS_EIO;
			} else {
				unsigned int i;

				if (ext_read_block(fs, phys, ext_buf_a) != 0)
					return VFS_EIO;
				for (i = 0; i < n; i++)
					ext_buf_a[boff + i] = 0;
				fs->dir_buf_valid = 0;
				if (ext_write_block(fs, phys, ext_buf_a) != 0)
					return VFS_EIO;
			}
		}
		off += n;
		len -= n;
	}
	return 0;
}

/* Write len bytes at an absolute offset into an inode.  On a partial failure
 * (typically ENOSPC) returns the bytes already committed and updates the
 * inode's size accordingly. */
static int ext_inode_write_at(struct ext_fs *fs, struct ext_inode *in,
			      unsigned int off, const void *buf,
			      unsigned int len)
{
	const unsigned char *src = (const unsigned char *)buf;
	unsigned int done = 0;
	int r;

	r = ext_inode_to_blockmap(fs, in);
	if (r != 0)
		return r;
	while (done < len) {
		unsigned int cur = off + done;
		unsigned int lblk = cur >> fs->block_shift;
		unsigned int boff = cur & (fs->block_size - 1);
		unsigned int run = 1, phys, n, meta = 0;
		int unwritten = 0;

		r = ext_map_block(fs, in, lblk, &run, &unwritten);
		if (r < 0)
			break;
		phys = (unsigned int)r;
		if (!phys) {
			unsigned int got = 0, newblk = 0;

			r = ext_alloc_run(fs, 1, &newblk, &got);
			if (r < 0)
				break;
			if (!r) {
				r = VFS_ENOSPC;
				break;
			}
			ext_memzero(ext_buf_a, fs->block_size);
			fs->dir_buf_valid = 0;
			if (ext_write_block(fs, newblk, ext_buf_a) != 0) {
				ext_free_run(fs, newblk, 1);
				r = VFS_EIO;
				break;
			}
			r = ext_set_block(fs, in, lblk, newblk, &meta);
			if (r != 0) {
				ext_free_run(fs, newblk, 1);
				break;
			}
			in->blocks_lo += fs->sectors_per_block +
					 meta * fs->sectors_per_block;
			phys = newblk;
			unwritten = 0;
		}
		n = fs->block_size - boff;
		if (n > len - done)
			n = len - done;
		if (boff == 0 && n == fs->block_size) {
			if (ext_write_block(fs, phys, src + done) != 0) {
				r = VFS_EIO;
				break;
			}
		} else {
			if (ext_read_block(fs, phys, ext_buf_a) != 0) {
				r = VFS_EIO;
				break;
			}
			ext_memcopy(ext_buf_a + boff, src + done, n);
			fs->dir_buf_valid = 0;
			if (ext_write_block(fs, phys, ext_buf_a) != 0) {
				r = VFS_EIO;
				break;
			}
		}
		done += n;
	}
	if (done) {
		unsigned long long old_size = ext_inode_size_of(in);
		unsigned long long end = (unsigned long long)off + done;
		unsigned short hi;
		unsigned int lo;

		if (end > old_size) {
			lo = (unsigned int)end;
			hi = (unsigned short)(end >> 32);
			in->size_lo = lo;
			in->size_hi = hi;
		}
		return (int)done;
	}
	return r;
}

static int ext_inode_truncate(struct ext_fs *fs, struct ext_inode *in,
			      unsigned int newsize)
{
	unsigned long long oldsize = ext_inode_size_of(in);
	unsigned int oldn, newn, lblk;
	int r;

	if (oldsize == newsize)
		return 0;
	r = ext_inode_to_blockmap(fs, in);
	if (r != 0)
		return r;
	oldsize = ext_inode_size_of(in);
	oldn = (unsigned int)((oldsize + fs->block_size - 1) >>
			      fs->block_shift);
	newn = (unsigned int)((newsize + fs->block_size - 1) >>
			      fs->block_shift);
	if (newsize < oldsize) {
		if (newsize & (fs->block_size - 1)) {
			unsigned long long end = (unsigned long long)
				((newsize | (fs->block_size - 1)) + 1);

			if (end > oldsize)
				end = oldsize;
			if (end > newsize) {
				r = ext_inode_zero_range(fs, in, newsize,
							 end - newsize);
				if (r != 0)
					return r;
			}
		}
		for (lblk = newn; lblk < oldn; lblk++) {
			unsigned int run = 1, phys;
			int unwritten = 0;

			r = ext_map_block(fs, in, lblk, &run, &unwritten);
			if (r < 0)
				return r;
			phys = (unsigned int)r;
			if (phys && !unwritten) {
				r = ext_free_run(fs, phys, 1);
				if (r != 0)
					return r;
				if (in->blocks_lo >= fs->sectors_per_block)
					in->blocks_lo -= fs->sectors_per_block;
			}
			r = ext_clear_block(fs, in, lblk);
			if (r != 0)
				return r;
		}
	} else if (newsize > oldsize) {
		r = ext_inode_zero_range(fs, in, oldsize,
					 newsize - oldsize);
		if (r != 0)
			return r;
	}
	in->size_lo = newsize;
	in->size_hi = 0;
	return 0;
}

static int ext_inode_link_adjust(struct ext_fs *fs, unsigned int ino,
				 int delta)
{
	struct ext_inode in;

	if (ext_inode_read(fs, ino, &in) != 0)
		return VFS_EIO;
	if (delta < 0 && in.links <= (unsigned int)(-delta))
		in.links = 0;
	else
		in.links += delta;
	return ext_inode_write(fs, ino, &in, 0);
}

static int ext_dir_used_dirs(struct ext_fs *fs, unsigned int ino, int delta)
{
	unsigned int group = (ino - 1) / fs->inodes_per_group;
	struct ext_group gd;

	if (ext_group_desc(fs, group, &gd) != 0)
		return VFS_EIO;
	if (delta < 0 && gd.used_dirs <= (unsigned int)(-delta))
		gd.used_dirs = 0;
	else
		gd.used_dirs += delta;
	return ext_group_write(fs, group, &gd);
}

static int ext_inode_release(struct ext_fs *fs, unsigned int ino,
			     struct ext_inode *in)
{
	int r;

	r = ext_free_inode_data(fs, in);
	if (r != 0)
		return r;
	in->mode = 0;
	in->links = 0;
	in->size_lo = 0;
	in->size_hi = 0;
	in->dtime = 0;
	in->flags = 0;
	if (ext_inode_write(fs, ino, in, 1) != 0)
		return VFS_EIO;
	return ext_inode_bitmap_free(fs, ino);
}

/* ---- VFS operations ---- */

static int ext_op_read_file(struct vfs_mount *m, const char *path,
			    void *buf, unsigned int max)
{
	struct ext_fs *fs = m->ext;
	struct ext_inode in;
	unsigned int ino;
	unsigned long long size;
	int r;

	if (!fs || !fs->mounted)
		return VFS_EIO;
	r = ext_resolve(fs, path, &ino);
	if (r != 0)
		return r;
	if (ext_inode_read(fs, ino, &in) != 0)
		return VFS_EIO;
	if (ext_inode_is_dir(&in))
		return VFS_EINVAL;
	size = ext_inode_size_of(&in);
	if (size > max)
		size = max;
	if (!size)
		return 0;
	r = ext_read_data(fs, &in, 0, buf, (unsigned int)size);
	if (r < 0)
		return r;
	return r;
}

static int ext_op_stat(struct vfs_mount *m, const char *path,
		       unsigned int *size, int *is_dir)
{
	struct ext_fs *fs = m->ext;
	struct ext_inode in;
	unsigned int ino;
	unsigned long long sz;
	int r;

	if (!fs || !fs->mounted)
		return VFS_EIO;
	r = ext_resolve(fs, path, &ino);
	if (r != 0)
		return r;
	if (ext_inode_read(fs, ino, &in) != 0)
		return VFS_EIO;
	sz = ext_inode_size_of(&in);
	if (size)
		*size = (ext_inode_is_dir(&in) || sz > 0xFFFFFFFFull) ?
			(ext_inode_is_dir(&in) ? 0 : 0xFFFFFFFFu) :
			(unsigned int)sz;
	if (is_dir)
		*is_dir = ext_inode_is_dir(&in);
	return 0;
}

static int ext_op_load_file(struct vfs_mount *m, const char *path,
			    struct vfs_file *out)
{
	unsigned int size = 0;
	int is_dir = 0, r;
	void *buf;

	r = ext_op_stat(m, path, &size, &is_dir);
	if (r != 0)
		return r;
	if (is_dir || size == 0 || size > VFS_FILE_MAX)
		return VFS_EINVAL;
	buf = kmalloc(size);
	if (!buf)
		return VFS_EINVAL;
	r = ext_op_read_file(m, path, buf, size);
	if (r < 0) {
		kfree(buf);
		return r;
	}
	out->data = buf;
	out->size = (unsigned int)r;
	return 0;
}

static void ext_op_release_file(struct vfs_mount *m, struct vfs_file *f)
{
	(void)m;
	kfree((void *)f->data);
	f->data = 0;
	f->size = 0;
}

static int ext_op_list_dir(struct vfs_mount *m, const char *path,
			   unsigned int index, struct vfs_dirent *out)
{
	struct ext_fs *fs = m->ext;
	struct ext_inode dir;
	struct ext_dirent de;
	struct ext_dir_cursor cur;
	unsigned int ino, seen;
	int r;

	if (!fs || !fs->mounted)
		return VFS_EIO;
	r = ext_resolve(fs, path, &ino);
	if (r != 0)
		return r;
	if (ext_inode_read(fs, ino, &dir) != 0)
		return VFS_EIO;
	if (!ext_inode_is_dir(&dir))
		return VFS_ENOENT;

	/* The caller asks for indices 0,1,2,... in one pass.  Resume from the
	 * cursor when it matches; otherwise rewind (and skip if the caller
	 * jumped ahead). */
	if (index == 0 || fs->cur_ino != ino ||
	    fs->cur_gen != fs->generation || fs->cur_index != index) {
		fs->cur_ino = ino;
		fs->cur_gen = fs->generation;
		fs->cur_index = 0;
		fs->cur_lblk = 0;
		fs->cur_off = 0;
		cur.lblk = 0;
		cur.off = 0;
		seen = 0;
		while (seen < index) {
			r = ext_dir_next(fs, &dir, &cur, 0, 0, 0);
			if (r < 0)
				return r;
			if (!r) {
				fs->cur_index = index;
				return 0;
			}
			seen++;
		}
		fs->cur_lblk = cur.lblk;
		fs->cur_off = cur.off;
		fs->cur_index = index;
	}
	cur.lblk = fs->cur_lblk;
	cur.off = fs->cur_off;
	r = ext_dir_next(fs, &dir, &cur, &de, 1, 0);
	if (r < 0)
		return r;
	if (!r)
		return 0;
	fs->cur_lblk = cur.lblk;
	fs->cur_off = cur.off;
	fs->cur_index = index + 1;
	ext_copy_str(out->name, sizeof(out->name), de.name);
	out->size = de.size;
	out->is_dir = de.is_dir;
	out->raw_83 = 0;
	return 1;
}

static int ext_parent_read(struct ext_fs *fs, const char *path,
			   unsigned int *pino, char *name,
			   unsigned int name_size, struct ext_inode *pdir)
{
	int r = ext_split_parent(fs, path, pino, name, name_size);

	if (r != 0)
		return r;
	if (ext_inode_read(fs, *pino, pdir) != 0)
		return VFS_EIO;
	if (!ext_inode_is_dir(pdir))
		return VFS_EINVAL;
	return 0;
}

static int ext_op_write_file(struct vfs_mount *m, const char *path,
			     const void *buf, unsigned int len)
{
	struct ext_fs *fs = m->ext;
	struct ext_inode pdir, in;
	char name[EXT_NAME_MAX + 1];
	unsigned int pino, ino;
	int r, created = 0;

	if (!fs || !fs->mounted)
		return VFS_EIO;
	if (!fs->writable)
		return VFS_EROFS;
	r = ext_parent_read(fs, path, &pino, name, sizeof(name), &pdir);
	if (r != 0)
		return r;
	r = ext_find_in_dir(fs, &pdir, name, &ino);
	if (r == 0) {
		if (ext_inode_read(fs, ino, &in) != 0)
			return VFS_EIO;
		if (ext_inode_is_link(&in)) {
			unsigned int target;

			if (ext_resolve(fs, path, &target) != 0)
				return VFS_ENOENT;
			if (target == ino)
				return VFS_EINVAL;
			ino = target;
			if (ext_inode_read(fs, ino, &in) != 0)
				return VFS_EIO;
		}
		if (ext_inode_is_dir(&in))
			return VFS_EINVAL;
		if (!ext_inode_is_reg(&in))
			return VFS_EINVAL;
	} else if (r == VFS_ENOENT) {
		r = ext_inode_create(fs, 0100644, 1, &ino, &in);
		if (r != 0)
			return r;
		created = 1;
	} else {
		return r;
	}
	r = ext_inode_write_data(fs, &in, buf, len);
	if (r == 0)
		r = ext_inode_write(fs, ino, &in, 0);
	if (r == 0 && created)
		r = ext_dir_add(fs, &pdir, name, ino, 1);
	if (r != 0) {
		if (created)
			ext_inode_release(fs, ino, &in);
		return r;
	}
	ext_sb_sync(fs);
	return 0;
}

static int ext_op_unlink(struct vfs_mount *m, const char *path)
{
	struct ext_fs *fs = m->ext;
	struct ext_inode pdir, in;
	char name[EXT_NAME_MAX + 1];
	unsigned int pino, ino, removed;
	int r;

	if (!fs || !fs->mounted)
		return VFS_EIO;
	if (!fs->writable)
		return VFS_EROFS;
	r = ext_parent_read(fs, path, &pino, name, sizeof(name), &pdir);
	if (r != 0)
		return r;
	r = ext_find_in_dir(fs, &pdir, name, &ino);
	if (r != 0)
		return r;
	if (ext_inode_read(fs, ino, &in) != 0)
		return VFS_EIO;
	if (ext_inode_is_dir(&in))
		return VFS_EINVAL;
	r = ext_dir_remove(fs, &pdir, name, &removed);
	if (r != 0)
		return r;
	in.links--;
	if (!in.links)
		r = ext_inode_release(fs, ino, &in);
	else
		r = ext_inode_write(fs, ino, &in, 0);
	if (r == 0) {
		ext_sb_sync(fs);
		vfs_mount_changed(m);
	}
	return r;
}

static int ext_op_mkdir(struct vfs_mount *m, const char *path)
{
	struct ext_fs *fs = m->ext;
	struct ext_inode pdir, dir;
	char name[EXT_NAME_MAX + 1];
	unsigned int pino, ino, phys, got;
	unsigned int bs = fs ? fs->block_size : 0;
	int filetype, r;

	if (!fs || !fs->mounted)
		return VFS_EIO;
	if (!fs->writable)
		return VFS_EROFS;
	r = ext_parent_read(fs, path, &pino, name, sizeof(name), &pdir);
	if (r != 0)
		return r;
	r = ext_find_in_dir(fs, &pdir, name, &ino);
	if (r == 0)
		return VFS_EINVAL;
	if (r != VFS_ENOENT)
		return r;
	r = ext_inode_create(fs, 040755, 2, &ino, &dir);
	if (r != 0)
		return r;
	r = ext_alloc_run(fs, 1, &phys, &got);
	if (r <= 0) {
		ext_inode_release(fs, ino, &dir);
		return r ? r : VFS_ENOSPC;
	}
	(void)got;
	ext_memzero(ext_buf_a, bs);
	fs->dir_buf_valid = 0;
	filetype = (fs->feature_incompat &
		    EXT_FEATURE_INCOMPAT_FILETYPE) != 0;
	ext_dir_entry_put_nl(ext_buf_a, ino, ".", 1, 12, 2, filetype);
	ext_dir_entry_put_nl(ext_buf_a + 12, pino, "..", 2, bs - 12, 2,
			     filetype);
	if (ext_write_block(fs, phys, ext_buf_a) != 0) {
		ext_free_run(fs, phys, 1);
		ext_inode_release(fs, ino, &dir);
		return VFS_EIO;
	}
	dir.size_lo = bs;
	dir.size_hi = 0;
	dir.blocks_lo = fs->sectors_per_block;
	dir.blocks_hi = 0;
	dir.flags &= ~EXT_EXTENTS_FL;
	ext_memzero(dir.block, sizeof(dir.block));
	dir.block[0] = phys;
	r = ext_inode_write(fs, ino, &dir, 0);
	if (r == 0)
		r = ext_dir_add(fs, &pdir, name, ino, 2);
	if (r != 0) {
		/* dir.block[0] is set now; ext_inode_release frees it. */
		ext_inode_release(fs, ino, &dir);
		return r;
	}
	ext_inode_link_adjust(fs, pino, 1);
	ext_dir_used_dirs(fs, ino, 1);
	ext_sb_sync(fs);
	return 0;
}

static int ext_op_rmdir(struct vfs_mount *m, const char *path)
{
	struct ext_fs *fs = m->ext;
	struct ext_inode pdir, dir;
	char name[EXT_NAME_MAX + 1];
	unsigned int pino, ino;
	int r;

	if (!fs || !fs->mounted)
		return VFS_EIO;
	if (!fs->writable)
		return VFS_EROFS;
	r = ext_parent_read(fs, path, &pino, name, sizeof(name), &pdir);
	if (r != 0)
		return r;
	r = ext_find_in_dir(fs, &pdir, name, &ino);
	if (r != 0)
		return r == VFS_ENOENT ? VFS_ENOENT : r;
	if (ext_inode_read(fs, ino, &dir) != 0)
		return VFS_EIO;
	if (!ext_inode_is_dir(&dir))
		return VFS_EINVAL;
	r = ext_dir_is_empty(fs, &dir);
	if (r <= 0)
		return r < 0 ? r : VFS_EINVAL;
	r = ext_dir_remove(fs, &pdir, name, &ino);
	if (r != 0)
		return r;
	ext_inode_release(fs, ino, &dir);
	ext_inode_link_adjust(fs, pino, -1);
	ext_dir_used_dirs(fs, ino, -1);
	ext_sb_sync(fs);
	vfs_mount_changed(m);
	return 0;
}

static int ext_dir_inside(struct ext_fs *fs, unsigned int ancestor,
			  unsigned int dir)
{
	unsigned int guard;

	for (guard = 0; guard < 64; guard++) {
		struct ext_inode in;
		unsigned int parent;

		if (dir == ancestor)
			return 1;
		if (dir == EXT_ROOT_INO)
			return 0;
		if (ext_inode_read(fs, dir, &in) != 0 ||
		    !ext_inode_is_dir(&in))
			return 0;
		if (ext_find_in_dir(fs, &in, "..", &parent) != 0)
			return 0;
		dir = parent;
	}
	return 1;
}

static int ext_op_rename(struct vfs_mount *m, const char *from, const char *to)
{
	struct ext_fs *fs = m->ext;
	struct ext_inode fdir, tdir, child;
	char fname[EXT_NAME_MAX + 1], tname[EXT_NAME_MAX + 1];
	unsigned int fpino, tpino, fino, tino, removed;
	int r, is_dir;

	if (!fs || !fs->mounted)
		return VFS_EIO;
	if (!fs->writable)
		return VFS_EROFS;
	r = ext_parent_read(fs, from, &fpino, fname, sizeof(fname), &fdir);
	if (r != 0)
		return r;
	r = ext_parent_read(fs, to, &tpino, tname, sizeof(tname), &tdir);
	if (r != 0)
		return r;
	if (fpino == tpino &&
	    ext_strlen(fname) == ext_strlen(tname) &&
	    ext_streq(fname, ext_strlen(fname), tname))
		return 0;
	r = ext_find_in_dir(fs, &fdir, fname, &fino);
	if (r != 0)
		return r == VFS_ENOENT ? VFS_ENOENT : r;
	r = ext_find_in_dir(fs, &tdir, tname, &tino);
	if (r == 0)
		return VFS_EINVAL;
	if (r != VFS_ENOENT)
		return r;
	if (ext_inode_read(fs, fino, &child) != 0)
		return VFS_EIO;
	is_dir = ext_inode_is_dir(&child);
	if (is_dir && ext_dir_inside(fs, fino, tpino))
		return VFS_EINVAL;
	r = ext_dir_add(fs, &tdir, tname, fino,
			is_dir ? 2 : (ext_inode_is_link(&child) ? 7 : 1));
	if (r != 0)
		return r;
	r = ext_dir_remove(fs, &fdir, fname, &removed);
	if (r != 0) {
		ext_dir_remove(fs, &tdir, tname, &removed);
		return r;
	}
	if (is_dir && fpino != tpino) {
		if (ext_dir_set_dotdot(fs, &child, tpino) != 0)
			return VFS_EIO;
		ext_inode_link_adjust(fs, fpino, -1);
		ext_inode_link_adjust(fs, tpino, 1);
	}
	ext_sb_sync(fs);
	vfs_mount_changed(m);
	return 0;
}

/* ---- fd API (open/read/write/truncate/close) ---- */

static int ext_open_file(struct ext_fs *fs, const char *path,
			 unsigned int flags, unsigned int *ino_out,
			 struct ext_inode *in_out)
{
	struct ext_inode pdir, in;
	char name[EXT_NAME_MAX + 1];
	unsigned int pino, ino;
	int r;

	r = ext_parent_read(fs, path, &pino, name, sizeof(name), &pdir);
	if (r != 0)
		return r;
	r = ext_find_in_dir(fs, &pdir, name, &ino);
	if (r == 0) {
		if ((flags & SYS_O_CREAT) && (flags & SYS_O_EXCL))
			return VFS_EEXIST;
		if (ext_inode_read(fs, ino, &in) != 0)
			return VFS_EIO;
		if (ext_inode_is_link(&in)) {
			unsigned int target;

			if (ext_resolve(fs, path, &target) != 0)
				return VFS_ENOENT;
			if (target == ino)
				return VFS_EINVAL;
			ino = target;
			if (ext_inode_read(fs, ino, &in) != 0)
				return VFS_EIO;
		}
		if (!ext_inode_is_dir(&in) && !ext_inode_is_reg(&in))
			return VFS_EINVAL;
		*ino_out = ino;
		*in_out = in;
		return 0;
	}
	if (r != VFS_ENOENT)
		return r;
	if (!(flags & SYS_O_CREAT))
		return VFS_ENOENT;
	r = ext_inode_create(fs, 0100644, 1, &ino, &in);
	if (r != 0)
		return r;
	r = ext_dir_add(fs, &pdir, name, ino, 1);
	if (r != 0) {
		ext_inode_release(fs, ino, &in);
		return r;
	}
	ext_sb_sync(fs);
	*ino_out = ino;
	*in_out = in;
	return 0;
}

static int ext_op_open(struct vfs_mount *m, const char *path,
		       unsigned int flags, struct vfs_handle *h)
{
	struct ext_fs *fs = m->ext;
	struct ext_inode in;
	unsigned int ino;
	unsigned long long size;
	int r;

	if (!fs || !fs->mounted)
		return VFS_EIO;
	r = ext_open_file(fs, path, flags, &ino, &in);
	if (r != 0)
		return r;
	size = ext_inode_size_of(&in);
	h->u.ext.ino = ino;
	h->is_dir = ext_inode_is_dir(&in) ? 1 : 0;
	if (h->is_dir)
		h->size = 0;
	else if (size > 0xFFFFFFFFull)
		h->size = 0xFFFFFFFFu;
	else
		h->size = (unsigned int)size;
	return 0;
}

static int ext_op_read(struct vfs_mount *m, struct vfs_handle *h,
		       unsigned int off, void *buf, unsigned int len)
{
	struct ext_fs *fs = m->ext;
	struct ext_inode in;
	unsigned long long size;
	int r;

	if (!fs || !fs->mounted)
		return VFS_EIO;
	/* The inode is re-read per call (one cached block read) instead of
	 * living in the handle, which keeps the per-process fd table small. */
	if (ext_inode_read(fs, h->u.ext.ino, &in) != 0)
		return VFS_EIO;
	size = ext_inode_size_of(&in);
	h->size = (ext_inode_is_dir(&in) || size > 0xFFFFFFFFull) ?
		  (ext_inode_is_dir(&in) ? 0 : 0xFFFFFFFFu) : (unsigned int)size;
	r = ext_read_data(fs, &in, off, buf, len);
	if (r < 0)
		return r;
	return r;
}

static int ext_op_write(struct vfs_mount *m, struct vfs_handle *h,
			unsigned int off, const void *buf, unsigned int len)
{
	struct ext_fs *fs = m->ext;
	struct ext_inode in;
	unsigned long long size;
	int r;

	if (!fs || !fs->mounted)
		return VFS_EIO;
	if (!fs->writable)
		return VFS_EROFS;
	if (ext_inode_read(fs, h->u.ext.ino, &in) != 0)
		return VFS_ESTALE;
	if (ext_inode_is_dir(&in))
		return VFS_EISDIR;
	if (!ext_inode_is_reg(&in))
		return VFS_EINVAL;
	r = ext_inode_write_at(fs, &in, off, buf, len);
	if (r < 0)
		return r;
	if (ext_inode_write(fs, h->u.ext.ino, &in, 0) != 0)
		return VFS_EIO;
	ext_sb_sync(fs);
	size = ext_inode_size_of(&in);
	h->size = size > 0xFFFFFFFFull ? 0xFFFFFFFFu : (unsigned int)size;
	return r;
}

static int ext_op_truncate(struct vfs_mount *m, struct vfs_handle *h,
			   unsigned int size)
{
	struct ext_fs *fs = m->ext;
	struct ext_inode in;
	int r;

	if (!fs || !fs->mounted)
		return VFS_EIO;
	if (!fs->writable)
		return VFS_EROFS;
	if (ext_inode_read(fs, h->u.ext.ino, &in) != 0)
		return VFS_ESTALE;
	if (ext_inode_is_dir(&in))
		return VFS_EISDIR;
	if (!ext_inode_is_reg(&in))
		return VFS_EINVAL;
	r = ext_inode_truncate(fs, &in, size);
	if (r != 0)
		return r;
	if (ext_inode_write(fs, h->u.ext.ino, &in, 0) != 0)
		return VFS_EIO;
	ext_sb_sync(fs);
	h->size = size;
	return 0;
}

static int ext_op_fstat(struct vfs_mount *m, struct vfs_handle *h,
			unsigned int *size, int *is_dir)
{
	struct ext_fs *fs = m->ext;
	struct ext_inode in;
	unsigned long long sz;

	if (!fs || !fs->mounted)
		return VFS_EIO;
	if (ext_inode_read(fs, h->u.ext.ino, &in) != 0)
		return VFS_ESTALE;
	sz = ext_inode_size_of(&in);
	h->is_dir = ext_inode_is_dir(&in) ? 1 : 0;
	h->size = h->is_dir ? 0 :
		  (sz > 0xFFFFFFFFull ? 0xFFFFFFFFu : (unsigned int)sz);
	if (size)
		*size = h->size;
	if (is_dir)
		*is_dir = (int)h->is_dir;
	return 0;
}

static void ext_op_close(struct vfs_mount *m, struct vfs_handle *h)
{
	(void)m;
	(void)h;
}

const struct fs_ops ext_ops = {
	.raw_83 = 0,
	.read_file = ext_op_read_file,
	.load_file = ext_op_load_file,
	.release_file = ext_op_release_file,
	.stat = ext_op_stat,
	.open = ext_op_open,
	.read = ext_op_read,
	.write = ext_op_write,
	.truncate = ext_op_truncate,
	.fstat = ext_op_fstat,
	.close = ext_op_close,
	.write_file = ext_op_write_file,
	.unlink = ext_op_unlink,
	.mkdir = ext_op_mkdir,
	.rmdir = ext_op_rmdir,
	.rename = ext_op_rename,
	.list_dir = ext_op_list_dir,
};

/* ---- mount ---- */

static int ext_buffers_init(void)
{
	if (!ext_buf_a) {
		ext_buf_a = (unsigned char *)mm_alloc_page();
		if (!ext_buf_a)
			return -1;
	}
	if (!ext_buf_b) {
		ext_buf_b = (unsigned char *)mm_alloc_page();
		if (!ext_buf_b)
			return -1;
	}
	if (!ext_buf_c) {
		ext_buf_c = (unsigned char *)mm_alloc_page();
		if (!ext_buf_c)
			return -1;
	}
	return 0;
}

struct ext_fs *ext_pool_slot(unsigned int index)
{
	unsigned int pages;

	if (index >= VFS_MAX_MOUNTS)
		return 0;
	if (!ext_pool) {
		pages = (unsigned int)((sizeof(struct ext_fs) * VFS_MAX_MOUNTS +
					PAGE_SIZE - 1) / PAGE_SIZE);
		ext_pool = (struct ext_fs *)mm_alloc_pages(pages);
		if (!ext_pool)
			return 0;
		ext_memzero(ext_pool, pages * PAGE_SIZE);
	}
	return &ext_pool[index];
}

static const char *ext_type_name_for(unsigned int type)
{
	switch (type) {
	case 3:  return "ext3";
	case 4:  return "ext4";
	default: return "ext2";
	}
}

const char *ext_type_name(const struct ext_fs *fs)
{
	return ext_type_name_for(fs->type);
}

const char *ext_label(const struct ext_fs *fs)
{
	return fs->label;
}

unsigned int ext_total_sectors(const struct ext_fs *fs)
{
	return fs->total_sectors;
}

int ext_is_writable(const struct ext_fs *fs)
{
	return fs->writable;
}

static int ext_feature_ok(unsigned int incompat)
{
	unsigned int supported =
		EXT_FEATURE_INCOMPAT_FILETYPE |
		EXT_FEATURE_INCOMPAT_RECOVER |
		EXT_FEATURE_INCOMPAT_EXTENTS |
		EXT_FEATURE_INCOMPAT_64BIT |
		EXT_FEATURE_INCOMPAT_FLEX_BG |
		EXT_FEATURE_INCOMPAT_EA_INODE |
		EXT_FEATURE_INCOMPAT_CSUM_SEED |
		EXT_FEATURE_INCOMPAT_LARGEDIR;

	return (incompat & ~supported) == 0;
}

int ext_mount(blk_dev_t *dev, unsigned int part_lba, struct ext_fs *fs)
{
	const unsigned char *sb;
	unsigned int log_block, bpg, ipg, state;
	unsigned long long blocks;
	unsigned long long gdt_bytes, gdt_end;
	unsigned int i;

	if (!dev || !fs)
		return -1;
	ext_memzero(fs, sizeof(*fs));
	fs->dev = dev;
	fs->part_lba = part_lba;
	if (ext_buffers_init() != 0)
		return -1;
	if (dev->total_sectors && part_lba + 4 > dev->total_sectors)
		return -1;
	if (blk_read(dev, part_lba + 2, ext_buf_b, 2) != 0)
		return -1;
	sb = ext_buf_b;
	if (ext_rd16(sb + 0x38) != EXT_MAGIC)
		return -1;

	fs->inodes_count = ext_rd32(sb + 0x00);
	blocks = ext_rd32(sb + 0x04);
	bpg = ext_rd32(sb + 0x20);
	ipg = ext_rd32(sb + 0x28);
	fs->first_data_block = ext_rd32(sb + 0x14);
	log_block = ext_rd32(sb + 0x18);
	state = ext_rd16(sb + 0x3A);
	fs->rev_level = ext_rd32(sb + 0x4C);
	fs->feature_compat = ext_rd32(sb + 0x5C);
	fs->feature_incompat = ext_rd32(sb + 0x60);
	fs->feature_ro_compat = ext_rd32(sb + 0x64);
	fs->inode_size = (fs->rev_level >= 1) ? ext_rd16(sb + 0x58) : 128;
	fs->desc_size = (fs->feature_incompat & EXT_FEATURE_INCOMPAT_64BIT) ?
			ext_rd16(sb + 0xFE) : 32;
	fs->checksum_seed = ext_rd32(sb + 0x270);
	if (fs->feature_incompat & EXT_FEATURE_INCOMPAT_64BIT)
		blocks |= (unsigned long long)ext_rd32(sb + 0x150) << 32;
	if (!fs->inodes_count || !blocks || !bpg || !ipg ||
	    fs->first_data_block > 1 || log_block > 2)
		return -1;
	fs->block_size = 1024u << log_block;
	fs->block_shift = 10 + log_block;
	fs->sectors_per_block = fs->block_size >> 9;
	if (fs->inode_size < EXT_INODE_SIZE_MIN ||
	    fs->inode_size > EXT_INODE_SIZE_MAX ||
	    fs->inode_size > fs->block_size ||
	    (fs->block_size % fs->inode_size) != 0 ||
	    fs->desc_size < 32 || fs->desc_size > 64 ||
	    (fs->block_size % fs->desc_size) != 0)
		return -1;
	if (!ext_feature_ok(fs->feature_incompat)) {
		ext_log("ext: unsupported incompat features ");
		ext_log_hex(fs->feature_incompat);
		ext_log("\n");
		return -1;
	}
	/* The block layer addresses 32-bit LBAs, so a block count above
	 * 32 bits is not reachable anyway.  Keeping it 32-bit also avoids a
	 * 64-bit division (the kernel has no libgcc). */
	if (blocks > 0xFFFFFFFFull)
		return -1;
	fs->blocks_count = blocks;
	fs->blocks_per_group = bpg;
	fs->inodes_per_group = ipg;
	fs->group_count = (unsigned int)blocks / bpg;
	if ((unsigned int)blocks % bpg)
		fs->group_count++;
	if (!fs->group_count || fs->group_count > 0x00100000u)
		return -1;
	gdt_bytes = (unsigned long long)fs->group_count * fs->desc_size;
	gdt_end = ((unsigned long long)(fs->first_data_block + 1) *
		   fs->block_size + gdt_bytes + fs->block_size - 1) >>
		  fs->block_shift;
	if (gdt_end > blocks)
		return -1;
	fs->total_sectors = (blocks * fs->sectors_per_block > 0xFFFFFFFFull) ?
			    0xFFFFFFFFu :
			    (unsigned int)(blocks * fs->sectors_per_block);
	fs->clean = (state & 1) &&
		    !(fs->feature_incompat & EXT_FEATURE_INCOMPAT_RECOVER);
	fs->free_blocks_count = ext_rd32(sb + 0x0C);
	fs->free_inodes_count = ext_rd32(sb + 0x10);
	fs->writable = fs->clean &&
		!(fs->feature_compat & EXT_FEATURE_COMPAT_HAS_JOURNAL) &&
		!(fs->feature_ro_compat & ~EXT_RO_RW_OK) &&
		!(fs->feature_incompat &
		  (EXT_FEATURE_INCOMPAT_RECOVER |
		   EXT_FEATURE_INCOMPAT_INLINE_DATA |
		   EXT_FEATURE_INCOMPAT_ENCRYPT |
		   EXT_FEATURE_INCOMPAT_CASEFOLD |
		   EXT_FEATURE_INCOMPAT_EA_INODE));

	ext_memcopy(fs->uuid, sb + 0x68, 16);
	for (i = 0; i < 16 && sb[0x78 + i]; i++)
		fs->label[i] = (char)sb[0x78 + i];
	fs->label[i] = '\0';
	while (i > 0 && (fs->label[i - 1] == ' ' || fs->label[i - 1] == '\0'))
		fs->label[--i] = '\0';

	if ((fs->feature_incompat &
	     (EXT_FEATURE_INCOMPAT_64BIT | EXT_FEATURE_INCOMPAT_EXTENTS |
	      EXT_FEATURE_INCOMPAT_FLEX_BG)) ||
	    (fs->feature_ro_compat & EXT_FEATURE_RO_METADATA_CSUM))
		fs->type = 4;
	else if (fs->feature_compat & EXT_FEATURE_COMPAT_HAS_JOURNAL)
		fs->type = 3;
	else
		fs->type = 2;

	/* Prove the descriptor table and root inode before publishing it. */
	{
		struct ext_group gd;
		struct ext_inode root;
		unsigned int ino;

		if (ext_group_desc(fs, 0, &gd) != 0 ||
		    ext_inode_read(fs, EXT_ROOT_INO, &root) != 0)
			return -1;
		if (!ext_inode_is_dir(&root))
			return -1;
		if (ext_find_in_dir(fs, &root, ".", &ino) != 0)
			return -1;
	}
	fs->alloc_group_hint = 0;
	fs->inode_group_hint = 0;
	fs->next_generation = 1;
	fs->generation = ++ext_generation;
	if (!fs->generation)
		fs->generation = ++ext_generation;
	fs->cur_gen = 0;
	fs->cur_ino = 0;
	fs->desc_valid = 0;
	fs->dir_buf_valid = 0;
	fs->mounted = 1;
	ext_log("ext: ");
	ext_log(ext_type_name(fs));
	ext_log(" ");
	ext_log(fs->label[0] ? fs->label : "(no label)");
	if (!fs->clean) {
		ext_log(" (unclean; journal not replayed)");
	} else if (!fs->writable) {
		ext_log(" (read-only: journal/checksum/unsupported features)");
	} else {
		ext_log(" (writable)");
	}
	ext_log("\n");
	return 0;
}
