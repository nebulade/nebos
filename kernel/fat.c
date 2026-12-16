/* FAT12/16/32 filesystem, device-parameterized (reads/writes via blk_read/blk_write). */

#include "fat.h"
#include "io.h"
#include "tzconf.h"

#define SECTOR_SIZE     512
#define ROOT_ENTRY_SIZE 32

static unsigned char sector_buf[SECTOR_SIZE];

/* Small read cache for FAT and directory sectors.  Reading a file through
 * the fd API refreshes its directory entry and walks the cluster chain in
 * 16 KB chunks; without a cache each chunk rereads the directory sector and
 * every cluster link is a separate sector read (a head seek on a real disk).
 * Metadata writes go through fat_write_sector(), which updates a cached
 * copy, and fat_mount() drops stale entries.  Data bulk writes do not use
 * this path. */
#define FAT_SCACHE 4
struct fat_scache {
	fat_fs_t *fs;
	unsigned int lba;
	unsigned char data[SECTOR_SIZE];
};
static struct fat_scache fat_scache[FAT_SCACHE];
static unsigned int fat_scache_next;

static unsigned int rd16(const unsigned char *p)
{
	return (unsigned int)p[0] | ((unsigned int)p[1] << 8);
}

static unsigned int rd32(const unsigned char *p)
{
	return (unsigned int)p[0] | ((unsigned int)p[1] << 8) |
	       ((unsigned int)p[2] << 16) | ((unsigned int)p[3] << 24);
}

/* ---- low-level sector access (fs-relative LBA) ---- */

static int fat_read_sector(fat_fs_t *fs, unsigned int lba)
{
	if (blk_read(fs->dev, fs->part_lba + lba, sector_buf, 1) != 0)
		return -2;
	return 0;
}

static int fat_write_sector(fat_fs_t *fs, unsigned int lba)
{
	unsigned int i;

	if (blk_write(fs->dev, fs->part_lba + lba, sector_buf, 1) != 0)
		return -2;
	for (i = 0; i < FAT_SCACHE; i++) {
		struct fat_scache *c = &fat_scache[i];

		if (c->fs == fs && c->lba == lba) {
			unsigned int k;

			for (k = 0; k < SECTOR_SIZE; k++)
				c->data[k] = sector_buf[k];
		}
	}
	return 0;
}

/* Cached wrapper for metadata (FAT and directory) sectors. */
static int fat_read_meta(fat_fs_t *fs, unsigned int lba)
{
	unsigned int i, k;

	for (i = 0; i < FAT_SCACHE; i++) {
		struct fat_scache *c = &fat_scache[i];

		if (c->fs == fs && c->lba == lba) {
			for (k = 0; k < SECTOR_SIZE; k++)
				sector_buf[k] = c->data[k];
			return 0;
		}
	}
	if (fat_read_sector(fs, lba) != 0)
		return -2;
	{
		struct fat_scache *c =
			&fat_scache[fat_scache_next++ & (FAT_SCACHE - 1)];

		c->fs = fs;
		c->lba = lba;
		for (k = 0; k < SECTOR_SIZE; k++)
			c->data[k] = sector_buf[k];
	}
	return 0;
}

static int fat_read_data(fat_fs_t *fs, unsigned int lba, void *buf, unsigned int count)
{
	if (blk_read(fs->dev, fs->part_lba + lba, buf, count) != 0)
		return -2;
	return 0;
}

/* ---- FAT entry access (12/16/32-bit) ---- */

static int fat_is_eoc(fat_fs_t *fs, unsigned int v)
{
	if (fs->type == FAT12) return v >= 0xFF8;
	if (fs->type == FAT16) return v >= 0xFFF8;
	return v >= 0x0FFFFFF8u;
}

static unsigned int fat_eoc(fat_fs_t *fs)
{
	if (fs->type == FAT32) return 0x0FFFFFFFu;
	if (fs->type == FAT16) return 0xFFFFu;
	return 0xFFFu;
}

static unsigned int fat_entry_offs(fat_fs_t *fs, unsigned int cluster,
				   unsigned int *nbytes)
{
	if (fs->type == FAT12) {
		*nbytes = 2;
		return (cluster * 3) / 2;
	}
	if (fs->type == FAT16) {
		*nbytes = 2;
		return cluster * 2;
	}
	*nbytes = 4;
	return cluster * 4;
}

static int fat_entry_get(fat_fs_t *fs, unsigned int cluster, unsigned int *value)
{
	unsigned int nbytes, byte_off, sec, within, i;
	unsigned char b[4];

	byte_off = fat_entry_offs(fs, cluster, &nbytes);
	sec = fs->reserved + byte_off / SECTOR_SIZE;
	within = byte_off % SECTOR_SIZE;

	if (fat_read_meta(fs, sec) != 0)
		return -2;
	for (i = 0; i < nbytes; i++) {
		unsigned int idx = within + i;
		if (idx < SECTOR_SIZE) {
			b[i] = sector_buf[idx];
		} else {
			if (idx == SECTOR_SIZE && fat_read_meta(fs, sec + 1) != 0)
				return -2;
			b[i] = sector_buf[idx - SECTOR_SIZE];
		}
	}

	if (fs->type == FAT12) {
		unsigned int w = (unsigned int)b[0] | ((unsigned int)b[1] << 8);
		*value = (cluster & 1) ? (w >> 4) : (w & 0xFFF);
	} else if (fs->type == FAT16) {
		*value = (unsigned int)b[0] | ((unsigned int)b[1] << 8);
	} else {
		*value = ((unsigned int)b[0] | ((unsigned int)b[1] << 8) |
			  ((unsigned int)b[2] << 16) | ((unsigned int)b[3] << 24)) & 0x0FFFFFFFu;
	}
	return 0;
}

static int fat_entry_set(fat_fs_t *fs, unsigned int cluster, unsigned int value)
{
	unsigned int nbytes, byte_off, sec, within, i;
	unsigned char b[4];

	byte_off = fat_entry_offs(fs, cluster, &nbytes);
	sec = fs->reserved + byte_off / SECTOR_SIZE;
	within = byte_off % SECTOR_SIZE;

	/* Read current bytes (may load sec+1 on a straddle). */
	if (fat_read_meta(fs, sec) != 0)
		return -2;
	for (i = 0; i < nbytes; i++) {
		unsigned int idx = within + i;
		if (idx < SECTOR_SIZE) {
			b[i] = sector_buf[idx];
		} else {
			if (idx == SECTOR_SIZE && fat_read_meta(fs, sec + 1) != 0)
				return -2;
			b[i] = sector_buf[idx - SECTOR_SIZE];
		}
	}

	if (fs->type == FAT12) {
		value &= 0xFFF;
		if (cluster & 1) {
			b[0] = (unsigned char)((b[0] & 0x0F) | ((value << 4) & 0xF0));
			b[1] = (unsigned char)((value >> 4) & 0xFF);
		} else {
			b[0] = (unsigned char)(value & 0xFF);
			b[1] = (unsigned char)((b[1] & 0xF0) | ((value >> 8) & 0x0F));
		}
	} else if (fs->type == FAT16) {
		b[0] = (unsigned char)(value & 0xFF);
		b[1] = (unsigned char)((value >> 8) & 0xFF);
	} else {
		value &= 0x0FFFFFFFu;
		b[0] = (unsigned char)(value & 0xFF);
		b[1] = (unsigned char)((value >> 8) & 0xFF);
		b[2] = (unsigned char)((value >> 16) & 0xFF);
		b[3] = (unsigned char)((value >> 24) & 0xFF);
	}

	/* Write back every FAT copy (may straddle two sectors).  Keeping the
	 * mirrors in step avoids a FAT-differs repair on another OS / fsck. */
	for (i = 0; i < fs->num_fats; i++) {
		unsigned int fsec = sec + i * fs->sec_per_fat;
		unsigned int k;

		if (fat_read_meta(fs, fsec) != 0)
			return -2;
		for (k = 0; k < nbytes; k++) {
			unsigned int idx = within + k;

			if (idx < SECTOR_SIZE)
				sector_buf[idx] = b[k];
		}
		if (fat_write_sector(fs, fsec) != 0)
			return -2;
		if (within + nbytes > SECTOR_SIZE) {
			if (fat_read_meta(fs, fsec + 1) != 0)
				return -2;
			for (k = 0; k < nbytes; k++) {
				unsigned int idx = within + k;

				if (idx >= SECTOR_SIZE)
					sector_buf[idx - SECTOR_SIZE] = b[k];
			}
			if (fat_write_sector(fs, fsec + 1) != 0)
				return -2;
		}
	}
	return 0;
}

/* ---- mount ---- */

int fat_mount(blk_dev_t *dev, unsigned int part_lba, fat_fs_t *fs)
{
	unsigned char *b = sector_buf;
	unsigned int root_entries, total, sec_per_fat16, sec_per_fat32;
	unsigned int root_dir_sectors, data_sectors, clusters, spc, media;
	unsigned int fsinfo_sec;

	if (!dev || !fs)
		return -1;

	{
		unsigned int i;

		for (i = 0; i < FAT_SCACHE; i++)
			fat_scache[i].fs = 0;
	}
	fs->dev = dev;
	fs->part_lba = part_lba;
	fs->mounted = 0;

	if (blk_read(dev, part_lba, sector_buf, 1) != 0)
		return -2;

	if (sector_buf[510] != 0x55 || sector_buf[511] != 0xAA)
		return -1;

	fs->bytes_per_sector = rd16(b + 0x0B);
	if (fs->bytes_per_sector != 512)
		return -1;
	spc = b[0x0D];
	if (spc == 0 || (spc & (spc - 1)) != 0 || spc > 128)
		return -1;
	fs->sectors_per_cluster = spc;
	fs->reserved = rd16(b + 0x0E);
	if (fs->reserved < 1)
		return -1;
	fs->num_fats = b[0x10];
	if (fs->num_fats < 1 || fs->num_fats > 2)
		return -1;
	root_entries = rd16(b + 0x11);

	total = rd16(b + 0x13);
	if (total == 0)
		total = rd32(b + 0x20);
	if (total == 0)
		return -1;

	sec_per_fat16 = rd16(b + 0x16);
	sec_per_fat32 = rd32(b + 0x24);
	fs->sec_per_fat = sec_per_fat16 ? sec_per_fat16 : sec_per_fat32;
	if (fs->sec_per_fat == 0)
		return -1;

	root_dir_sectors = (root_entries * 32 + SECTOR_SIZE - 1) / SECTOR_SIZE;
	if (total < fs->reserved + fs->num_fats * fs->sec_per_fat + root_dir_sectors)
		return -1;
	data_sectors = total - fs->reserved - fs->num_fats * fs->sec_per_fat - root_dir_sectors;
	if (data_sectors < spc)
		return -1;
	clusters = data_sectors / spc;

	if (clusters < 4085)
		fs->type = FAT12;
	else if (clusters < 65525)
		fs->type = FAT16;
	else
		fs->type = FAT32;

	fs->root_entries = (fs->type == FAT32) ? 0 : root_entries;
	fs->root_dir_sectors = (fs->type == FAT32) ? 0 : root_dir_sectors;
	fs->root_cluster = (fs->type == FAT32) ? rd32(b + 0x2C) : 0;
	if (fs->type == FAT32 && fs->root_cluster < 2)
		return -1;
	fs->root_start = fs->reserved + fs->num_fats * fs->sec_per_fat;
	fs->data_start = fs->root_start + fs->root_dir_sectors;
	fs->total_sectors = total;
	fs->max_cluster = 2 + (total - fs->data_start) / spc;

	/* Volume label (11 bytes): 0x2B for FAT12/16, 0x47 for FAT32. */
	{
		unsigned int label_off = (fs->type == FAT32) ? 0x47 : 0x2B;
		unsigned int k;
		for (k = 0; k < 11; k++)
			fs->label[k] = (char)b[label_off + k];
		fs->label[11] = '\0';
		for (k = 11; k > 0 && (fs->label[k - 1] == ' ' || fs->label[k - 1] == '\0'); k--)
			;
		fs->label[k] = '\0';
	}

	/* Capture the FSInfo sector number before the media check clobbers
	 * sector_buf (see the allocation-hint block below). */
	fsinfo_sec = (fs->type == FAT32) ? rd16(b + 0x30) : 0;

	/* Validate the FAT media byte: rejects a boot disk whose BPB is fake
	 * (its FAT area is actually kernel code). */
	media = b[0x15];
	if (fat_read_sector(fs, fs->reserved) != 0)
		return -2;
	if (sector_buf[0] != media)
		return -1;

	/* Allocation hint: for FAT32 start from the FSInfo "next free cluster"
	 * when it is sane, so repeated writes do not rescan the whole FAT. */
	fs->next_free = 2;
	if (fs->type == FAT32 && fsinfo_sec != 0 &&
	    fat_read_sector(fs, fsinfo_sec) == 0 &&
	    rd32(sector_buf + 0x000) == 0x41615252u &&
	    rd32(sector_buf + 0x1FC) == 0xAA550000u) {
		unsigned int nf = rd32(sector_buf + 0x1EC);
		if (nf >= 2 && nf < fs->max_cluster)
			fs->next_free = nf;
	}

	fs->mounted = 1;
	return 0;
}

/* ---- name helpers (short 8.3 + VFAT long names) ---- */

#define FAT_MAX_SLOTS    (20 + 1)   /* 255 UTF-16 units: 20 LFN + short */
#define FAT_LFN_SLOTS    20
#define FAT_NO_SLOT      0xFFFFFFFFu

struct fat_slot {
	unsigned int lba;
	unsigned int offset;
};

static unsigned int fat_strlen(const char *s)
{
	unsigned int n = 0;

	while (s[n])
		n++;
	return n;
}

static unsigned int rd16le(const unsigned char *p)
{
	return (unsigned int)p[0] | ((unsigned int)p[1] << 8);
}

static unsigned int rd32le(const unsigned char *p)
{
	return (unsigned int)p[0] | ((unsigned int)p[1] << 8) |
	       ((unsigned int)p[2] << 16) | ((unsigned int)p[3] << 24);
}

/* Decode one UTF-8 code point.  Invalid bytes are kept as their Latin-1
 * code point so arbitrary byte names still round-trip through UTF-16. */
static const unsigned char *utf8_next(const unsigned char *p, unsigned int *cp)
{
	unsigned int c = p[0];

	if (c < 0x80) {
		*cp = c;
		return p + 1;
	}
	if (c >= 0xC2 && c <= 0xDF && (p[1] & 0xC0) == 0x80) {
		*cp = ((c & 0x1F) << 6) | (p[1] & 0x3F);
		return p + 2;
	}
	if (c >= 0xE0 && c <= 0xEF && (p[1] & 0xC0) == 0x80 &&
	    (p[2] & 0xC0) == 0x80) {
		if (!((c == 0xE0 && p[1] < 0xA0) ||
		      (c == 0xED && p[1] >= 0xA0))) {
			*cp = ((c & 0x0F) << 12) | ((p[1] & 0x3F) << 6) |
			      (p[2] & 0x3F);
			return p + 3;
		}
	}
	if (c >= 0xF0 && c <= 0xF4 && (p[1] & 0xC0) == 0x80 &&
	    (p[2] & 0xC0) == 0x80 && (p[3] & 0xC0) == 0x80) {
		unsigned int v = ((c & 7) << 18) | ((p[1] & 0x3F) << 12) |
				 ((p[2] & 0x3F) << 6) | (p[3] & 0x3F);

		if (v >= 0x10000 && v <= 0x10FFFF) {
			*cp = v;
			return p + 4;
		}
	}
	*cp = c;
	return p + 1;
}

static void utf8_put(char *out, unsigned int cap, unsigned int *pos,
		     unsigned int cp)
{
	unsigned int n = *pos;

	if (cp < 0x80) {
		if (n + 1 < cap)
			out[n++] = (char)cp;
	} else if (cp < 0x800) {
		if (n + 2 < cap) {
			out[n++] = (char)(0xC0 | (cp >> 6));
			out[n++] = (char)(0x80 | (cp & 0x3F));
		}
	} else if (cp < 0x10000) {
		if (n + 3 < cap) {
			out[n++] = (char)(0xE0 | (cp >> 12));
			out[n++] = (char)(0x80 | ((cp >> 6) & 0x3F));
			out[n++] = (char)(0x80 | (cp & 0x3F));
		}
	} else if (cp <= 0x10FFFF) {
		if (n + 4 < cap) {
			out[n++] = (char)(0xF0 | (cp >> 18));
			out[n++] = (char)(0x80 | ((cp >> 12) & 0x3F));
			out[n++] = (char)(0x80 | ((cp >> 6) & 0x3F));
			out[n++] = (char)(0x80 | (cp & 0x3F));
		}
	}
	*pos = n;
}

static int name_to_utf16(const char *name, unsigned short *out,
			 unsigned int *count)
{
	const unsigned char *p = (const unsigned char *)name;
	unsigned int n = 0;

	while (*p) {
		unsigned int cp;

		p = utf8_next(p, &cp);
		if (cp >= 0x10000) {
			if (n + 2 > FAT_NAME_MAX)
				return -1;
			cp -= 0x10000;
			out[n++] = (unsigned short)(0xD800 | (cp >> 10));
			out[n++] = (unsigned short)(0xDC00 | (cp & 0x3FF));
		} else {
			if (n + 1 > FAT_NAME_MAX)
				return -1;
			out[n++] = (unsigned short)cp;
		}
	}
	*count = n;
	return 0;
}

static int utf16_to_utf8(const unsigned short *u, unsigned int nunits,
			 char *out, unsigned int cap)
{
	unsigned int i = 0, o = 0, any = 0;

	out[0] = '\0';
	while (i < nunits) {
		unsigned int c = u[i];

		if (!c || c == 0xFFFF)
			break;
		if (c >= 0xD800 && c <= 0xDBFF && i + 1 < nunits &&
		    u[i + 1] >= 0xDC00 && u[i + 1] <= 0xDFFF) {
			c = 0x10000 + ((c - 0xD800) << 10) +
			    (u[i + 1] - 0xDC00);
			i += 2;
		} else {
			if (c >= 0xD800 && c <= 0xDFFF)
				c = '?';
			i++;
		}
		utf8_put(out, cap, &o, c);
		any = 1;
	}
	out[o] = '\0';
	return any ? (int)o : -1;
}

static unsigned short u16_ci(unsigned short c)
{
	if (c >= 'a' && c <= 'z')
		return (unsigned short)(c - 32);
	return c;
}

static int units_eq_ci(const unsigned short *a, unsigned int an,
		       const unsigned short *b, unsigned int bn)
{
	unsigned int i;

	if (an != bn)
		return 0;
	for (i = 0; i < an; i++)
		if (u16_ci(a[i]) != u16_ci(b[i]))
			return 0;
	return 1;
}

static int fat_name_valid(const char *name)
{
	unsigned int len, i;

	if (!name)
		return 0;
	len = fat_strlen(name);
	if (len == 0 || len > FAT_NAME_MAX)
		return 0;
	if ((len == 1 && name[0] == '.') ||
	    (len == 2 && name[0] == '.' && name[1] == '.'))
		return 0;
	if (name[len - 1] == ' ' || name[len - 1] == '.')
		return 0;
	for (i = 0; i < len; i++) {
		unsigned char c = (unsigned char)name[i];

		if (c < 0x20 || c == 0x7F)
			return 0;
		if (c == '"' || c == '*' || c == '/' || c == ':' ||
		    c == '<' || c == '>' || c == '?' || c == '\\' ||
		    c == '|')
			return 0;
	}
	return 1;
}

static void short_name_display(const unsigned char e[11], char *out,
			       unsigned int cap)
{
	unsigned int i, o = 0, be = 8, ee = 11;

	while (be > 0 && e[be - 1] == ' ')
		be--;
	while (ee > 3 && e[ee - 1] == ' ')
		ee--;
	for (i = 0; i < be && o + 1 < cap; i++)
		out[o++] = (char)e[i];
	if (ee > 3) {
		if (o + 1 < cap)
			out[o++] = '.';
		for (i = 8; i < ee && o + 1 < cap; i++)
			out[o++] = (char)e[i];
	}
	out[o] = '\0';
}

/* Characters legal in an 8.3 short name (upper-case form). */
static int short_char_ok(unsigned char c)
{
	if ((c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9'))
		return 1;
	switch (c) {
	case '$': case '%': case '\'': case '-': case '_': case '@':
	case '~': case '`': case '!': case '(': case ')': case '{':
	case '}': case '^': case '#': case '&':
		return 1;
	}
	return 0;
}

/* Try to represent `name` as an exact 8.3 short name.  Returns 1 when the
 * name has 8.3 shape (letters case-folded to upper in `out`), and sets
 * `upper_only` to 1 only when the name was already upper case (so no LFN
 * entries are needed). */
static int make_short_exact(const char *name, unsigned char out[11],
			    int *upper_only)
{
	unsigned int len = fat_strlen(name), i, dot = len;
	unsigned int base_n = 0, ext_n = 0;
	unsigned char tmp[11];

	if (len == 0 || len > 12)
		return 0;
	for (i = 0; i < len; i++) {
		if (name[i] == '.') {
			if (dot != len)
				return 0;
			dot = i;
		}
	}
	if (dot == 0 || dot == len - 1)
		return 0;
	*upper_only = 1;
	for (i = 0; i < 11; i++)
		tmp[i] = ' ';
	for (i = 0; i < (dot < len ? dot : len); i++) {
		unsigned char c = (unsigned char)name[i];

		if (c >= 'a' && c <= 'z') {
			c = (unsigned char)(c - 32);
			*upper_only = 0;
		}
		if (!short_char_ok(c) || base_n >= 8)
			return 0;
		tmp[base_n++] = c;
	}
	if (dot < len) {
		for (i = dot + 1; i < len; i++) {
			unsigned char c = (unsigned char)name[i];

			if (c >= 'a' && c <= 'z') {
				c = (unsigned char)(c - 32);
				*upper_only = 0;
			}
			if (!short_char_ok(c) || ext_n >= 3)
				return 0;
			tmp[8 + ext_n++] = c;
		}
	}
	if (!base_n)
		return 0;
	for (i = 0; i < 11; i++)
		out[i] = tmp[i];
	return 1;
}

static unsigned char short_alias_char(unsigned char c)
{
	if (c >= 'a' && c <= 'z')
		c = (unsigned char)(c - 32);
	return short_char_ok(c) ? c : (unsigned char)'_';
}

/* Build the base and extension fragments for a ~N short alias. */
static void short_alias_parts(const char *name, unsigned char base[8],
			      unsigned int *blen, unsigned char ext[3])
{
	unsigned int len = fat_strlen(name), i;
	unsigned int lastdot = len, end;
	int use_ext = 0;

	for (i = 0; i < 3; i++)
		ext[i] = ' ';
	for (i = 0; i < len; i++)
		if (name[i] == '.')
			lastdot = i;
	if (lastdot > 0 && lastdot + 1 < len) {
		unsigned int elen = len - lastdot - 1;

		if (elen >= 1 && elen <= 3) {
			int ok = 1;

			for (i = 0; i < elen; i++) {
				unsigned char c = (unsigned char)name[lastdot + 1 + i];

				if (c >= 'a' && c <= 'z')
					c = (unsigned char)(c - 32);
				if (!short_char_ok(c)) {
					ok = 0;
					break;
				}
			}
			if (ok) {
				for (i = 0; i < elen; i++) {
					unsigned char c = (unsigned char)name[lastdot + 1 + i];

					if (c >= 'a' && c <= 'z')
						c = (unsigned char)(c - 32);
					ext[i] = c;
				}
				use_ext = 1;
			}
		}
	}
	end = use_ext ? lastdot : len;
	*blen = 0;
	for (i = 0; i < end && *blen < 6; i++) {
		unsigned char c = (unsigned char)name[i];

		if (c == '.' || c == ' ')
			continue;
		base[(*blen)++] = short_alias_char(c);
	}
	if (*blen == 0)
		base[(*blen)++] = '_';
}

static unsigned char lfn_checksum(const unsigned char short11[11])
{
	unsigned int sum = 0, i;

	for (i = 0; i < 11; i++)
		sum = (((sum & 1) ? 0x80 : 0) + (sum >> 1) + short11[i]) & 0xFF;
	return (unsigned char)sum;
}

/* ---- directory iteration + LFN accumulation ---- */

struct lfn_state {
	int active;
	int complete;
	unsigned int total;
	unsigned int next;
	unsigned char checksum;
	struct fat_slot slots[FAT_LFN_SLOTS];
	unsigned short units[FAT_LFN_SLOTS * 13];
};

static void lfn_reset(struct lfn_state *l)
{
	l->active = 0;
	l->complete = 0;
	l->total = 0;
	l->next = 0;
	l->checksum = 0;
}

static int dir_is_lfn(const unsigned char *e)
{
	return (e[11] & 0x3F) == 0x0F && e[12] == 0;
}

/* 1 when `dir_cluster` is the fixed FAT12/16 root directory. */
static int dir_is_fixed_root(fat_fs_t *fs, unsigned int dir_cluster)
{
	return dir_cluster == 0 && fs->type != FAT32;
}

static int dir_walk(fat_fs_t *fs, unsigned int dir_cluster,
		    int (*cb)(unsigned int lba, unsigned int offset, void *ctx),
		    void *ctx)
{
	if (dir_is_fixed_root(fs, dir_cluster)) {
		unsigned int sec;

		for (sec = 0; sec < fs->root_dir_sectors; sec++) {
			unsigned int off;

			if (fat_read_sector(fs, fs->root_start + sec) != 0)
				return -2;
			for (off = 0; off < SECTOR_SIZE; off += ROOT_ENTRY_SIZE)
				if (cb(fs->root_start + sec, off, ctx))
					return 0;
		}
	} else {
		unsigned int cluster = dir_cluster;
		unsigned int guard = 0;

		while (cluster >= 2 && cluster < fs->max_cluster &&
		       !fat_is_eoc(fs, cluster)) {
			unsigned int base = fs->data_start +
					    (cluster - 2) * fs->sectors_per_cluster;
			unsigned int i;

			for (i = 0; i < fs->sectors_per_cluster; i++) {
				unsigned int off;

				if (fat_read_sector(fs, base + i) != 0)
					return -2;
				for (off = 0; off < SECTOR_SIZE;
				     off += ROOT_ENTRY_SIZE)
					if (cb(base + i, off, ctx))
						return 0;
			}
			if (fat_entry_get(fs, cluster, &cluster) != 0)
				return -2;
			if (++guard > 0x100000u)
				return -2;
		}
	}
	return 0;
}

static const unsigned char lfn_pos[13] = {
	1, 3, 5, 7, 9, 14, 16, 18, 20, 22, 24, 28, 30
};

static void lfn_feed(struct lfn_state *l, const unsigned char *e,
		     unsigned int lba, unsigned int offset)
{
	unsigned int seq = e[0] & 0x1F;
	int last = (e[0] & 0x40) != 0;
	unsigned int i;

	if (seq < 1 || seq > FAT_LFN_SLOTS) {
		lfn_reset(l);
		return;
	}
	if (last) {
		lfn_reset(l);
		l->total = seq;
		l->next = seq - 1;
		l->checksum = e[13];
		l->active = 1;
	} else if (!l->active || seq != l->next || e[13] != l->checksum) {
		lfn_reset(l);
		return;
	}
	for (i = 0; i < 13; i++) {
		unsigned int at = (seq - 1) * 13 + i;
		l->units[at] = (unsigned short)(rd16le(e + lfn_pos[i]));
	}
	l->slots[seq - 1].lba = lba;
	l->slots[seq - 1].offset = offset;
	if (seq == 1) {
		l->complete = 1;
		l->active = 0;
		l->next = 0;
	} else {
		l->next = seq - 1;
	}
}

static unsigned int lfn_units_len(const struct lfn_state *l)
{
	unsigned int max = l->total * 13, n = 0;

	if (max > FAT_NAME_MAX)
		max = FAT_NAME_MAX;
	while (n < max) {
		unsigned short c = l->units[n];

		if (!c || c == 0xFFFF)
			break;
		n++;
	}
	return n;
}

static unsigned int dir_entry_cluster(fat_fs_t *fs, const unsigned char *e)
{
	unsigned int c = (unsigned int)e[26] | ((unsigned int)e[27] << 8);

	if (fs->type == FAT32)
		c |= ((unsigned int)e[20] << 16) | ((unsigned int)e[21] << 24);
	return c;
}

struct fat_entry {
	unsigned int cluster;
	unsigned int size;
	unsigned char attr;
	unsigned char short_name[11];
	int has_lfn;
	unsigned int nslots;
	struct fat_slot slots[FAT_MAX_SLOTS];
};

struct lookup_ctx {
	fat_fs_t *fs;
	unsigned short want[FAT_NAME_MAX + 1];
	unsigned int want_len;
	struct lfn_state lfn;
	struct fat_entry entry;
	int found;
};

static int lookup_cb(unsigned int lba, unsigned int offset, void *vctx)
{
	struct lookup_ctx *c = vctx;
	unsigned char *e = sector_buf + offset;
	int match = 0, has_lfn = 0, lfn_valid = 0;
	unsigned int lfn_n = 0;

	if (e[0] == 0x00)
		return 1;  /* end of directory */
	if (e[0] == 0xE5) {
		lfn_reset(&c->lfn);
		return 0;
	}
	if (dir_is_lfn(e)) {
		lfn_feed(&c->lfn, e, lba, offset);
		return 0;
	}
	if (e[11] & 0x08) {
		lfn_reset(&c->lfn);
		return 0;  /* volume label */
	}
	if (c->lfn.complete &&
	    c->lfn.checksum == lfn_checksum(e)) {
		lfn_n = lfn_units_len(&c->lfn);
		if (lfn_n) {
			lfn_valid = 1;
			if (units_eq_ci(c->want, c->want_len, c->lfn.units,
					lfn_n)) {
				match = 1;
				has_lfn = 1;
			}
		}
	}
	if (!match) {
		char sdisp[13];
		unsigned short su[16];
		unsigned int sn = 0;

		short_name_display(e, sdisp, sizeof(sdisp));
		if (name_to_utf16(sdisp, su, &sn) == 0 &&
		    units_eq_ci(c->want, c->want_len, su, sn))
			match = 1;
	}
	if (match) {
		struct fat_entry *en = &c->entry;

		en->cluster = dir_entry_cluster(c->fs, e);
		en->size = rd32le(e + 28);
		en->attr = e[11];
		for (unsigned int i = 0; i < 11; i++)
			en->short_name[i] = e[i];
		en->has_lfn = has_lfn;
		if (lfn_valid) {
			unsigned int t = c->lfn.total, i;

			en->nslots = t + 1;
			for (i = 0; i < t; i++)
				en->slots[i] = c->lfn.slots[t - 1 - i];
			en->slots[t].lba = lba;
			en->slots[t].offset = offset;
		} else {
			en->nslots = 1;
			en->slots[0].lba = lba;
			en->slots[0].offset = offset;
		}
		c->found = 1;
		lfn_reset(&c->lfn);
		return 1;
	}
	lfn_reset(&c->lfn);
	return 0;
}

static int fat_lookup(fat_fs_t *fs, unsigned int dir_cluster, const char *name,
		      struct fat_entry *out)
{
	struct lookup_ctx c;
	int r;

	if (!fs || !fs->mounted || !name)
		return -1;
	c.fs = fs;
	c.found = 0;
	lfn_reset(&c.lfn);
	if (name_to_utf16(name, c.want, &c.want_len) != 0 ||
	    c.want_len == 0)
		return -1;
	r = dir_walk(fs, dir_cluster, lookup_cb, &c);
	if (r == -2)
		return -2;
	if (!c.found)
		return -1;
	if (out)
		*out = c.entry;
	return 0;
}

/* 1/0 whether an 11-byte short name exists in the directory; -2 on I/O. */
struct short_scan_ctx {
	const unsigned char *name;
	unsigned int skip_lba, skip_off;
	int used;
};

static int short_scan_cb(unsigned int lba, unsigned int offset, void *vctx)
{
	struct short_scan_ctx *c = vctx;
	unsigned char *e = sector_buf + offset;
	unsigned int i;

	if (e[0] == 0x00)
		return 1;
	if (e[0] == 0xE5)
		return 0;
	if (dir_is_lfn(e) || (e[11] & 0x08))
		return 0;
	if (lba == c->skip_lba && offset == c->skip_off)
		return 0;
	for (i = 0; i < 11; i++) {
		unsigned char a = e[i];

		if (a >= 'a' && a <= 'z')
			a = (unsigned char)(a - 32);
		if (a != c->name[i])
			break;
	}
	if (i == 11) {
		c->used = 1;
		return 1;
	}
	return 0;
}

static int short_in_use(fat_fs_t *fs, unsigned int dir_cluster,
			const unsigned char name[11], unsigned int skip_lba,
			unsigned int skip_off)
{
	struct short_scan_ctx c;
	int r;

	c.name = name;
	c.skip_lba = skip_lba;
	c.skip_off = skip_off;
	c.used = 0;
	r = dir_walk(fs, dir_cluster, short_scan_cb, &c);
	if (r == -2)
		return -2;
	return c.used;
}

struct fat_plan {
	unsigned char short_name[11];
	unsigned short units[FAT_NAME_MAX + 1];
	unsigned int units_len;
	unsigned int lfn_count;
};

static int fat_plan_prepare(fat_fs_t *fs, unsigned int dir_cluster,
			    const char *name, unsigned int skip_lba,
			    unsigned int skip_off, struct fat_plan *plan)
{
	unsigned char exact[11];
	int upper_only = 0, used;

	if (!fat_name_valid(name))
		return -1;
	if (name_to_utf16(name, plan->units, &plan->units_len) != 0 ||
	    plan->units_len == 0)
		return -1;
	plan->lfn_count = (plan->units_len + 12) / 13;
	if (make_short_exact(name, exact, &upper_only)) {
		used = short_in_use(fs, dir_cluster, exact, skip_lba, skip_off);
		if (used == -2)
			return -2;
		if (!used) {
			for (unsigned int i = 0; i < 11; i++)
				plan->short_name[i] = exact[i];
			if (upper_only)
				plan->lfn_count = 0;
			return 0;
		}
		if (upper_only)
			return -1;
	}
	{
		unsigned char base[8], ext[3], cand[11];
		unsigned int blen = 0, num;

		short_alias_parts(name, base, &blen, ext);
		for (num = 1; num <= 999999u; num++) {
			char digits[8], tmp[8];
			unsigned int dn = 0, v = num, keep, i;

			while (v) {
				tmp[dn++] = (char)('0' + v % 10);
				v /= 10;
			}
			for (i = 0; i < dn; i++)
				digits[i] = tmp[dn - 1 - i];
			keep = blen;
			if (keep + 1 + dn > 8)
				keep = 8 - 1 - dn;
			for (i = 0; i < 11; i++)
				cand[i] = ' ';
			for (i = 0; i < keep; i++)
				cand[i] = base[i];
			cand[keep] = '~';
			for (i = 0; i < dn; i++)
				cand[keep + 1 + i] = (unsigned char)digits[i];
			for (i = 0; i < 3; i++)
				cand[8 + i] = ext[i];
			used = short_in_use(fs, dir_cluster, cand,
					    skip_lba, skip_off);
			if (used == -2)
				return -2;
			if (!used) {
				for (i = 0; i < 11; i++)
					plan->short_name[i] = cand[i];
				plan->lfn_count =
					(plan->units_len + 12) / 13;
				return 0;
			}
		}
	}
	return -1;
}

struct list_ctx {
	fat_root_callback_t callback;
	struct lfn_state lfn;
};

static int list_cb(unsigned int lba, unsigned int offset, void *vctx)
{
	struct list_ctx *c = vctx;
	unsigned char *e = sector_buf + offset;
	char name_buf[FAT_NAME_MAX + 1];
	int is_lfn = 0;

	(void)lba;
	if (e[0] == 0x00)
		return 1;  /* end of directory */
	if (e[0] == 0xE5) {
		lfn_reset(&c->lfn);
		return 0;
	}
	if (dir_is_lfn(e)) {
		lfn_feed(&c->lfn, e, lba, offset);
		return 0;
	}
	if (e[11] & 0x08) {
		lfn_reset(&c->lfn);
		return 0;  /* volume label */
	}
	if (c->lfn.complete && c->lfn.checksum == lfn_checksum(e)) {
		unsigned int n = lfn_units_len(&c->lfn);

		if (n && utf16_to_utf8(c->lfn.units, n, name_buf,
				       sizeof(name_buf)) > 0)
			is_lfn = 1;
	}
	if (!is_lfn) {
		/* Short-only entries keep the raw space-padded 11-byte form;
		 * the VFS marks them raw_83 so the UI renders NAME.EXT. */
		for (unsigned int i = 0; i < 11; i++)
			name_buf[i] = (char)e[i];
		name_buf[11] = '\0';
	}
	c->callback(name_buf, (e[11] & 0x10) ? 1 : 0, rd32le(e + 28),
		    is_lfn);
	lfn_reset(&c->lfn);
	return 0;
}

/* ---- public directory / read API ---- */

int fat_list_dir(fat_fs_t *fs, unsigned int dir_cluster, fat_root_callback_t callback)
{
	struct list_ctx c;
	int r;

	if (!fs || !fs->mounted || !callback)
		return -1;
	c.callback = callback;
	lfn_reset(&c.lfn);
	r = dir_walk(fs, dir_cluster, list_cb, &c);
	return (r == -2) ? -2 : 0;
}

int fat_read_file_in(fat_fs_t *fs, unsigned int dir_cluster, const char *name,
		     void *buf, unsigned int max_len)
{
	struct fat_entry en;
	unsigned int cluster, size, copied = 0;
	unsigned char *dst = buf;
	int r;

	if (!fs || !fs->mounted || !buf || !name)
		return -1;

	r = fat_lookup(fs, dir_cluster, name, &en);
	if (r == -2)
		return -2;
	if (r != 0 || (en.attr & 0x10))
		return -1;
	cluster = en.cluster;
	size = en.size;

	if (size > max_len)
		size = max_len;

	while (cluster >= 2 && !fat_is_eoc(fs, cluster) && copied < size) {
		unsigned int sector = fs->data_start + (cluster - 2) * fs->sectors_per_cluster;
		unsigned int chunk = fs->sectors_per_cluster * SECTOR_SIZE;
		unsigned int full, rem;

		if (chunk > size - copied)
			chunk = size - copied;
		full = chunk / SECTOR_SIZE;
		rem = chunk % SECTOR_SIZE;
		if (full && fat_read_data(fs, sector, dst + copied, full) != 0)
			return -2;
		copied += full * SECTOR_SIZE;
		sector += full;
		if (rem) {
			unsigned char sec[SECTOR_SIZE];
			unsigned int i;

			if (fat_read_data(fs, sector, sec, 1) != 0)
				return -2;
			for (i = 0; i < rem; i++)
				dst[copied + i] = sec[i];
			copied += rem;
		}
		if (copied >= size)
			break;
		if (fat_entry_get(fs, cluster, &cluster) != 0)
			return -2;
	}
	return (int)copied;
}

/* Read `n` bytes starting `boff` bytes into the cluster at `lba` into dst.
 * Whole sectors go straight into the destination; a partial first/last
 * sector is staged in a one-sector buffer, so no cluster-sized scratch is
 * needed on the kernel stack. */
static int fat_read_span(fat_fs_t *fs, unsigned int lba, unsigned int boff,
			 unsigned char *dst, unsigned int n)
{
	unsigned char sec[SECTOR_SIZE];
	unsigned int i;

	lba += fs->part_lba;
	/* A sector-aligned offset inside the cluster still skips whole
	 * sectors; only the sub-sector remainder takes the staging path
	 * below. */
	lba += boff / SECTOR_SIZE;
	boff %= SECTOR_SIZE;
	if (boff) {
		unsigned int skip = boff;
		unsigned int take = SECTOR_SIZE - skip;

		if (take > n)
			take = n;
		if (blk_read(fs->dev, lba, sec, 1) != 0)
			return -2;
		for (i = 0; i < take; i++)
			dst[i] = sec[skip + i];
		dst += take;
		n -= take;
		lba++;
	}
	if (n >= SECTOR_SIZE) {
		unsigned int sectors = n / SECTOR_SIZE;

		if (blk_read(fs->dev, lba, dst, sectors) != 0)
			return -2;
		dst += sectors * SECTOR_SIZE;
		n -= sectors * SECTOR_SIZE;
		lba += sectors;
	}
	if (n) {
		if (blk_read(fs->dev, lba, sec, 1) != 0)
			return -2;
		for (i = 0; i < n; i++)
			dst[i] = sec[i];
	}
	return 0;
}

int fat_open_in(fat_fs_t *fs, unsigned int dir_cluster, const char *name,
		unsigned int *first, unsigned int *size, int *is_dir)
{
	struct fat_entry en;
	int r;

	if (!fs || !fs->mounted || !name)
		return -1;
	r = fat_lookup(fs, dir_cluster, name, &en);
	if (r == -2)
		return -2;
	if (r != 0)
		return -1;
	if (first)
		*first = en.cluster;
	if (size)
		*size = en.size;
	if (is_dir)
		*is_dir = (en.attr & 0x10) ? 1 : 0;
	return 0;
}

int fat_read_at(fat_fs_t *fs, unsigned int first, unsigned int size,
		unsigned int *cur, unsigned int *cur_off,
		unsigned int off, void *buf, unsigned int len)
{
	unsigned int csize, cluster, coff, done = 0;
	unsigned char *dst = buf;

	if (!fs || !fs->mounted || !buf || !cur || !cur_off)
		return -2;
	if (off >= size || !len)
		return 0;
	if (len > size - off)
		len = size - off;
	csize = fs->sectors_per_cluster * SECTOR_SIZE;
	if (!csize)
		return -2;

	/* Pick the cluster cursor: restart from the first cluster when the
	 * handle has none or the request went backwards, otherwise walk
	 * forward from where the last read stopped. */
	cluster = *cur;
	coff = *cur_off;
	if (cluster < 2 || coff > off) {
		cluster = first;
		coff = 0;
	}
	while (coff + csize <= off) {
		unsigned int next;

		if (cluster < 2 || fat_is_eoc(fs, cluster) ||
		    fat_entry_get(fs, cluster, &next) != 0)
			return -2;
		cluster = next;
		coff += csize;
	}

	while (done < len) {
		unsigned int boff, n, lba, next, last;

		if (cluster < 2 || fat_is_eoc(fs, cluster))
			break;          /* a shorter chain than the size says */
		boff = off - coff;
		n = csize - boff;
		if (n > len - done)
			n = len - done;
		lba = fs->data_start + (cluster - 2) * fs->sectors_per_cluster;
		/* Coalesce a contiguous run of whole clusters into one disk
		 * command instead of issuing a read per cluster. */
		last = cluster;
		if (boff == 0 && n == csize) {
			while (done + n + csize <= len) {
				if (fat_entry_get(fs, last, &next) != 0)
					return -2;
				if (next != last + 1)
					break;
				last = next;
				n += csize;
			}
		}
		if (fat_read_span(fs, lba, boff, dst + done, n) != 0)
			return -2;
		done += n;
		off += n;
		if (n >= csize)
			coff += n - csize;
		/* The cursor points at the cluster the next chunk continues
		 * in; a read that ends mid-cluster keeps this one. */
		*cur = last;
		*cur_off = coff;
		if (done >= len)
			break;
		if (fat_entry_get(fs, last, &next) != 0)
			return -2;
		cluster = next;
		coff += csize;
		*cur = cluster;
		*cur_off = coff;
	}
	return (int)done;
}

/* ---- write support ---- */

static int fat_find_free_cluster(fat_fs_t *fs)
{
	unsigned int c, start;

	/* Scan forward from the last allocation (wrapping once).  Without the
	 * hint a FAT32 root scan would re-read the whole FAT every time. */
	start = fs->next_free;
	if (start < 2 || start >= fs->max_cluster)
		start = 2;

	for (c = start; c < fs->max_cluster; c++) {
		unsigned int val;
		if (fat_entry_get(fs, c, &val) != 0)
			return -2;
		if (val == 0x000) {
			fs->next_free = c + 1;
			return (int)c;
		}
	}
	for (c = 2; c < start; c++) {
		unsigned int val;
		if (fat_entry_get(fs, c, &val) != 0)
			return -2;
		if (val == 0x000) {
			fs->next_free = c + 1;
			return (int)c;
		}
	}
	return -1;
}

static int fat_free_chain(fat_fs_t *fs, unsigned int cluster)
{
	while (cluster >= 2 && cluster < fs->max_cluster) {
		unsigned int next;
		if (fat_entry_get(fs, cluster, &next) != 0)
			return -2;
		if (fat_entry_set(fs, cluster, 0x000) != 0)
			return -2;
		if (cluster < fs->next_free)
			fs->next_free = cluster;
		if (next < 2 || fat_is_eoc(fs, next))
			break;
		cluster = next;
	}
	return 0;
}

struct run_ctx {
	unsigned int need;
	unsigned int count;
	struct fat_slot run[FAT_MAX_SLOTS];
	int found;
};

static int run_cb(unsigned int lba, unsigned int offset, void *vctx)
{
	struct run_ctx *r = vctx;
	unsigned char *e = sector_buf + offset;

	if (e[0] == 0x00 || e[0] == 0xE5) {
		if (r->count < r->need) {
			r->run[r->count].lba = lba;
			r->run[r->count].offset = offset;
		}
		r->count++;
		if (r->count >= r->need) {
			r->found = 1;
			return 1;
		}
	} else {
		r->count = 0;
	}
	return 0;
}

static int dir_last_cluster(fat_fs_t *fs, unsigned int dir_cluster,
			    unsigned int *last)
{
	unsigned int c = dir_cluster, guard = 0;

	while (1) {
		unsigned int next;

		if (c < 2 || c >= fs->max_cluster)
			return -2;
		if (fat_entry_get(fs, c, &next) != 0)
			return -2;
		if (fat_is_eoc(fs, next)) {
			*last = c;
			return 0;
		}
		if (next < 2 || next >= fs->max_cluster ||
		    ++guard > 0x100000u)
			return -2;
		c = next;
	}
}

static int dir_zero_cluster(fat_fs_t *fs, unsigned int cluster)
{
	unsigned int base = fs->data_start +
			    (cluster - 2) * fs->sectors_per_cluster;
	unsigned int i;

	for (i = 0; i < SECTOR_SIZE; i++)
		sector_buf[i] = 0;
	for (i = 0; i < fs->sectors_per_cluster; i++)
		if (fat_write_sector(fs, base + i) != 0)
			return -2;
	return 0;
}

/* When appending a directory cluster, turn the old last cluster's 0x00 end
 * markers into deleted entries so directory walks continue into the new
 * cluster instead of stopping at the old marker. */
static int dir_clear_end_markers(fat_fs_t *fs, unsigned int cluster)
{
	unsigned int base = fs->data_start +
			    (cluster - 2) * fs->sectors_per_cluster;
	unsigned int s, off;

	for (s = 0; s < fs->sectors_per_cluster; s++) {
		int changed = 0;

		if (fat_read_sector(fs, base + s) != 0)
			return -2;
		for (off = 0; off < SECTOR_SIZE; off += ROOT_ENTRY_SIZE) {
			if (sector_buf[off] == 0x00) {
				sector_buf[off] = 0xE5;
				changed = 1;
			}
		}
		if (changed && fat_write_sector(fs, base + s) != 0)
			return -2;
	}
	return 0;
}

/* Find `need` contiguous free directory slots, growing a cluster chain for
 * FAT32/subdirectories when the existing directory has no room. */
static int dir_alloc_slots(fat_fs_t *fs, unsigned int dir_cluster,
			   unsigned int need, struct fat_slot *out)
{
	struct run_ctx rc;
	unsigned int i;
	int r;

	if (need == 0 || need > FAT_MAX_SLOTS)
		return -1;
	rc.need = need;
	rc.count = 0;
	rc.found = 0;
	r = dir_walk(fs, dir_cluster, run_cb, &rc);
	if (r == -2)
		return -2;
	if (rc.found) {
		for (i = 0; i < need; i++)
			out[i] = rc.run[i];
		return 0;
	}
	if (dir_is_fixed_root(fs, dir_cluster))
		return -1;

	{
		unsigned int last, spc_slots = fs->sectors_per_cluster *
					      (SECTOR_SIZE / ROOT_ENTRY_SIZE);
		unsigned int nclusters = (need + spc_slots - 1) / spc_slots;
		unsigned int first = 0, prev = 0, k, n = 0, c, next;

		if (dir_last_cluster(fs, dir_cluster, &last) != 0)
			return -2;
		for (k = 0; k < nclusters; k++) {
			int c0 = fat_find_free_cluster(fs);
			unsigned int cl;

			if (c0 == -2) {
				if (first)
					fat_free_chain(fs, first);
				return -2;
			}
			if (c0 < 0) {
				if (first)
					fat_free_chain(fs, first);
				return -1;
			}
			cl = (unsigned int)c0;
			if (fat_entry_set(fs, cl, fat_eoc(fs)) != 0) {
				if (first)
					fat_free_chain(fs, first);
				return -2;
			}
			if (first == 0) {
				first = cl;
			} else if (fat_entry_set(fs, prev, cl) != 0) {
				fat_free_chain(fs, first);
				return -2;
			}
			if (dir_zero_cluster(fs, cl) != 0) {
				fat_free_chain(fs, first);
				return -2;
			}
			prev = cl;
		}
		if (dir_clear_end_markers(fs, last) != 0) {
			fat_free_chain(fs, first);
			return -2;
		}
		if (fat_entry_set(fs, last, first) != 0) {
			fat_free_chain(fs, first);
			return -2;
		}
		c = first;
		while (n < need) {
			unsigned int base = fs->data_start +
					    (c - 2) * fs->sectors_per_cluster;
			unsigned int s, off;

			for (s = 0; s < fs->sectors_per_cluster && n < need; s++) {
				for (off = 0; off < SECTOR_SIZE && n < need;
				     off += ROOT_ENTRY_SIZE) {
					out[n].lba = base + s;
					out[n].offset = off;
					n++;
				}
			}
			if (n < need) {
				if (fat_entry_get(fs, c, &next) != 0 ||
				    fat_is_eoc(fs, next))
					return -2;
				c = next;
			}
		}
	}
	return 0;
}

/* FAT directory-entry timestamps.  Leaving the fields zero makes a file read
 * as 1980-00-00 (an invalid month/day), so a created or rewritten entry gets
 * the wall clock: tenths, creation time/date, access date and write time/date.
 * FAT stores local time (that is how another OS shows the file), so the UTC
 * RTC is converted through the current zone.  A dead-battery RTC before 1980
 * is clamped to the FAT epoch. */
static void fat_timestamp(unsigned char *e)
{
	struct sys_local_time lt;
	const struct sys_datetime *dt;
	unsigned int date, time;

	tzconf_local_now(&lt);
	dt = &lt.dt;
	if (dt->year < 1980 || dt->year > 2107 ||
	    dt->month < 1 || dt->month > 12 ||
	    dt->day < 1 || dt->day > 31) {
		date = (1u << 5) | 1u;		/* 1980-01-01 */
		time = 0;
	} else {
		date = ((dt->year - 1980) << 9) | (dt->month << 5) | dt->day;
		time = (dt->hour << 11) | (dt->minute << 5) | (dt->second / 2);
	}
	e[13] = 0;				/* creation tenths */
	e[14] = (unsigned char)(time & 0xFF);
	e[15] = (unsigned char)(time >> 8);
	e[16] = (unsigned char)(date & 0xFF);
	e[17] = (unsigned char)(date >> 8);
	e[18] = (unsigned char)(date & 0xFF);	/* last access date */
	e[19] = (unsigned char)(date >> 8);
	/* 20..21 are the FAT32 high cluster word. */
	e[22] = (unsigned char)(time & 0xFF);
	e[23] = (unsigned char)(time >> 8);
	e[24] = (unsigned char)(date & 0xFF);
	e[25] = (unsigned char)(date >> 8);
}

static int fat_short_slot_write(fat_fs_t *fs, unsigned int lba,
				unsigned int offset,
				const unsigned char name[11], unsigned char attr,
				unsigned int cluster, unsigned int size)
{
	unsigned char *e;
	unsigned int i;

	if (fat_read_sector(fs, lba) != 0)
		return -2;
	e = sector_buf + offset;
	for (i = 0; i < 11; i++)
		e[i] = name[i];
	e[11] = attr;
	for (i = 12; i < 26; i++)
		e[i] = 0;
	fat_timestamp(e);
	e[26] = (unsigned char)(cluster & 0xFF);
	e[27] = (unsigned char)((cluster >> 8) & 0xFF);
	if (fs->type == FAT32) {   /* high 16 bits of the first cluster */
		e[20] = (unsigned char)((cluster >> 16) & 0xFF);
		e[21] = (unsigned char)((cluster >> 24) & 0xFF);
	}
	e[28] = (unsigned char)(size & 0xFF);
	e[29] = (unsigned char)((size >> 8) & 0xFF);
	e[30] = (unsigned char)((size >> 16) & 0xFF);
	e[31] = (unsigned char)((size >> 24) & 0xFF);
	return (fat_write_sector(fs, lba) != 0) ? -2 : 0;
}

static int fat_lfn_slot_write(fat_fs_t *fs, unsigned int lba,
			      unsigned int offset, unsigned int seq,
			      unsigned int total, unsigned char checksum,
			      const unsigned short *units,
			      unsigned int units_len)
{
	unsigned char *e;
	unsigned int i, k;

	if (fat_read_sector(fs, lba) != 0)
		return -2;
	e = sector_buf + offset;
	for (i = 0; i < 32; i++)
		e[i] = 0;
	e[0] = (unsigned char)(seq | (seq == total ? 0x40 : 0));
	e[11] = 0x0F;
	e[12] = 0;
	e[13] = checksum;
	for (k = 0; k < 13; k++) {
		unsigned int idx = (seq - 1) * 13 + k;
		unsigned short u;

		if (idx < units_len)
			u = units[idx];
		else if (idx == units_len)
			u = 0;
		else
			u = 0xFFFF;
		e[lfn_pos[k]] = (unsigned char)(u & 0xFF);
		e[lfn_pos[k] + 1] = (unsigned char)(u >> 8);
	}
	return (fat_write_sector(fs, lba) != 0) ? -2 : 0;
}

static int fat_mark_deleted(fat_fs_t *fs, unsigned int lba, unsigned int offset)
{
	if (fat_read_sector(fs, lba) != 0)
		return -2;
	sector_buf[offset] = 0xE5;
	return (fat_write_sector(fs, lba) != 0) ? -2 : 0;
}

static int fat_write_plan(fat_fs_t *fs, const struct fat_slot *slots,
			  const struct fat_plan *plan, unsigned char attr,
			  unsigned int cluster, unsigned int size)
{
	unsigned char csum = lfn_checksum(plan->short_name);
	unsigned int i;

	for (i = 0; i < plan->lfn_count; i++) {
		unsigned int seq = plan->lfn_count - i;

		if (fat_lfn_slot_write(fs, slots[i].lba, slots[i].offset,
				       seq, plan->lfn_count, csum,
				       plan->units, plan->units_len) != 0)
			return -2;
	}
	if (fat_short_slot_write(fs, slots[plan->lfn_count].lba,
				 slots[plan->lfn_count].offset,
				 plan->short_name, attr, cluster, size) != 0)
		return -2;
	return 0;
}

static void fat_kill_slots(fat_fs_t *fs, const struct fat_slot *slots,
			   unsigned int count)
{
	unsigned int i;

	for (i = 0; i < count; i++)
		(void)fat_mark_deleted(fs, slots[i].lba, slots[i].offset);
}

static int fat_mark_entry_deleted(fat_fs_t *fs, const struct fat_entry *en)
{
	unsigned int i;

	if (!en->nslots)
		return -2;
	if (fat_mark_deleted(fs, en->slots[en->nslots - 1].lba,
			     en->slots[en->nslots - 1].offset) != 0)
		return -2;
	for (i = 0; i + 1 < en->nslots; i++)
		if (fat_mark_deleted(fs, en->slots[i].lba,
				     en->slots[i].offset) != 0)
			return -2;
	return 0;
}

static int fat_write_chain(fat_fs_t *fs, const unsigned char *src,
			   unsigned int size, unsigned int *first_out)
{
	unsigned int first = 0, prev = 0, remaining = size;
	unsigned int cluster_size = fs->sectors_per_cluster * SECTOR_SIZE;

	while (remaining > 0) {
		int c = fat_find_free_cluster(fs);
		unsigned int cluster, chunk, lba2, full_secs, rem_bytes, j;

		if (c == -2) {
			if (first)
				fat_free_chain(fs, first);
			return -2;
		}
		if (c < 0) {
			if (first)
				fat_free_chain(fs, first);
			io_putstr("write: disk full\n");
			return -1;
		}
		cluster = (unsigned int)c;
		if (fat_entry_set(fs, cluster, fat_eoc(fs)) != 0) {
			if (first)
				fat_free_chain(fs, first);
			return -2;
		}
		if (first == 0)
			first = cluster;
		else if (fat_entry_set(fs, prev, cluster) != 0) {
			fat_free_chain(fs, first);
			return -2;
		}

		chunk = remaining < cluster_size ? remaining : cluster_size;
		lba2 = fs->data_start + (cluster - 2) * fs->sectors_per_cluster;
		full_secs = chunk / SECTOR_SIZE;
		rem_bytes = chunk % SECTOR_SIZE;
		if (full_secs > 0) {
			if (blk_write(fs->dev, fs->part_lba + lba2, src,
				      full_secs) != 0) {
				fat_free_chain(fs, first);
				return -2;
			}
			src += full_secs * SECTOR_SIZE;
			lba2 += full_secs;
		}
		if (rem_bytes > 0) {
			for (j = 0; j < rem_bytes; j++)
				sector_buf[j] = src[j];
			for (j = rem_bytes; j < SECTOR_SIZE; j++)
				sector_buf[j] = 0;
			if (blk_write(fs->dev, fs->part_lba + lba2,
				      sector_buf, 1) != 0) {
				fat_free_chain(fs, first);
				return -2;
			}
			src += rem_bytes;
		}
		remaining -= chunk;
		prev = cluster;
	}
	*first_out = first;
	return 0;
}

/* ---- fd API (open/read/write/truncate) ---- */

static void fat_h_copy_name(char *dst, const char *src)
{
	unsigned int i = 0;

	while (i < FAT_NAME_MAX && src[i]) {
		dst[i] = src[i];
		i++;
	}
	dst[i] = '\0';
}

static int fat_chain_meta(fat_fs_t *fs, unsigned int first,
			  unsigned int *count, unsigned int *last)
{
	unsigned int c = first, n = 0, guard = 0;

	if (c < 2) {
		*count = 0;
		if (last)
			*last = 0;
		return 0;
	}
	for (;;) {
		unsigned int next;

		if (c < 2 || c >= fs->max_cluster || ++guard > 0x100000u)
			return -2;
		n++;
		if (last)
			*last = c;
		if (fat_entry_get(fs, c, &next) != 0)
			return -2;
		if (fat_is_eoc(fs, next))
			break;
		c = next;
	}
	*count = n;
	return 0;
}

/* Free every cluster after the first `keep` clusters of the chain. */
static int fat_chain_trim(fat_fs_t *fs, unsigned int *first, unsigned int keep)
{
	unsigned int c = *first, next, i;
	int r;

	if (c < 2)
		return 0;
	if (!keep) {
		r = fat_free_chain(fs, c);
		*first = 0;
		return r;
	}
	for (i = 1; i < keep; i++) {
		if (fat_entry_get(fs, c, &next) != 0)
			return -2;
		if (fat_is_eoc(fs, next)) {
			/* The chain is already shorter than requested. */
			return 0;
		}
		c = next;
	}
	if (fat_entry_get(fs, c, &next) != 0)
		return -2;
	if (!fat_is_eoc(fs, next)) {
		if (next >= 2) {
			r = fat_free_chain(fs, next);
			if (r != 0)
				return r;
		}
		if (fat_entry_set(fs, c, fat_eoc(fs)) != 0)
			return -2;
	}
	return 0;
}

/* Extend the chain to `need` clusters.  Returns 0 when all were allocated,
 * 1 when the disk filled up (some may have been allocated), -2 on I/O. */
static int fat_extend_chain(fat_fs_t *fs, unsigned int *first,
			    unsigned int *count_io, unsigned int *last_io,
			    unsigned int need)
{
	unsigned int count = *count_io, last = *last_io;

	while (count < need) {
		int c = fat_find_free_cluster(fs);
		unsigned int cl;

		if (c == -2)
			return -2;
		if (c < 0)
			return 1;
		cl = (unsigned int)c;
		if (fat_entry_set(fs, cl, fat_eoc(fs)) != 0)
			return -2;
		if (last) {
			if (fat_entry_set(fs, last, cl) != 0)
				return -2;
		} else {
			*first = cl;
		}
		last = cl;
		count++;
	}
	*count_io = count;
	*last_io = last;
	return 0;
}

/* Walk to the cluster containing file offset `off`. */
static int fat_cluster_at(fat_fs_t *fs, unsigned int first, unsigned int off,
			  unsigned int *cluster, unsigned int *coff,
			  unsigned int csize)
{
	unsigned int c = first, base = 0, guard = 0;

	while (base + csize <= off) {
		unsigned int next;

		if (c < 2 || c >= fs->max_cluster || ++guard > 0x100000u)
			return -2;
		if (fat_entry_get(fs, c, &next) != 0)
			return -2;
		if (fat_is_eoc(fs, next))
			return -2;
		c = next;
		base += csize;
	}
	*cluster = c;
	*coff = base;
	return 0;
}

static int fat_write_region(fat_fs_t *fs, unsigned int first,
			    unsigned int *cluster_io, unsigned int *coff_io,
			    unsigned int off, const unsigned char *src,
			    unsigned int len)
{
	unsigned int csize = fs->sectors_per_cluster * SECTOR_SIZE;
	unsigned int cluster = *cluster_io, coff = *coff_io, within;
	int r;

	if (!len)
		return 0;
	if (cluster < 2 || off < coff || off >= coff + csize) {
		if (cluster >= 2 && off >= coff + csize) {
			while (off >= coff + csize) {
				unsigned int next;

				if (fat_entry_get(fs, cluster, &next) != 0)
					return -2;
				if (fat_is_eoc(fs, next))
					return -2;
				cluster = next;
				coff += csize;
			}
		} else {
			r = fat_cluster_at(fs, first, off, &cluster, &coff,
					   csize);
			if (r != 0)
				return r;
		}
	}
	within = off - coff;
	while (len) {
		unsigned int lba2, sect_off, n, adv;

		if (cluster < 2 || cluster >= fs->max_cluster)
			return -2;
		lba2 = fs->data_start +
		       (cluster - 2) * fs->sectors_per_cluster +
		       within / SECTOR_SIZE;
		sect_off = within % SECTOR_SIZE;
		if (sect_off == 0) {
			unsigned int maxsec = (csize - within) / SECTOR_SIZE;
			unsigned int nsec = len / SECTOR_SIZE;

			if (nsec > maxsec)
				nsec = maxsec;
			if (nsec) {
				unsigned int bytes = nsec * SECTOR_SIZE;

				if (blk_write(fs->dev, fs->part_lba + lba2,
					      src, nsec) != 0)
					return -2;
				src += bytes;
				len -= bytes;
				within += bytes;
				goto next_cluster;
			}
		}
		n = SECTOR_SIZE - sect_off;
		if (n > len)
			n = len;
		if (fat_read_sector(fs, lba2) != 0)
			return -2;
		for (adv = 0; adv < n; adv++)
			sector_buf[sect_off + adv] = src[adv];
		if (fat_write_sector(fs, lba2) != 0)
			return -2;
		src += n;
		len -= n;
		within += n;
next_cluster:
		if (within >= csize && len) {
			unsigned int next;

			if (fat_entry_get(fs, cluster, &next) != 0)
				return -2;
			if (fat_is_eoc(fs, next))
				return -2;
			cluster = next;
			coff += csize;
			within -= csize;
		}
	}
	*cluster_io = cluster;
	*coff_io = coff;
	return 0;
}

static int fat_zero_region(fat_fs_t *fs, unsigned int first,
			   unsigned int off, unsigned int len)
{
	unsigned int csize = fs->sectors_per_cluster * SECTOR_SIZE;
	unsigned int cluster, coff, within;
	int r;

	if (!len)
		return 0;
	r = fat_cluster_at(fs, first, off, &cluster, &coff, csize);
	if (r != 0)
		return r;
	within = off - coff;
	while (len) {
		unsigned int lba2, sect_off, n, i;

		if (cluster < 2 || cluster >= fs->max_cluster)
			return -2;
		lba2 = fs->data_start +
		       (cluster - 2) * fs->sectors_per_cluster +
		       within / SECTOR_SIZE;
		sect_off = within % SECTOR_SIZE;
		n = SECTOR_SIZE - sect_off;
		if (n > len)
			n = len;
		if (fat_read_sector(fs, lba2) != 0)
			return -2;
		for (i = 0; i < n; i++)
			sector_buf[sect_off + i] = 0;
		if (fat_write_sector(fs, lba2) != 0)
			return -2;
		len -= n;
		within += n;
		if (within >= csize && len) {
			unsigned int next;

			if (fat_entry_get(fs, cluster, &next) != 0)
				return -2;
			if (fat_is_eoc(fs, next))
				return -2;
			cluster = next;
			coff += csize;
			within -= csize;
		}
	}
	return 0;
}

static void fat_handle_set_entry(struct fat_handle *h,
				 const struct fat_entry *en)
{
	struct fat_slot s = en->slots[en->nslots - 1];
	unsigned int i;

	h->entry_lba = s.lba;
	h->entry_off = s.offset;
	for (i = 0; i < 11; i++)
		h->short_name[i] = en->short_name[i];
	h->attr = en->attr;
	h->entry_valid = 1;
}

static int fat_slot_name_eq(const unsigned char *e,
			    const unsigned char *name)
{
	for (unsigned int i = 0; i < 11; i++)
		if (e[i] != name[i])
			return 0;
	return 1;
}

static int fat_handle_update_entry(fat_fs_t *fs, struct fat_handle *h,
				   unsigned int first, unsigned int size)
{
	struct fat_entry en;
	int r;

	if (!h->entry_valid) {
		r = fat_lookup(fs, h->dir, h->name, &en);
		if (r == -2)
			return -2;
		if (r != 0)
			return FAT_ESTALE;
		if (en.attr & 0x10)
			return FAT_EISDIR;
		fat_handle_set_entry(h, &en);
	}
	return fat_short_slot_write(fs, h->entry_lba, h->entry_off,
				    h->short_name, h->attr, first, size);
}

static int fat_create_empty(fat_fs_t *fs, unsigned int dir_cluster,
			    const char *name)
{
	struct fat_plan plan;
	struct fat_slot slots[FAT_MAX_SLOTS];
	unsigned int need;
	int r = fat_plan_prepare(fs, dir_cluster, name, FAT_NO_SLOT,
				 FAT_NO_SLOT, &plan);

	if (r == -2)
		return -2;
	if (r != 0)
		return -1;
	need = plan.lfn_count + 1;
	r = dir_alloc_slots(fs, dir_cluster, need, slots);
	if (r == -2)
		return -2;
	if (r != 0)
		return FAT_ENOSPC;
	r = fat_write_plan(fs, slots, &plan, 0x20, 0, 0);
	if (r != 0) {
		fat_kill_slots(fs, slots, need);
		return r;
	}
	return 0;
}

int fat_handle_refresh(fat_fs_t *fs, struct fat_handle *h)
{
	struct fat_entry en;
	int r;

	if (!fs || !fs->mounted || !h)
		return -1;
	if (h->entry_valid) {
		unsigned char *e;

		if (fat_read_meta(fs, h->entry_lba) != 0)
			return -2;
		e = sector_buf + h->entry_off;
		if (e[0] != 0x00 && e[0] != 0xE5 &&
		    fat_slot_name_eq(e, h->short_name)) {
			unsigned int attr = e[11];
			unsigned int cluster = dir_entry_cluster(fs, e);
			unsigned int size = rd32le(e + 28);

			h->attr = (unsigned char)attr;
			if (attr & 0x10) {
				h->is_dir = 1;
				h->size = 0;
				h->first = 0;
				h->cur = 0;
				h->cur_off = 0;
				h->w_valid = 0;
				return 0;
			}
			h->is_dir = 0;
			if (h->first != cluster) {
				h->first = cluster;
				h->cur = cluster;
				h->cur_off = 0;
				h->w_valid = 0;
			}
			h->size = size;
			if (h->cur < 2) {
				h->cur = h->first;
				h->cur_off = 0;
			}
			return 0;
		}
	}
	r = fat_lookup(fs, h->dir, h->name, &en);
	if (r == -2)
		return -2;
	if (r != 0)
		return FAT_ESTALE;
	fat_handle_set_entry(h, &en);
	if (en.attr & 0x10) {
		h->is_dir = 1;
		h->size = 0;
		h->first = 0;
		h->cur = 0;
		h->cur_off = 0;
		h->w_valid = 0;
		return 0;
	}
	h->is_dir = 0;
	if (h->first != en.cluster) {
		h->first = en.cluster;
		h->cur = en.cluster;
		h->cur_off = 0;
		h->w_valid = 0;
	}
	h->size = en.size;
	if (h->cur < 2) {
		h->cur = h->first;
		h->cur_off = 0;
	}
	return 0;
}

int fat_handle_open(fat_fs_t *fs, struct fat_handle *h,
		    unsigned int dir_cluster, const char *name,
		    unsigned int flags)
{
	struct fat_entry en;
	int r;

	if (!fs || !fs->mounted || !h || !name)
		return -1;
	{
		unsigned char *p = (unsigned char *)h;
		unsigned int i;

		for (i = 0; i < sizeof(*h); i++)
			p[i] = 0;
	}
	h->dir = dir_cluster;
	fat_h_copy_name(h->name, name);
	r = fat_lookup(fs, dir_cluster, name, &en);
	if (r == -2)
		return -2;
	if (r == 0) {
		fat_handle_set_entry(h, &en);
		if ((flags & SYS_O_CREAT) && (flags & SYS_O_EXCL))
			return FAT_EEXIST;
		if (en.attr & 0x10) {
			h->is_dir = 1;
			return 0;
		}
		h->first = en.cluster;
		h->size = en.size;
		h->cur = en.cluster;
		h->cur_off = 0;
		return 0;
	}
	if (!(flags & SYS_O_CREAT))
		return -1;
	r = fat_create_empty(fs, dir_cluster, name);
	if (r != 0)
		return r;
	r = fat_lookup(fs, dir_cluster, name, &en);
	if (r == -2)
		return -2;
	if (r != 0)
		return FAT_ESTALE;
	fat_handle_set_entry(h, &en);
	h->first = 0;
	h->size = 0;
	h->cur = 0;
	h->cur_off = 0;
	return 0;
}

int fat_handle_read(fat_fs_t *fs, struct fat_handle *h,
		    unsigned int off, void *buf, unsigned int len)
{
	int r = fat_handle_refresh(fs, h);

	if (r != 0)
		return r;
	if (h->is_dir)
		return FAT_EISDIR;
	if (off >= h->size || !len)
		return 0;
	r = fat_read_at(fs, h->first, h->size, &h->cur, &h->cur_off,
			off, buf, len);
	if (r == -2)
		return -2;
	return r;
}

int fat_handle_write(fat_fs_t *fs, struct fat_handle *h,
		     unsigned int off, const void *buf, unsigned int len)
{
	unsigned int csize, first, count, last, oldfirst, oldcount, oldsize;
	unsigned int cap, writable, new_size;
	unsigned long long cap64;
	int r;

	if (!len)
		return 0;
	r = fat_handle_refresh(fs, h);
	if (r != 0)
		return r;
	if (h->is_dir)
		return FAT_EISDIR;
	csize = fs->sectors_per_cluster * SECTOR_SIZE;
	oldfirst = h->first;
	oldsize = h->size;
	first = oldfirst;
	if (!h->w_valid || h->w_first != first || h->w_size != oldsize) {
		unsigned int last0 = 0;

		if (fat_chain_meta(fs, first, &count, &last0) != 0)
			return -2;
		last = last0;
		h->w_first = first;
		h->w_size = oldsize;
		h->w_count = count;
		h->w_last = last;
		h->w_valid = 1;
		if (first >= 2 && count > 0) {
			h->w_cur = last;
			h->w_cur_off = (count - 1u) * csize;
		} else {
			h->w_cur = 0;
			h->w_cur_off = 0;
		}
	} else {
		count = h->w_count;
		last = h->w_last;
	}
	oldcount = count;
	if (off > 0xFFFFFFFFu - len) {
		len = 0xFFFFFFFFu - off;
		if (!len)
			return -1;
	}
	{
		unsigned int end = off + len;
		unsigned int need = end / csize + (end % csize ? 1 : 0);

		if (need > count) {
			r = fat_extend_chain(fs, &first, &count, &last, need);
			if (r == -2) {
				(void)fat_chain_trim(fs, &first, oldcount);
				h->w_valid = 0;
				return -2;
			}
			if (first >= 2 && h->w_cur < 2) {
				h->w_cur = first;
				h->w_cur_off = 0;
			}
		}
	}
	cap64 = (unsigned long long)count * csize;
	cap = cap64 > 0xFFFFFFFFull ? 0xFFFFFFFFu : (unsigned int)cap64;
	if (off >= cap) {
		(void)fat_chain_trim(fs, &first, oldcount);
		h->w_valid = 0;
		return FAT_ENOSPC;
	}
	writable = len;
	if (writable > cap - off)
		writable = cap - off;
	if (off > oldsize) {
		r = fat_zero_region(fs, first, oldsize, off - oldsize);
		if (r != 0) {
			h->w_valid = 0;
			return r;
		}
	}
	r = fat_write_region(fs, first, &h->w_cur, &h->w_cur_off, off,
			     (const unsigned char *)buf, writable);
	if (r != 0) {
		h->w_valid = 0;
		return r;
	}
	new_size = oldsize;
	if (off + writable > new_size)
		new_size = off + writable;
	if (new_size != oldsize || first != oldfirst) {
		r = fat_handle_update_entry(fs, h, first, new_size);
		if (r != 0) {
			h->w_valid = 0;
			return r;
		}
	}
	h->first = first;
	h->size = new_size;
	h->cur = first;
	h->cur_off = 0;
	h->w_first = first;
	h->w_size = new_size;
	h->w_count = count;
	h->w_last = last;
	h->w_valid = 1;
	if (writable < len)
		return writable ? (int)writable : FAT_ENOSPC;
	return (int)writable;
}

int fat_handle_truncate(fat_fs_t *fs, struct fat_handle *h,
			unsigned int size)
{
	unsigned int csize, first, count, last, oldcount, oldsize;
	int r = fat_handle_refresh(fs, h);

	if (r != 0)
		return r;
	if (h->is_dir)
		return FAT_EISDIR;
	csize = fs->sectors_per_cluster * SECTOR_SIZE;
	first = h->first;
	oldsize = h->size;
	if (size == oldsize)
		return 0;
	if (fat_chain_meta(fs, first, &oldcount, &last) != 0)
		return -2;
	count = oldcount;
	if (size < oldsize) {
		unsigned int keep = size / csize + (size % csize ? 1 : 0);

		r = fat_chain_trim(fs, &first, keep);
		if (r != 0)
			return r;
	} else {
		unsigned int need = size / csize + (size % csize ? 1 : 0);
		unsigned long long cap64;

		if (need > count) {
			r = fat_extend_chain(fs, &first, &count, &last, need);
			if (r == -2) {
				(void)fat_chain_trim(fs, &first, oldcount);
				return -2;
			}
		}
		cap64 = (unsigned long long)count * csize;
		if (cap64 < size) {
			(void)fat_chain_trim(fs, &first, oldcount);
			return FAT_ENOSPC;
		}
		if (size > oldsize) {
			r = fat_zero_region(fs, first, oldsize, size - oldsize);
			if (r != 0)
				return r;
		}
	}
	r = fat_handle_update_entry(fs, h, first, size);
	if (r != 0)
		return r;
	h->first = first;
	h->size = size;
	h->cur = first;
	h->cur_off = 0;
	h->w_valid = 0;
	return 0;
}

int fat_write_file_in(fat_fs_t *fs, unsigned int dir_cluster, const char *name,
		      const void *buf, unsigned int size)
{
	struct fat_entry old;
	struct fat_plan plan;
	struct fat_slot slots[FAT_MAX_SLOTS];
	unsigned int first_cluster = 0;
	unsigned int need;
	int r;

	if (!fs || !fs->mounted || !name)
		return -1;

	r = fat_lookup(fs, dir_cluster, name, &old);
	if (r == -2)
		return -2;
	if (r == 0) {
		if (old.attr & 0x10) {
			io_putstr("write: is a directory\n");
			return -1;
		}
		r = fat_write_chain(fs, (const unsigned char *)buf, size,
				    &first_cluster);
		if (r != 0)
			return r;
		{
			struct fat_slot s = old.slots[old.nslots - 1];

			r = fat_short_slot_write(fs, s.lba, s.offset,
						 old.short_name, old.attr,
						 first_cluster, size);
		}
		if (r != 0) {
			if (first_cluster >= 2)
				fat_free_chain(fs, first_cluster);
			return r;
		}
		if (old.cluster >= 2)
			(void)fat_free_chain(fs, old.cluster);
		return 0;
	}

	r = fat_plan_prepare(fs, dir_cluster, name, FAT_NO_SLOT,
			     FAT_NO_SLOT, &plan);
	if (r == -2)
		return -2;
	if (r != 0)
		return -1;
	need = plan.lfn_count + 1;
	r = dir_alloc_slots(fs, dir_cluster, need, slots);
	if (r == -2)
		return -2;
	if (r != 0) {
		io_putstr("write: directory full\n");
		return -1;
	}
	r = fat_write_chain(fs, (const unsigned char *)buf, size,
			    &first_cluster);
	if (r != 0)
		return r;
	r = fat_write_plan(fs, slots, &plan, 0x20, first_cluster, size);
	if (r != 0) {
		fat_kill_slots(fs, slots, need);
		if (first_cluster >= 2)
			fat_free_chain(fs, first_cluster);
		return r;
	}
	return 0;
}

int fat_delete_file_in(fat_fs_t *fs, unsigned int dir_cluster, const char *name)
{
	struct fat_entry en;
	int r;

	if (!fs || !fs->mounted || !name)
		return -1;
	r = fat_lookup(fs, dir_cluster, name, &en);
	if (r == -2)
		return -2;
	if (r != 0)
		return -1;
	if (en.attr & 0x10)
		return -1;  /* it's a directory; use rmdir */
	r = fat_mark_entry_deleted(fs, &en);
	if (r != 0)
		return r;
	if (en.cluster >= 2)
		(void)fat_free_chain(fs, en.cluster);
	return 0;
}

static int dir_empty_cb(unsigned int lba, unsigned int offset, void *vctx)
{
	int *nonempty = vctx;
	unsigned char *e = sector_buf + offset;
	(void)lba;
	if (e[0] == 0x00 || e[0] == 0xE5)
		return 0;
	if (dir_is_lfn(e) || (e[11] & 0x08))
		return 0;
	if (e[0] == '.')
		return 0;  /* "." or ".." */
	*nonempty = 1;
	return 1;
}

int fat_mkdir(fat_fs_t *fs, unsigned int parent_cluster, const char *name)
{
	struct fat_entry en;
	struct fat_plan plan;
	struct fat_slot slots[FAT_MAX_SLOTS];
	unsigned int cluster, i, need;
	int r;

	if (!fs || !fs->mounted || !name)
		return -1;

	r = fat_lookup(fs, parent_cluster, name, &en);
	if (r == -2)
		return -2;
	if (r == 0) {
		io_putstr("mkdir: already exists\n");
		return -1;
	}

	r = fat_find_free_cluster(fs);
	if (r == -2)
		return -2;
	if (r < 0) {
		io_putstr("mkdir: disk full\n");
		return -1;
	}
	cluster = (unsigned int)r;
	if (fat_entry_set(fs, cluster, fat_eoc(fs)) != 0)
		return -2;
	if (dir_zero_cluster(fs, cluster) != 0) {
		(void)fat_free_chain(fs, cluster);
		return -2;
	}

	{
		unsigned int base = fs->data_start +
				    (cluster - 2) * fs->sectors_per_cluster;

		for (i = 0; i < SECTOR_SIZE; i++)
			sector_buf[i] = 0;
		sector_buf[0] = '.';
		for (i = 1; i < 11; i++)
			sector_buf[i] = ' ';
		sector_buf[11] = 0x10;
		sector_buf[26] = (unsigned char)(cluster & 0xFF);
		sector_buf[27] = (unsigned char)((cluster >> 8) & 0xFF);
		sector_buf[32] = '.';
		sector_buf[33] = '.';
		for (i = 34; i < 43; i++)
			sector_buf[i] = ' ';
		sector_buf[43] = 0x10;
		sector_buf[58] = (unsigned char)(parent_cluster & 0xFF);
		sector_buf[59] = (unsigned char)((parent_cluster >> 8) & 0xFF);
		if (fs->type == FAT32) {   /* high halves of "." and ".." */
			sector_buf[20] = (unsigned char)((cluster >> 16) & 0xFF);
			sector_buf[21] = (unsigned char)((cluster >> 24) & 0xFF);
			sector_buf[52] = (unsigned char)((parent_cluster >> 16) & 0xFF);
			sector_buf[53] = (unsigned char)((parent_cluster >> 24) & 0xFF);
		}
		fat_timestamp(&sector_buf[0]);    /* "." */
		fat_timestamp(&sector_buf[32]);   /* ".." */
		if (fat_write_sector(fs, base) != 0) {
			(void)fat_free_chain(fs, cluster);
			return -2;
		}
	}

	r = fat_plan_prepare(fs, parent_cluster, name, FAT_NO_SLOT,
			     FAT_NO_SLOT, &plan);
	if (r == -2) {
		(void)fat_free_chain(fs, cluster);
		return -2;
	}
	if (r != 0) {
		(void)fat_free_chain(fs, cluster);
		io_putstr("mkdir: bad name\n");
		return -1;
	}
	need = plan.lfn_count + 1;
	r = dir_alloc_slots(fs, parent_cluster, need, slots);
	if (r == -2) {
		(void)fat_free_chain(fs, cluster);
		return -2;
	}
	if (r != 0) {
		(void)fat_free_chain(fs, cluster);
		io_putstr("mkdir: directory full\n");
		return -1;
	}
	r = fat_write_plan(fs, slots, &plan, 0x10, cluster, 0);
	if (r != 0) {
		fat_kill_slots(fs, slots, need);
		(void)fat_free_chain(fs, cluster);
		return r;
	}
	return 0;
}

int fat_rmdir(fat_fs_t *fs, unsigned int parent_cluster, const char *name)
{
	struct fat_entry en;
	int r, nonempty = 0;

	if (!fs || !fs->mounted || !name)
		return -1;
	r = fat_lookup(fs, parent_cluster, name, &en);
	if (r == -2)
		return -2;
	if (r != 0)
		return -1;
	if (!(en.attr & 0x10)) {
		io_putstr("rmdir: not a directory\n");
		return -1;
	}
	if (dir_walk(fs, en.cluster, dir_empty_cb, &nonempty) == -2)
		return -2;
	if (nonempty) {
		io_putstr("rmdir: directory not empty\n");
		return -1;
	}
	r = fat_mark_entry_deleted(fs, &en);
	if (r != 0)
		return r;
	if (en.cluster >= 2)
		(void)fat_free_chain(fs, en.cluster);
	return 0;
}

/* Parent cluster of a subdirectory from its ".." entry (0 for the FAT12/16
 * root).  Returns 0, -1 when it is not a subdirectory, -2 on I/O error. */
static int dir_parent_cluster(fat_fs_t *fs, unsigned int cluster,
			      unsigned int *parent)
{
	unsigned int base, off;

	if (cluster < 2)
		return -1;
	base = fs->data_start + (cluster - 2) * fs->sectors_per_cluster;
	if (fat_read_sector(fs, base) != 0)
		return -2;
	for (off = 0; off + 32 <= SECTOR_SIZE; off += 32) {
		unsigned char *e = sector_buf + off;

		if (e[0] == 0x00)
			break;
		if (e[0] == 0xE5)
			continue;
		if (e[0] == '.' && e[1] == '.' && e[2] == ' ') {
			*parent = dir_entry_cluster(fs, e);
			return 0;
		}
	}
	return -1;
}

/* 1 when `dir` is `ancestor` or inside it; guards a directory move into its
 * own subtree. */
static int dir_inside(fat_fs_t *fs, unsigned int ancestor, unsigned int dir)
{
	unsigned int guard;

	for (guard = 0; guard < 64 && dir >= 2; guard++) {
		if (dir == ancestor)
			return 1;
		if (dir_parent_cluster(fs, dir, &dir) != 0)
			return 0;
	}
	return 0;
}

/* Point a moved directory's ".." at its new parent. */
static int dir_set_dotdot(fat_fs_t *fs, unsigned int dir, unsigned int parent)
{
	unsigned int base, off;

	if (dir < 2) {
		io_putstr("rename: bad directory\n");
		return -1;
	}
	base = fs->data_start + (dir - 2) * fs->sectors_per_cluster;
	if (fat_read_sector(fs, base) != 0)
		return -2;
	for (off = 0; off + 32 <= SECTOR_SIZE; off += 32) {
		unsigned char *e = sector_buf + off;

		if (e[0] == 0x00)
			break;
		if (e[0] == 0xE5)
			continue;
		if (e[0] != '.' || e[1] != '.' || e[2] != ' ')
			continue;
		e[26] = (unsigned char)(parent & 0xFF);
		e[27] = (unsigned char)((parent >> 8) & 0xFF);
		if (fs->type == FAT32) {
			e[20] = (unsigned char)((parent >> 16) & 0xFF);
			e[21] = (unsigned char)((parent >> 24) & 0xFF);
		}
		return (fat_write_sector(fs, base) != 0) ? -2 : 0;
	}
	io_putstr("rename: no .. entry\n");
	return -1;
}

int fat_rename(fat_fs_t *fs, const char *from, const char *to)
{
	char oname[FAT_NAME_MAX + 1], nname[FAT_NAME_MAX + 1];
	unsigned int odir, ndir, new_slots, i;
	unsigned int skip_lba = FAT_NO_SLOT, skip_off = FAT_NO_SLOT;
	struct fat_entry oldent, dest;
	struct fat_plan plan;
	struct fat_slot newslots[FAT_MAX_SLOTS];
	int r;

	if (!fs || !fs->mounted || !from || !to)
		return -1;
	r = fat_resolve_path(fs, from, &odir, oname);
	if (r != 0)
		return r;
	r = fat_resolve_path(fs, to, &ndir, nname);
	if (r != 0)
		return r;

	r = fat_lookup(fs, odir, oname, &oldent);
	if (r == -2)
		return -2;
	if (r != 0) {
		io_putstr("rename: source not found\n");
		return -1;
	}
	r = fat_lookup(fs, ndir, nname, &dest);
	if (r == -2)
		return -2;
	if (r == 0) {
		struct fat_slot os = oldent.slots[oldent.nslots - 1];
		struct fat_slot ds = dest.slots[dest.nslots - 1];

		if (odir == ndir && os.lba == ds.lba && os.offset == ds.offset)
			return 0;
		io_putstr("rename: destination exists\n");
		return -1;
	}

	/* Moving a directory into itself would make the tree cyclic. */
	if ((oldent.attr & 0x10) && dir_inside(fs, oldent.cluster, ndir)) {
		io_putstr("rename: into its own subtree\n");
		return -1;
	}

	if (odir == ndir) {
		skip_lba = oldent.slots[oldent.nslots - 1].lba;
		skip_off = oldent.slots[oldent.nslots - 1].offset;
	}
	r = fat_plan_prepare(fs, ndir, nname, skip_lba, skip_off, &plan);
	if (r != 0)
		return r;
	new_slots = plan.lfn_count + 1;

	if (odir == ndir) {
		if (new_slots <= oldent.nslots) {
			struct fat_slot useslots[FAT_MAX_SLOTS];

			for (i = 0; i < new_slots; i++)
				useslots[i] = oldent.slots[i];
			r = fat_write_plan(fs, useslots, &plan, oldent.attr,
					   oldent.cluster, oldent.size);
			if (r != 0)
				return r;
			for (i = new_slots; i < oldent.nslots; i++)
				if (fat_mark_deleted(fs, oldent.slots[i].lba,
						     oldent.slots[i].offset) != 0)
					return -2;
			return 0;
		}
		r = dir_alloc_slots(fs, ndir, new_slots, newslots);
		if (r == -2)
			return -2;
		if (r != 0) {
			io_putstr("rename: destination directory full\n");
			return -1;
		}
		r = fat_write_plan(fs, newslots, &plan, oldent.attr,
				   oldent.cluster, oldent.size);
		if (r != 0) {
			fat_kill_slots(fs, newslots, new_slots);
			return r;
		}
		if (fat_mark_entry_deleted(fs, &oldent) != 0) {
			fat_kill_slots(fs, newslots, new_slots);
			return -2;
		}
		return 0;
	}

	r = dir_alloc_slots(fs, ndir, new_slots, newslots);
	if (r == -2)
		return -2;
	if (r != 0) {
		io_putstr("rename: destination directory full\n");
		return -1;
	}
	r = fat_write_plan(fs, newslots, &plan, oldent.attr,
			   oldent.cluster, oldent.size);
	if (r != 0) {
		fat_kill_slots(fs, newslots, new_slots);
		return r;
	}
	if ((oldent.attr & 0x10) && dir_set_dotdot(fs, oldent.cluster, ndir) != 0) {
		fat_kill_slots(fs, newslots, new_slots);
		return -2;
	}
	if (fat_mark_entry_deleted(fs, &oldent) != 0) {
		fat_kill_slots(fs, newslots, new_slots);
		return -2;
	}
	return 0;
}

/* ---- path resolution ---- */

int fat_resolve_path(fat_fs_t *fs, const char *path, unsigned int *dir_cluster,
		     char name[FAT_NAME_MAX + 1])
{
	unsigned int dir = (fs->type == FAT32) ? fs->root_cluster : 0;
	const char *p = path;

	if (!fs || !fs->mounted || !path || !dir_cluster || !name)
		return -1;

	for (;;) {
		const char *start;
		unsigned int len;
		char comp[FAT_NAME_MAX + 1];

		while (*p == '/')
			p++;
		if (!*p)
			return -1;  /* empty path */

		start = p;
		len = 0;
		while (p[len] && p[len] != '/')
			len++;
		if (len == 0 || len > FAT_NAME_MAX)
			return -1;
		for (unsigned int i = 0; i < len; i++)
			comp[i] = start[i];
		comp[len] = '\0';

		if (p[len] == '/') {
			struct fat_entry en;
			int r = fat_lookup(fs, dir, comp, &en);

			if (r == -2)
				return -2;
			if (r != 0 || !(en.attr & 0x10))
				return -1;
			dir = en.cluster;
			p += len + 1;
		} else {
			for (unsigned int i = 0; i <= len; i++)
				name[i] = comp[i];
			*dir_cluster = dir;
			return 0;
		}
	}
}

int fat_resolve_dir(fat_fs_t *fs, const char *path, unsigned int *dir_cluster)
{
	unsigned int dir = (fs->type == FAT32) ? fs->root_cluster : 0;
	const char *p = path;

	if (!fs || !fs->mounted || !path || !dir_cluster)
		return -1;

	if (!*p) {
		*dir_cluster = dir;
		return 0;
	}

	for (;;) {
		const char *start;
		unsigned int len;
		char comp[FAT_NAME_MAX + 1];

		while (*p == '/')
			p++;
		if (!*p)
			break;  /* trailing slash */

		start = p;
		len = 0;
		while (p[len] && p[len] != '/')
			len++;
		if (len == 0 || len > FAT_NAME_MAX)
			return -1;
		for (unsigned int i = 0; i < len; i++)
			comp[i] = start[i];
		comp[len] = '\0';

		{
			struct fat_entry en;
			int r = fat_lookup(fs, dir, comp, &en);

			if (r == -2)
				return -2;
			if (r != 0 || !(en.attr & 0x10))
				return -1;
			dir = en.cluster;
		}
		if (!p[len])
			break;
		p += len + 1;
	}

	*dir_cluster = dir;
	return 0;
}

/* Stat a path: directory, then file.  See fat.h. */
int fat_stat(fat_fs_t *fs, const char *path, unsigned int *size, int *is_dir)
{
	unsigned int dir;
	char name[FAT_NAME_MAX + 1];
	struct fat_entry en;
	int r;

	if (fat_resolve_dir(fs, path, &dir) == 0) {
		if (size)
			*size = 0;
		if (is_dir)
			*is_dir = 1;
		return 0;
	}

	r = fat_resolve_path(fs, path, &dir, name);
	if (r == -2)
		return -2;
	if (r != 0)
		return -1;
	r = fat_lookup(fs, dir, name, &en);
	if (r == -2)
		return -2;
	if (r != 0)
		return -1;
	if (size)
		*size = en.size;
	if (is_dir)
		*is_dir = (en.attr & 0x10) ? 1 : 0;
	return 0;
}
