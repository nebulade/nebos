/* idsdb: read-only access to the NBDID1 device-name bundle
 * (include/devid_abi.h).  Freestanding, so the kernel and the host test use
 * the same validation and lookup code; kernel/devids.c adds the ramfs path
 * and the pci/usb key helpers on top. */
#ifndef IDSDB_H
#define IDSDB_H

#include "devid_abi.h"

struct idsdb {
	const unsigned char *base;
	unsigned int size;
	const struct devid_file_hdr *hdr;
};

/* Validate the bundle and point `db` at it.  Returns 0, or -1 for a bad
 * magic/version or a table/name pool outside the file. */
int idsdb_open(struct idsdb *db, const void *data, unsigned int size);

/* Name for `key` in `table`, or NULL.  The returned string lives in the
 * bundle and is bounds-checked to end inside the name pool. */
const char *idsdb_name(const struct idsdb *db, enum devid_table table,
		       unsigned int key);

#endif
