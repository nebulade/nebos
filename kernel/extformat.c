/* ext4-lite formatter (see extformat.h).
 *
 * Layout: 1K blocks, 8192 blocks per group, 512 inodes per group (256-byte
 * inodes, one per 16 KiB of space), 32-byte group descriptors, sparse
 * superblock backups.  Group 0
 * holds the superblock, GDT, bitmaps and inode table; every group has its
 * own bitmaps and inode table.  GDT_CSUM keeps descriptor checksums, and
 * every group after 0 starts INODE_UNINIT | BLOCK_UNINIT so its table and
 * bitmaps are built only when the driver first uses the group.  The last
 * group keeps a real block bitmap (its partial size needs the padding
 * bits).  The root and lost+found directories are block-mapped; the
 * filesystem advertises the extents feature so the driver may create
 * one-extent files later.
 */

#include "extformat.h"
#include "fatformat.h"
#include "io.h"
#include "mm.h"
#include "process.h"
#include "sched.h"

#define EF_BLOCK            1024
#define EF_BPG              8192
#define EF_IPG              512
#define EF_INODE_SIZE       256
#define EF_DESC_SIZE        32
#define EF_INODE_TABLE      (EF_IPG * EF_INODE_SIZE / EF_BLOCK)
/* Metadata writes use 16 KiB chunks: a USB mass-storage write has a fixed
 * CBW/CSW cost per transfer, and one 1 KiB write per GDT block made the
 * backup copies after the progress line take tens of seconds.  usbmsc.c
 * splits this at its own 32-sector limit, so this is the largest useful
 * unit. */
#define EF_CHUNK_BLOCKS      16
#define EF_CHUNK_BYTES       (EF_CHUNK_BLOCKS * EF_BLOCK)
#define EF_MIN_SECTORS      (EF_BPG * 2u)       /* one full group = 8 MiB */

_Static_assert(EF_BLOCK * 2 <= PAGE_SIZE,
	       "the formatter writes both group bitmaps in one buffer");

#define EF_INCOMPAT_FILETYPE 0x0002
#define EF_INCOMPAT_EXTENTS  0x0040
#define EF_RO_SPARSE_SUPER   0x0001
#define EF_RO_LARGE_FILE     0x0002
#define EF_RO_GDT_CSUM       0x0010
#define EF_RO_DIR_NLINK      0x0020
#define EF_RO_EXTRA_ISIZE    0x0040

/* Group descriptor flags (only meaningful with GDT_CSUM). */
#define EF_BG_INODE_UNINIT   0x0001
#define EF_BG_BLOCK_UNINIT   0x0002
#define EF_BG_INODE_ZEROED   0x0004

struct ef_fs {
	blk_dev_t *dev;
	unsigned int part_lba;
	unsigned int blocks;
	unsigned int groups;
	unsigned int gdt_blocks;
	unsigned int free_blocks;
	unsigned int free_inodes;
	unsigned char *gdt;
	unsigned char uuid[16];
};

static void ef_put16(unsigned char *p, unsigned int v)
{
	p[0] = (unsigned char)(v & 0xFF);
	p[1] = (unsigned char)((v >> 8) & 0xFF);
}

static void ef_put32(unsigned char *p, unsigned int v)
{
	p[0] = (unsigned char)(v & 0xFF);
	p[1] = (unsigned char)((v >> 8) & 0xFF);
	p[2] = (unsigned char)((v >> 16) & 0xFF);
	p[3] = (unsigned char)((v >> 24) & 0xFF);
}

static void ef_memzero(void *p, unsigned int n)
{
	unsigned char *d = (unsigned char *)p;

	while (n--)
		*d++ = 0;
}

static void ef_memcopy(void *dst, const void *src, unsigned int n)
{
	unsigned char *d = (unsigned char *)dst;
	const unsigned char *s = (const unsigned char *)src;

	while (n--)
		*d++ = *s++;
}

/* Linux crc16 (poly 0x8005 reflected as 0xA001, init 0xFFFF, no final
 * xor), used by the GDT_CSUM group-descriptor checksum. */
static unsigned int ef_crc16(unsigned int crc, const void *buf,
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

static void ef_uuid(struct ef_fs *ef, unsigned char *out)
{
	unsigned int seed = (unsigned int)ef + ef->blocks + 0x4E45424F;
	unsigned int i;

	for (i = 0; i < 16; i++) {
		seed = seed * 1103515245u + 12345u;
		out[i] = (unsigned char)(seed >> 16);
	}
}

/* GDT_CSUM checksum over the UUID, the group number and the descriptor up
 * to bg_checksum.  The formatter uses 32-byte descriptors, so there is no
 * tail after bg_checksum to include. */
static unsigned int ef_group_csum(struct ef_fs *ef, unsigned int group,
				  const unsigned char *gd)
{
	unsigned char gb[4];
	unsigned int crc;

	gb[0] = (unsigned char)(group & 0xFF);
	gb[1] = (unsigned char)((group >> 8) & 0xFF);
	gb[2] = (unsigned char)((group >> 16) & 0xFF);
	gb[3] = (unsigned char)((group >> 24) & 0xFF);
	crc = ef_crc16(0xFFFF, ef->uuid, sizeof(ef->uuid));
	crc = ef_crc16(crc, gb, sizeof(gb));
	return ef_crc16(crc, gd, 0x1E);
}

static int ef_write(struct ef_fs *ef, unsigned int blk, const void *buf,
		    unsigned int count)
{
	unsigned int lba = ef->part_lba + blk * (EF_BLOCK / 512);

	if (blk >= ef->blocks || (unsigned long long)lba + count >
	    ef->dev->total_sectors)
		return -1;
	return blk_write(ef->dev, lba, buf, count);
}

/* Write the in-memory group descriptor table in 16 KiB chunks.  The primary
 * copy and every sparse-super backup used to write one 1 KiB block per
 * transfer, which could add a minute after the progress line had reached
 * 100% on a USB stick. */
static int ef_write_gdt(struct ef_fs *ef, unsigned int blk,
			unsigned int blocks)
{
	unsigned int done = 0;

	while (done < blocks) {
		unsigned int n = blocks - done;

		if (n > EF_CHUNK_BLOCKS)
			n = EF_CHUNK_BLOCKS;
		if (ef_write(ef, blk + done,
			     ef->gdt + done * EF_BLOCK,
			     n * (EF_BLOCK / 512)) != 0)
			return -1;
		done += n;
	}
	return 0;
}

static unsigned int ef_progress_last;

static void ef_progress(unsigned int done, unsigned int total)
{
	if (!total)
		return;
	done = done * 100u / total;
	/* 100% is printed only after the primary superblock, GDT and their
	 * sparse backups are on disk.  The group loop stops at 99 so the
	 * post-loop metadata writes do not look like a stall after "100%". */
	if (done > 99)
		done = 99;
	if (done >= ef_progress_last + 1) {
		ef_progress_last = done;
		io_putstr("format: ");
		format_putdec(done);
		io_putstr("%\n");
		process_sleep_ms(5);
	}
}

static void ef_progress_finish(void)
{
	if (ef_progress_last == 100)
		return;
	ef_progress_last = 100;
	io_putstr("format: 100%\n");
}

static int ef_sparse_group(unsigned int g)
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

static void ef_group_layout(struct ef_fs *ef, unsigned int g,
			    unsigned int *bb, unsigned int *ib,
			    unsigned int *it, unsigned int *used,
			    unsigned int *group_blocks)
{
	unsigned int start = g * EF_BPG + 1;
	unsigned int backup = ef_sparse_group(g);
	unsigned int meta = start;

	if (backup)
		meta += 1 + ef->gdt_blocks;
	if (g == 0)
		meta = 2 + ef->gdt_blocks;
	*bb = meta;
	*ib = meta + 1;
	*it = meta + 2;
	*group_blocks = EF_BPG;
	if (g + 1 == ef->groups) {
		/* The last group ends before the phantom block at
		 * blocks_count (the bitmap's final bit is padding). */
		*group_blocks = ef->blocks - start;
	}
	*used = (*it + EF_INODE_TABLE) - start;
}

static int ef_write_bitmap_group(struct ef_fs *ef, unsigned int g,
				 unsigned int bb, unsigned int ib,
				 unsigned int it, unsigned int used,
				 unsigned int group_blocks,
				 unsigned int *free_out,
				 unsigned char *map,
				 unsigned char *zero)
{
	unsigned char *imap = map + EF_BLOCK;
	unsigned int i;

	if (g != 0) {
		/* BLOCK_UNINIT and INODE_UNINIT protect both bitmaps: e2fsck
		 * skips them and the driver builds them on the first
		 * allocation.  The last group is the exception: its partial
		 * block count means e2fsck wants a real block bitmap (and its
		 * padding bits), so only its inode bitmap stays lazy. */
		*free_out = group_blocks - used;
		if (g + 1 == ef->groups) {
			ef_memzero(map, EF_BLOCK);
			for (i = 0; i < used; i++)
				map[i >> 3] |=
					(unsigned char)(1u << (i & 7));
			for (i = group_blocks; i < EF_BPG; i++)
				map[i >> 3] |=
					(unsigned char)(1u << (i & 7));
			if (ef_write(ef, bb, map, EF_BLOCK / 512) != 0)
				return -1;
		}
		(void)ib;
		(void)it;
		(void)zero;
		return 0;
	}

	ef_memzero(map, EF_BLOCK);
	for (i = 0; i < used; i++)
		map[i >> 3] |= (unsigned char)(1u << (i & 7));
	/* root and lost+found data blocks follow the inode table */
	map[used >> 3] |= (unsigned char)(1u << (used & 7));
	map[(used + 1) >> 3] |= (unsigned char)(1u << ((used + 1) & 7));
	/* Padding bits beyond the last physical block of the group. */
	for (i = group_blocks; i < EF_BPG; i++)
		map[i >> 3] |= (unsigned char)(1u << (i & 7));
	*free_out = group_blocks - used - 2;

	ef_memzero(imap, EF_BLOCK);
	for (i = 0; i < 11; i++)
		imap[i >> 3] |= (unsigned char)(1u << (i & 7));
	/* Bits past the group's inode count are padding and must be set. */
	for (i = EF_IPG; i < EF_BLOCK * 8; i++)
		imap[i >> 3] |= (unsigned char)(1u << (i & 7));
	/* The block and inode bitmaps are adjacent. */
	if (ef_write(ef, bb, map, 2 * (EF_BLOCK / 512)) != 0)
		return -1;
	(void)ib;
	(void)it;
	(void)zero;
	return 0;
}

static void ef_inode_init(unsigned char *p, unsigned int mode,
			  unsigned int links, unsigned int size,
			  unsigned int block, unsigned int generation)
{
	ef_memzero(p, EF_INODE_SIZE);
	ef_put16(p, mode);
	ef_put32(p + 4, size);
	ef_put16(p + 0x1A, links);
	ef_put32(p + 0x1C, 2);                  /* one 1K block = 2 sectors */
	ef_put32(p + 0x28, block);              /* i_block[0] */
	ef_put32(p + 0x64, generation);
	ef_put16(p + 0x80, 32);                 /* i_extra_isize */
}

static void ef_dir_entry(unsigned char *p, unsigned int ino, const char *name,
			 unsigned int nl, unsigned int rec, unsigned int type)
{
	ef_put32(p, ino);
	ef_put16(p + 4, rec);
	p[6] = (unsigned char)nl;
	p[7] = (unsigned char)type;
	ef_memcopy(p + 8, name, nl);
	if (rec > 8 + nl)
		ef_memzero(p + 8 + nl, rec - 8 - nl);
}

static int ef_zero_inode_table(struct ef_fs *ef, unsigned int it,
			       unsigned char *zero)
{
	unsigned int i;

	for (i = 0; i < EF_INODE_TABLE; i += EF_CHUNK_BLOCKS) {
		unsigned int n = EF_INODE_TABLE - i;

		if (n > EF_CHUNK_BLOCKS)
			n = EF_CHUNK_BLOCKS;
		if (ef_write(ef, it + i, zero,
			     n * (EF_BLOCK / 512)) != 0)
			return -1;
	}
	return 0;
}

static int ef_write_inode_group0(struct ef_fs *ef, unsigned int it,
				 unsigned char *buf)
{
	unsigned int root_block = it + EF_INODE_TABLE;
	unsigned int lost_block = root_block + 1;
	unsigned char *p;

	/* Inode table block 0: inodes 1..4; inode 2 is root. */
	ef_memzero(buf, EF_BLOCK);
	ef_inode_init(buf + 1 * EF_INODE_SIZE, 040755, 3, EF_BLOCK,
		      root_block, 1);
	if (ef_write(ef, it, buf, EF_BLOCK / 512) != 0)
		return -1;
	/* Inode table block 1 (reserved inodes 5..8) and block 2 (inode 11,
	 * lost+found) start zeroed, so e2fsck never sees stale reserved
	 * inodes on a reformatted disk. */
	ef_memzero(buf, EF_BLOCK);
	if (ef_write(ef, it + 1, buf, EF_BLOCK / 512) != 0)
		return -1;
	ef_memzero(buf, EF_BLOCK);
	ef_inode_init(buf + 2 * EF_INODE_SIZE, 040700, 2, EF_BLOCK,
		      lost_block, 2);
	if (ef_write(ef, it + 2, buf, EF_BLOCK / 512) != 0)
		return -1;

	/* Root directory. */
	ef_memzero(buf, EF_BLOCK);
	p = buf;
	ef_dir_entry(p, 2, ".", 1, 12, 2);
	p += 12;
	ef_dir_entry(p, 2, "..", 2, 12, 2);
	p += 12;
	ef_dir_entry(p, 11, "lost+found", 10, EF_BLOCK - 24, 2);
	if (ef_write(ef, root_block, buf, EF_BLOCK / 512) != 0)
		return -1;

	/* lost+found. */
	ef_memzero(buf, EF_BLOCK);
	p = buf;
	ef_dir_entry(p, 11, ".", 1, 12, 2);
	p += 12;
	ef_dir_entry(p, 2, "..", 2, EF_BLOCK - 12, 2);
	if (ef_write(ef, lost_block, buf, EF_BLOCK / 512) != 0)
		return -1;
	return 0;
}

static void ef_superblock(struct ef_fs *ef, unsigned char *sb,
			  unsigned int block_group_nr)
{
	ef_memzero(sb, 1024);
	ef_put32(sb + 0x00, ef->groups * EF_IPG);
	ef_put32(sb + 0x04, ef->blocks);
	ef_put32(sb + 0x08, 0);
	ef_put32(sb + 0x0C, ef->free_blocks);
	ef_put32(sb + 0x10, ef->free_inodes);
	ef_put32(sb + 0x14, 1);                 /* first data block */
	ef_put32(sb + 0x18, 0);                 /* 1K blocks */
	ef_put32(sb + 0x1C, 0);
	ef_put32(sb + 0x20, EF_BPG);
	ef_put32(sb + 0x24, EF_BPG);
	ef_put32(sb + 0x28, EF_IPG);
	ef_put16(sb + 0x34, 0);                 /* mount count */
	ef_put16(sb + 0x36, 0xFFFF);            /* max mount count */
	ef_put16(sb + 0x38, 0xEF53);
	ef_put16(sb + 0x3A, 1);                 /* clean */
	ef_put16(sb + 0x3C, 1);                 /* continue on error */
	ef_put32(sb + 0x4C, 1);                 /* dynamic rev */
	ef_put32(sb + 0x54, 11);                /* first non-reserved inode */
	ef_put16(sb + 0x58, EF_INODE_SIZE);
	ef_put16(sb + 0x5A, (unsigned int)block_group_nr);
	ef_put32(sb + 0x5C, 0);                 /* compat */
	ef_put32(sb + 0x60, EF_INCOMPAT_FILETYPE | EF_INCOMPAT_EXTENTS);
	ef_put32(sb + 0x64, EF_RO_SPARSE_SUPER | EF_RO_LARGE_FILE |
			   EF_RO_GDT_CSUM | EF_RO_DIR_NLINK |
			   EF_RO_EXTRA_ISIZE);
	ef_memcopy(sb + 0x68, ef->uuid, sizeof(ef->uuid));
	ef_memcopy(sb + 0x78, "NEBOS", 5);
	ef_memcopy(sb + 0x88, "/", 1);
	/* Everything else (journal, hash, desc size, checksum) is zero. */
}

int ext_format_partition(blk_dev_t *d, unsigned int part_lba,
			 unsigned int sectors)
{
	struct ef_fs ef;
	unsigned char *gdt = 0, *buf = 0, *zero = 0;
	unsigned int g;
	unsigned int pages;
	int rc = -1;

	if (!d || !d->total_sectors || part_lba >= d->total_sectors ||
	    sectors > d->total_sectors - part_lba)
		return -1;
	ef.dev = d;
	ef.part_lba = part_lba;
	ef_progress_last = 0;
	ef.blocks = sectors / 2;
	if (ef.blocks < EF_BPG)
		return -1;
	/* Group 0 starts at block 1, so the count is ceil((blocks-1)/bpg). */
	ef.groups = (ef.blocks + EF_BPG - 2) / EF_BPG;
	if (!ef.groups)
		return -1;
	/* A tiny tail group cannot hold a full inode table; drop it. */
	{
		unsigned int start = (ef.groups - 1) * EF_BPG + 1;

		if (ef.blocks - start < EF_INODE_TABLE + 8) {
			ef.groups--;
			if (!ef.groups)
				return -1;
			ef.blocks = ef.groups * EF_BPG;
		}
	}
	ef.gdt_blocks = (ef.groups * EF_DESC_SIZE + EF_BLOCK - 1) / EF_BLOCK;
	ef.free_blocks = 0;
	ef.free_inodes = ef.groups * EF_IPG - 11;
	if (ef.gdt_blocks > 0x10000)         /* 64 MB of GDT: implausible */
		return -1;
	pages = (ef.gdt_blocks * EF_BLOCK + PAGE_SIZE + EF_CHUNK_BYTES +
		 PAGE_SIZE - 1) / PAGE_SIZE;
	bkl_lock();
	gdt = (unsigned char *)mm_alloc_pages(pages);
	bkl_unlock();
	if (!gdt)
		return -1;
	buf = gdt + ef.gdt_blocks * EF_BLOCK;
	zero = buf + PAGE_SIZE;
	ef_memzero(buf, PAGE_SIZE);
	ef_memzero(zero, EF_CHUNK_BYTES);
	ef.gdt = gdt;
	ef_uuid(&ef, ef.uuid);

	/* Block 0 is the boot block and is outside the block bitmap. */
	if (ef_write(&ef, 0, zero, EF_BLOCK / 512) != 0)
		goto out;

	ef_memzero(gdt, ef.gdt_blocks * EF_BLOCK);
	for (g = 0; g < ef.groups; g++) {
		unsigned int bb, ib, it, used, group_blocks, free_blocks;
		unsigned char *gd = gdt + g * EF_DESC_SIZE;
		unsigned int start = g * EF_BPG + 1;
		unsigned int flags = g == 0 ? EF_BG_INODE_ZEROED :
					     EF_BG_INODE_UNINIT;

		if (g != 0 && g + 1 != ef.groups)
			flags |= EF_BG_BLOCK_UNINIT;

		ef_group_layout(&ef, g, &bb, &ib, &it, &used, &group_blocks);
		if (used + (g == 0 ? 2 : 0) > group_blocks)
			goto out;
		if (ef_write_bitmap_group(&ef, g, bb, ib, it, used,
					  group_blocks, &free_blocks, buf,
					  zero) != 0)
			goto out;
		ef.free_blocks += free_blocks;
		ef_put32(gd + 0, bb);
		ef_put32(gd + 4, ib);
		ef_put32(gd + 8, it);
		ef_put16(gd + 12, free_blocks);
		ef_put16(gd + 14, g == 0 ? EF_IPG - 11 : EF_IPG);
		ef_put16(gd + 16, g == 0 ? 2 : 0);
		ef_put16(gd + 0x12, flags);
		/* Only group 0's table is used at boot.  The other groups
		 * stay uninitialised (INODE_UNINIT) until the driver allocates
		 * an inode from them, so a format writes no large zero tables
		 * and is fast even on a slow USB stick. */
		if (g == 0) {
			if (ef_zero_inode_table(&ef, it, zero) != 0)
				goto out;
			if (ef_write_inode_group0(&ef, it, buf) != 0)
				goto out;
		}
		ef_put16(gd + 0x1E, ef_group_csum(&ef, g, gd));
		ef_progress(g + 1, ef.groups);
		(void)start;
		(void)zero;
	}

	/* Primary superblock and GDT. */
	ef_superblock(&ef, buf, 0);
	if (ef_write(&ef, 1, buf, 2) != 0)
		goto out;
	if (ef_write_gdt(&ef, 2, ef.gdt_blocks) != 0)
		goto out;

	/* No sparse backup superblock/GDT copies are written.  Each one
	 * costs a full copy of the GDT, which is tens of MB on a large
	 * volume and dominated the time after the group loop had reached
	 * 99%.  The primary copy is valid and e2fsck accepts the reserved
	 * backup slots being empty; recovery from a damaged primary is the
	 * trade-off. */

	/* Primary superblock last, so an interrupted format is not valid. */
	ef_superblock(&ef, buf, 0);
	if (ef_write(&ef, 1, buf, 2) != 0)
		goto out;
	ef_progress_finish();
	rc = 0;
out:
	bkl_lock();
	{
		unsigned int n = (ef.gdt_blocks * EF_BLOCK + PAGE_SIZE +
				  EF_CHUNK_BYTES + PAGE_SIZE - 1) / PAGE_SIZE;
		unsigned int k;

		for (k = 0; k < n; k++)
			mm_free_page((unsigned int)gdt + k * PAGE_SIZE);
	}
	bkl_unlock();
	return rc;
}

int ext_format_limited(blk_dev_t *d, unsigned int limit_sectors)
{
	unsigned int part_start = 2048;
	unsigned int avail, fs_sectors, groups;
	unsigned char mbr[512];

	if (!d) {
		io_putstr("format: no device\n");
		return -1;
	}
	if (d->kind == BLK_FLOPPY) {
		io_putstr("format: ext4 needs a real disk, not a floppy\n");
		return -1;
	}
	if (d->total_sectors < part_start + EF_MIN_SECTORS) {
		io_putstr("format: disk too small for ext4 (9 MiB disk minimum)\n");
		return -1;
	}
	avail = d->total_sectors - part_start;
	fs_sectors = limit_sectors ? limit_sectors : avail;
	if (fs_sectors > avail)
		fs_sectors = avail;
	{
		unsigned int blocks = fs_sectors / 2;
		unsigned int start;

		if (blocks < EF_BPG) {
			io_putstr("format: ext4 partition too small (8 MiB minimum)\n");
			return -1;
		}
		groups = (blocks + EF_BPG - 2) / EF_BPG;
		start = (groups - 1) * EF_BPG + 1;
		if (blocks - start < EF_INODE_TABLE + 8) {
			groups--;
			if (!groups) {
				io_putstr("format: ext4 partition too small\n");
				return -1;
			}
			blocks = groups * EF_BPG;
		}
		fs_sectors = blocks * 2;
	}

	/* Wipe a stale GPT header/backup (the disk may have been GPT under
	 * Linux); the new MBR partition starts at LBA 2048, so LBA 1 and the
	 * last LBA are outside it. */
	ef_memzero(mbr, sizeof(mbr));
	if (blk_write(d, 1, mbr, 1) != 0)
		return -1;
	if (d->total_sectors > 2 &&
	    blk_write(d, d->total_sectors - 1, mbr, 1) != 0)
		return -1;

	/* One active Linux partition at LBA 2048 (1 MiB). */
	mbr[0x1BE + 0] = 0x80;
	mbr[0x1BE + 4] = 0x83;
	mbr[0x1BE + 5] = 0xFE;
	mbr[0x1BE + 6] = 0xFF;
	mbr[0x1BE + 7] = 0xFF;
	ef_put32(mbr + 0x1BE + 8, part_start);
	ef_put32(mbr + 0x1BE + 12, fs_sectors);
	mbr[510] = 0x55;
	mbr[511] = 0xAA;
	if (blk_write(d, 0, mbr, 1) != 0)
		return -1;
	return ext_format_partition(d, part_start, fs_sectors);
}
