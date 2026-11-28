/* Minimal GPT reader (see gpt.h). */

#include "gpt.h"
#include "mm.h"

#define GPT_SIG_LBA     1
#define GPT_HEADER_MIN  92
#define GPT_ENTRY_MIN   128
#define GPT_ENTRIES_MAX 128

static unsigned char *gpt_buf_pages;

static unsigned int rd32(const unsigned char *p)
{
	return (unsigned int)p[0] | ((unsigned int)p[1] << 8) |
	       ((unsigned int)p[2] << 16) | ((unsigned int)p[3] << 24);
}

static unsigned long long rd64(const unsigned char *p)
{
	return (unsigned long long)rd32(p) |
	       ((unsigned long long)rd32(p + 4) << 32);
}

static int memzero16(const unsigned char *p)
{
	unsigned int i;

	for (i = 0; i < 16; i++)
		if (p[i])
			return 0;
	return 1;
}

int gpt_detect(const unsigned char *mbr)
{
	unsigned int i;

	if (mbr[510] != 0x55 || mbr[511] != 0xAA)
		return 0;
	for (i = 0; i < 4; i++)
		if (mbr[0x1BE + i * 16 + 4] == 0xEE)
			return 1;
	return 0;
}

int gpt_parse(blk_dev_t *d, mbr_part_t *parts, int max)
{
	unsigned char *buf;
	unsigned long long entry_lba, table_bytes;
	unsigned int entries, entry_size, header_size, chunk_entries;
	unsigned int i, n = 0;

	if (!d || !parts || max <= 0)
		return 0;
	if (!d->total_sectors || d->total_sectors < 3)
		return 0;
	if (!gpt_buf_pages) {
		gpt_buf_pages = (unsigned char *)mm_alloc_page();
		if (!gpt_buf_pages)
			return 0;
	}
	buf = gpt_buf_pages;
	if (blk_read(d, GPT_SIG_LBA, buf, 1) != 0)
		return 0;
	if (buf[0] != 'E' || buf[1] != 'F' || buf[2] != 'I' ||
	    buf[3] != ' ' || buf[4] != 'P' || buf[5] != 'A' ||
	    buf[6] != 'R' || buf[7] != 'T')
		return 0;
	header_size = rd32(buf + 12);
	if (header_size < GPT_HEADER_MIN || header_size > 512)
		return 0;
	entry_lba = rd64(buf + 72);
	entries = rd32(buf + 80);
	entry_size = rd32(buf + 84);
	if (!entries || entry_size < GPT_ENTRY_MIN || entry_size > PAGE_SIZE)
		return 0;
	if (entries > GPT_ENTRIES_MAX)
		entries = GPT_ENTRIES_MAX;
	table_bytes = (unsigned long long)entries * entry_size;
	if (entry_lba > 0xFFFFFFFFull ||
	    entry_lba + (table_bytes + 511) / 512 > d->total_sectors)
		return 0;

	chunk_entries = PAGE_SIZE / entry_size;
	if (!chunk_entries)
		return 0;
	for (i = 0; i < entries && n < (unsigned int)max; ) {
		unsigned int count = entries - i;
		unsigned int sectors, j;
		unsigned long long lba = entry_lba +
			(unsigned long long)i * entry_size / 512;

		if (count > chunk_entries)
			count = chunk_entries;
		sectors = (count * entry_size + 511) / 512;
		if (lba > 0xFFFFFFFFull ||
		    lba + sectors > d->total_sectors)
			break;
		if (blk_read(d, (unsigned int)lba, buf, sectors) != 0)
			return n;
		for (j = 0; j < count && n < (unsigned int)max; j++) {
			const unsigned char *e = buf + j * entry_size;
			unsigned long long first, last, secs;

			if (memzero16(e))
				continue;
			first = rd64(e + 32);
			last = rd64(e + 40);
			if (!first || last < first)
				continue;
			if (first >= d->total_sectors)
				continue;
			if (last >= d->total_sectors)
				last = d->total_sectors - 1;
			secs = last - first + 1;
			if (!secs)
				continue;
			parts[n].index = (unsigned char)i;
			parts[n].type = 0x83;   /* probed, not trusted */
			parts[n].start_lba = (unsigned int)first;
			parts[n].sectors = (unsigned int)secs;
			parts[n].is_fat = 0;
			n++;
		}
		i += count;
	}
	return (int)n;
}
