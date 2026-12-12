/* mkdevids: build the NBDID1 device-name bundle (include/devid_abi.h) from
 * pci.ids and usb.ids.
 *
 *   ./mkdevids <out.bin> <pci.ids> <usb.ids> [--no-devices]
 *
 * Parses the vendor/device/class sections of both files, folds the names to
 * ASCII (the terminal and ngui text paths are Latin-1), dedups identical
 * strings into one pool and writes the six sorted tables.  --no-devices
 * leaves the device/product tables empty for the floppy lite pack.
 *
 * The names are data, not code: pci.ids is GPL-2.0+ / BSD-3-Clause and
 * usb.ids is GPL-2.0+; the files themselves are taken from the host's
 * hwdata/usbutils package at build time (PCI_IDS / USB_IDS in the Makefile). */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>

#include "devid_abi.h"

#define DEVID_NAME_MAX 200

struct ent {
	uint32_t key;
	uint32_t name;		/* offset into the string pool */
	uint32_t seq;		/* first entry for a key wins */
};

struct table {
	struct ent *v;
	unsigned int n, cap;
};

static struct table tabs[DEVID_TABLES];
static uint32_t seq_counter;

/* ---- name pool --------------------------------------------------------- */

static unsigned char *pool;
static unsigned int pool_len, pool_cap;
static unsigned int *slots;	/* offset + 1, open addressing */
static unsigned int slot_mask, slot_count;

static uint32_t str_hash(const char *s)
{
	uint32_t h = 2166136261u;

	while (*s) {
		h ^= (unsigned char)*s++;
		h *= 16777619u;
	}
	return h;
}

static void pool_grow(unsigned int need)
{
	unsigned int cap = pool_cap ? pool_cap : 4096;

	while (cap < need)
		cap *= 2;
	if (cap == pool_cap)
		return;
	pool = realloc(pool, cap);
	if (!pool) {
		fprintf(stderr, "mkdevids: out of memory\n");
		exit(1);
	}
	pool_cap = cap;
}

static void slots_rehash(unsigned int size)
{
	unsigned int *new_slots, i, mask = size - 1;

	new_slots = calloc(size, sizeof(*new_slots));
	if (!new_slots) {
		fprintf(stderr, "mkdevids: out of memory\n");
		exit(1);
	}
	for (i = 0; slots && i <= slot_mask; i++) {
		unsigned int off, p;

		if (!slots[i])
			continue;
		off = slots[i] - 1;
		p = str_hash((const char *)pool + off) & mask;
		while (new_slots[p])
			p = (p + 1) & mask;
		new_slots[p] = off + 1;
	}
	free(slots);
	slots = new_slots;
	slot_mask = mask;
}

static uint32_t pool_add(const char *s)
{
	uint32_t h = str_hash(s);
	unsigned int p = h & slot_mask, need, ret;

	while (slots[p]) {
		unsigned int off = slots[p] - 1;

		if (strcmp((const char *)pool + off, s) == 0)
			return off;
		p = (p + 1) & slot_mask;
	}
	need = pool_len + (unsigned int)strlen(s) + 1;
	pool_grow(need);
	ret = pool_len;
	slots[p] = ret + 1;
	memcpy(pool + ret, s, strlen(s) + 1);
	pool_len = need;
	slot_count++;
	if (slot_count * 4 >= (slot_mask + 1) * 3)
		slots_rehash((slot_mask + 1) * 2);
	return ret;
}

static void fold_name(char *dst, const char *src);

static void table_add(enum devid_table tab, uint32_t key, const char *name)
{
	char folded[DEVID_NAME_MAX];
	struct table *t = &tabs[tab];

	fold_name(folded, name);
	if (folded[0] == '\0')
		return;
	if (t->n == t->cap) {
		t->cap = t->cap ? t->cap * 2 : 256;
		t->v = realloc(t->v, t->cap * sizeof(*t->v));
		if (!t->v) {
			fprintf(stderr, "mkdevids: out of memory\n");
			exit(1);
		}
	}
	t->v[t->n].key = key;
	t->v[t->n].name = pool_add(folded);
	t->v[t->n].seq = seq_counter++;
	t->n++;
}

static int ent_cmp(const void *pa, const void *pb)
{
	const struct ent *a = pa, *b = pb;

	if (a->key != b->key)
		return a->key < b->key ? -1 : 1;
	return a->seq < b->seq ? -1 : (a->seq > b->seq);
}

/* Sort and drop duplicate keys (the first occurrence wins). */
static void table_finish(struct table *t)
{
	unsigned int i, n = 0;

	qsort(t->v, t->n, sizeof(*t->v), ent_cmp);
	for (i = 0; i < t->n; i++) {
		if (n && t->v[n - 1].key == t->v[i].key)
			continue;
		t->v[n++] = t->v[i];
	}
	t->n = n;
}

/* ---- name folding ------------------------------------------------------ */

/* Latin-1 (and the common punctuation around it) to ASCII.  An empty string
 * drops the character, NULL keeps it as one ASCII byte. */
static const char *fold_cp(unsigned int cp)
{
	switch (cp) {
	case 0xA0: return " ";
	case 0xA1: return "!";
	case 0xA6: return "|";
	case 0xA9: case 0xAE: case 0xAF: case 0xB0: case 0xB4: case 0xB8:
		return "";
	case 0xAA: return "a";
	case 0xAB: return "\"";
	case 0xB1: return "+-";
	case 0xB7: return "*";
	case 0xBA: return "o";
	case 0xBB: return "\"";
	case 0xBF: return "?";
	case 0xC0: case 0xC1: case 0xC2: case 0xC3: case 0xC4: case 0xC5:
		return "A";
	case 0xC6: return "AE";
	case 0xC7: return "C";
	case 0xC8: case 0xC9: case 0xCA: case 0xCB: return "E";
	case 0xCC: case 0xCD: case 0xCE: case 0xCF: return "I";
	case 0xD0: return "D";
	case 0xD1: return "N";
	case 0xD2: case 0xD3: case 0xD4: case 0xD5: case 0xD6: case 0xD8:
		return "O";
	case 0xD7: return "x";
	case 0xD9: case 0xDA: case 0xDB: case 0xDC: return "U";
	case 0xDD: return "Y";
	case 0xDE: return "Th";
	case 0xDF: return "ss";
	case 0xE0: case 0xE1: case 0xE2: case 0xE3: case 0xE4: case 0xE5:
		return "a";
	case 0xE6: return "ae";
	case 0xE7: return "c";
	case 0xE8: case 0xE9: case 0xEA: case 0xEB: return "e";
	case 0xEC: case 0xED: case 0xEE: case 0xEF: return "i";
	case 0xF0: return "d";
	case 0xF1: return "n";
	case 0xF2: case 0xF3: case 0xF4: case 0xF5: case 0xF6: case 0xF8:
		return "o";
	case 0xF7: return "/";
	case 0xF9: case 0xFA: case 0xFB: case 0xFC: return "u";
	case 0xFD: case 0xFF: return "y";
	case 0xFE: return "th";
	case 0x2010: case 0x2011: case 0x2012: case 0x2013: case 0x2014:
	case 0x2015: return "-";
	case 0x2018: case 0x2019: case 0x201A: return "'";
	case 0x201C: case 0x201D: case 0x201E: return "\"";
	case 0x2022: return "*";
	case 0x2026: return "...";
	case 0x2192: return "->";
	case 0x2122: return "";
	default: return NULL;
	}
}

static unsigned int utf8_cp(const unsigned char *s, unsigned int *len)
{
	unsigned int cp, n, i;

	if (s[0] < 0x80) {
		*len = 1;
		return s[0];
	}
	if ((s[0] & 0xE0) == 0xC0) {
		cp = s[0] & 0x1F;
		n = 2;
	} else if ((s[0] & 0xF0) == 0xE0) {
		cp = s[0] & 0x0F;
		n = 3;
	} else if ((s[0] & 0xF8) == 0xF0) {
		cp = s[0] & 0x07;
		n = 4;
	} else {
		*len = 1;
		return 0xFFFD;
	}
	for (i = 1; i < n; i++) {
		if ((s[i] & 0xC0) != 0x80) {
			*len = 1;
			return 0xFFFD;
		}
		cp = (cp << 6) | (s[i] & 0x3F);
	}
	*len = n;
	return cp;
}

/* ASCII-fold `src` into `dst`, collapsing whitespace runs. */
static void fold_name(char *dst, const char *src)
{
	const unsigned char *s = (const unsigned char *)src;
	unsigned int o = 0;
	int pending_space = 0;

	while (*s && o + 2 < DEVID_NAME_MAX) {
		const char *rep;
		unsigned int cp, len, i;
		size_t rl;
		char one[2];

		cp = utf8_cp(s, &len);
		s += len;
		if (cp == ' ' || cp == '\t') {
			pending_space = 1;
			continue;
		}
		rep = fold_cp(cp);
		if (!rep) {
			if (cp > 0x7F)
				continue;	/* unknown non-ASCII: drop */
			one[0] = (char)cp;
			one[1] = '\0';
			rep = one;
		}
		rl = strlen(rep);
		if (rl == 0)
			continue;
		if (pending_space && o) {
			dst[o++] = ' ';
			pending_space = 0;
		} else if (pending_space) {
			pending_space = 0;	/* no leading space */
		}
		for (i = 0; i < rl && o + 1 < DEVID_NAME_MAX; i++)
			dst[o++] = rep[i];
	}
	while (o && dst[o - 1] == ' ')
		o--;
	dst[o] = '\0';
}

/* ---- ids parsing ------------------------------------------------------- */

static int hex_val(char c)
{
	if (c >= '0' && c <= '9')
		return c - '0';
	if (c >= 'a' && c <= 'f')
		return c - 'a' + 10;
	if (c >= 'A' && c <= 'F')
		return c - 'A' + 10;
	return -1;
}

static int hex_id(const char *s, unsigned int digits, unsigned int *out)
{
	unsigned int v = 0, i;

	for (i = 0; i < digits; i++) {
		int d = hex_val(s[i]);

		if (d < 0)
			return 0;
		v = (v << 4) | (unsigned int)d;
	}
	*out = v;
	return 1;
}

static char *read_file(const char *path, size_t *len)
{
	FILE *f = fopen(path, "rb");
	char *buf;
	long n;

	if (!f) {
		fprintf(stderr, "mkdevids: cannot open %s\n", path);
		return NULL;
	}
	fseek(f, 0, SEEK_END);
	n = ftell(f);
	fseek(f, 0, SEEK_SET);
	if (n < 0) {
		fclose(f);
		return NULL;
	}
	buf = malloc((size_t)n + 1);
	if (!buf || fread(buf, 1, (size_t)n, f) != (size_t)n) {
		fprintf(stderr, "mkdevids: cannot read %s\n", path);
		fclose(f);
		free(buf);
		return NULL;
	}
	fclose(f);
	buf[n] = '\0';
	*len = (size_t)n;
	return buf;
}

#define MODE_VENDOR 0
#define MODE_CLASS 1

static int parse_ids(const char *path, int is_usb, int want_devices)
{
	enum devid_table vend_tab = is_usb ? DEVID_USB_VENDOR : DEVID_PCI_VENDOR;
	enum devid_table dev_tab = is_usb ? DEVID_USB_PRODUCT : DEVID_PCI_DEVICE;
	enum devid_table cls_tab = is_usb ? DEVID_USB_CLASS : DEVID_PCI_CLASS;
	size_t len;
	char *buf = read_file(path, &len), *line, *end;
	int mode = MODE_VENDOR;
	unsigned int cls = 0, sub = 0, vendor = 0;

	if (!buf)
		return -1;
	end = buf + len;
	for (line = buf; line < end; ) {
		char *nl = memchr(line, '\n', (size_t)(end - line));
		char *p = line;
		unsigned int id;

		if (nl) {
			*nl = '\0';
			line = nl + 1;
		} else {
			line = end;
		}
		{
			size_t l = strlen(p);

			while (l && p[l - 1] == '\r')
				p[--l] = '\0';
		}
		if (!p[0] || p[0] == '#')
			continue;

		if (p[0] == 'C' && p[1] == ' ') {
			if (!hex_id(p + 2, 2, &id))
				continue;
			cls = id;
			sub = 0;
			mode = MODE_CLASS;
			p += 4;
			while (*p == ' ' || *p == '\t')
				p++;
			table_add(cls_tab, DEVID_KEY_TOPCLASS(cls), p);
			continue;
		}

		if (p[0] == '\t') {
			unsigned int tabs = 0;

			while (*p == '\t') {
				tabs++;
				p++;
			}
			if (mode == MODE_CLASS) {
				if (!hex_id(p, 2, &id))
					continue;
				p += 2;
				while (*p == ' ' || *p == '\t')
					p++;
				if (tabs == 1) {
					sub = id;
					table_add(cls_tab,
						  DEVID_KEY_CLASS(cls, sub, 0),
						  p);
				} else if (tabs == 2) {
					table_add(cls_tab,
						  DEVID_KEY_CLASS(cls, sub, id),
						  p);
				}
				continue;
			}
			/* One tab is a device/product; two or more are
			 * subsystem/interface names, which we do not carry. */
			if (tabs == 1 && want_devices && hex_id(p, 4, &id)) {
				p += 4;
				while (*p == ' ' || *p == '\t')
					p++;
				table_add(dev_tab, DEVID_KEY_DEVICE(vendor, id),
					  p);
			}
			continue;
		}

		if (hex_id(p, 4, &id)) {
			vendor = id;
			mode = MODE_VENDOR;
			p += 4;
			while (*p == ' ' || *p == '\t')
				p++;
			table_add(vend_tab, DEVID_KEY_VENDOR(vendor), p);
		}
	}
	free(buf);
	return 0;
}

int main(int argc, char **argv)
{
	int want_devices = 1, i, rc = 1;
	unsigned int off, j;
	struct devid_file_hdr hdr;
	FILE *out;

	slots_rehash(1024);
	if (argc < 4) {
		fprintf(stderr,
			"usage: %s <out.bin> <pci.ids> <usb.ids> [--no-devices]\n",
			argv[0]);
		return 2;
	}
	for (i = 4; i < argc; i++) {
		if (strcmp(argv[i], "--no-devices") == 0)
			want_devices = 0;
		else {
			fprintf(stderr, "mkdevids: unknown option %s\n", argv[i]);
			return 2;
		}
	}
	if (parse_ids(argv[2], 0, want_devices) != 0 ||
	    parse_ids(argv[3], 1, want_devices) != 0)
		return 1;

	for (i = 0; i < DEVID_TABLES; i++)
		table_finish(&tabs[i]);

	off = (unsigned int)sizeof(hdr);
	memcpy(hdr.magic, DEVID_FILE_MAGIC, 8);
	hdr.version = DEVID_FILE_VERSION;
	for (i = 0; i < DEVID_TABLES; i++) {
		hdr.tab[i].off = off;
		hdr.tab[i].count = tabs[i].n;
		off += tabs[i].n * (unsigned int)sizeof(struct devid_file_rec);
	}
	hdr.str_off = off;
	hdr.str_size = pool_len;
	off += pool_len;
	if (off > DEVID_MAX_FILE) {
		fprintf(stderr, "mkdevids: bundle is %u bytes (max %u)\n",
			off, DEVID_MAX_FILE);
		return 1;
	}

	out = fopen(argv[1], "wb");
	if (!out) {
		fprintf(stderr, "mkdevids: cannot write %s\n", argv[1]);
		return 1;
	}
	if (fwrite(&hdr, sizeof(hdr), 1, out) != 1)
		goto write_error;
	for (i = 0; i < DEVID_TABLES; i++) {
		for (j = 0; j < tabs[i].n; j++) {
			struct devid_file_rec rec;

			rec.key = tabs[i].v[j].key;
			rec.name = hdr.str_off + tabs[i].v[j].name;
			if (fwrite(&rec, sizeof(rec), 1, out) != 1)
				goto write_error;
		}
	}
	if (pool_len && fwrite(pool, pool_len, 1, out) != 1)
		goto write_error;
	if (fclose(out) != 0)
		goto write_error;
	printf("devids: %u pci vendors, %u pci devices, %u pci classes, "
	       "%u usb vendors, %u usb products, %u usb classes, %u bytes\n",
	       tabs[DEVID_PCI_VENDOR].n, tabs[DEVID_PCI_DEVICE].n,
	       tabs[DEVID_PCI_CLASS].n, tabs[DEVID_USB_VENDOR].n,
	       tabs[DEVID_USB_PRODUCT].n, tabs[DEVID_USB_CLASS].n, off);
	rc = 0;
	goto out;

write_error:
	fprintf(stderr, "mkdevids: write failed\n");
	fclose(out);
	remove(argv[1]);
out:
	for (i = 0; i < DEVID_TABLES; i++)
		free(tabs[i].v);
	free(pool);
	free(slots);
	return rc;
}
