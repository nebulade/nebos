/* Device-name database and the NBDID1 bundle.
 *
 * `lspci` and `lsusb` pretty-print the hex vendor/device/class ids from this
 * database (pci.ids and usb.ids).  tools/mkdevids.c builds the bundle, the
 * kernel reads it from /ramfs/devids/devids.bin through common/idsdb.c.
 *
 * Layout (all fields little-endian, 4-byte aligned):
 *
 *   [struct devid_file_hdr]
 *   [tab[0]: count x struct devid_file_rec]
 *   [tab[1]: ...] .. [tab[5]]
 *   [name pool: NUL-terminated ASCII strings]
 *
 * Every table is sorted by `key`, so one binary search serves all of them.
 * A table the build omitted (the floppy lite pack drops the device tables)
 * has count 0 and is simply never found.  `name` is an absolute offset from
 * the start of the file into the name pool. */
#ifndef DEVID_ABI_H
#define DEVID_ABI_H

#define DEVID_FILE_MAGIC "NBDID1\0\0"
#define DEVID_FILE_VERSION 1u

/* Name pool offsets must stay 32-bit. */
#define DEVID_MAX_FILE (16u * 1024u * 1024u)

enum devid_table {
	DEVID_PCI_VENDOR = 0,
	DEVID_PCI_DEVICE,
	DEVID_PCI_CLASS,
	DEVID_USB_VENDOR,
	DEVID_USB_PRODUCT,
	DEVID_USB_CLASS,
	DEVID_TABLES
};

/* Record keys.  Vendors use the bare id; devices combine vendor and device;
 * classes combine class/subclass/programming interface (0 for the subclass
 * entry).  The bare class name (`C 06 Bridge`) gets DEVID_KEY_TOPCLASS so it
 * cannot shadow the (class, 0, 0) subclass (`Host bridge`). */
#define DEVID_KEY_VENDOR(id) ((unsigned int)(id) & 0xFFFFu)
#define DEVID_KEY_DEVICE(vendor, device) \
	((((unsigned int)(vendor) & 0xFFFFu) << 16) | \
	 ((unsigned int)(device) & 0xFFFFu))
#define DEVID_KEY_CLASS(cls, sub, prog) \
	((((unsigned int)(cls) & 0xFFu) << 16) | \
	 (((unsigned int)(sub) & 0xFFu) << 8) | \
	 ((unsigned int)(prog) & 0xFFu))
#define DEVID_KEY_TOPCLASS(cls) \
	(0x80000000u | ((unsigned int)(cls) & 0xFFu))

struct devid_file_hdr {
	char magic[8];           /* DEVID_FILE_MAGIC */
	unsigned int version;    /* DEVID_FILE_VERSION */
	unsigned int str_off;    /* file offset of the name pool */
	unsigned int str_size;   /* bytes in the name pool */
	struct {
		unsigned int off;    /* file offset of the first record */
		unsigned int count;
	} tab[DEVID_TABLES];
};

struct devid_file_rec {
	unsigned int key;
	unsigned int name;       /* file offset into the name pool */
};
#endif
