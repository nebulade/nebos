/* idsdb: validate and look up names in an NBDID1 bundle (see idsdb.h). */

#include "idsdb.h"

static int magic_ok(const char *magic)
{
	static const char want[9] = DEVID_FILE_MAGIC;
	unsigned int i;

	for (i = 0; i < 8; i++)
		if (magic[i] != want[i])
			return 0;
	return 1;
}

int idsdb_open(struct idsdb *db, const void *data, unsigned int size)
{
	const struct devid_file_hdr *h;
	unsigned int i;

	db->base = 0;
	db->size = 0;
	db->hdr = 0;
	if (!data || size < sizeof(*h))
		return -1;
	h = (const struct devid_file_hdr *)data;
	if (!magic_ok(h->magic) || h->version != DEVID_FILE_VERSION)
		return -1;
	if (h->str_off > size || h->str_size > size - h->str_off)
		return -1;
	for (i = 0; i < DEVID_TABLES; i++) {
		if (h->tab[i].off > size)
			return -1;
		if (h->tab[i].count >
		    (size - h->tab[i].off) / sizeof(struct devid_file_rec))
			return -1;
	}
	db->base = (const unsigned char *)data;
	db->size = size;
	db->hdr = h;
	return 0;
}

const char *idsdb_name(const struct idsdb *db, enum devid_table table,
		       unsigned int key)
{
	const struct devid_file_rec *recs;
	unsigned int lo, hi, mid, off, i;
	const char *s;

	if (!db->hdr || table >= DEVID_TABLES || !db->hdr->tab[table].count)
		return 0;
	recs = (const struct devid_file_rec *)
		(db->base + db->hdr->tab[table].off);

	lo = 0;
	hi = db->hdr->tab[table].count;
	while (lo < hi) {
		mid = lo + (hi - lo) / 2;
		if (recs[mid].key < key)
			lo = mid + 1;
		else
			hi = mid;
	}
	if (lo >= db->hdr->tab[table].count || recs[lo].key != key)
		return 0;

	off = recs[lo].name;
	if (off < db->hdr->str_off ||
	    off - db->hdr->str_off >= db->hdr->str_size)
		return 0;
	s = (const char *)db->base + off;
	for (i = 0; off + i < db->hdr->str_off + db->hdr->str_size; i++)
		if (!s[i])
			return s;
	return 0;
}
