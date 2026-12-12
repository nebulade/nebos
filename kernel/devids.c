/* devids: kernel-side lookup of PCI/USB names in the command pack. */

#include "devids.h"
#include "idsdb.h"
#include "ramfs.h"

#define DEVIDS_PACK_PATH "devids/devids.bin"

/* The bundle is validated on every call: it is tiny (six table bounds), and
 * it means a `cmds-dev`/`net-cmds` pack replacement can never leave a cached
 * pointer into the freed pack.  Commands run under the BKL, so nothing can
 * swap the pack between this lookup and the name read. */
static int open_db(struct idsdb *db)
{
	const void *data;
	unsigned int size = 0;

	data = ramfs_lookup(DEVIDS_PACK_PATH, &size);
	if (!data)
		return -1;
	return idsdb_open(db, data, size);
}

const char *devids_pci_vendor(unsigned int vendor)
{
	struct idsdb db;

	if (open_db(&db) != 0)
		return 0;
	return idsdb_name(&db, DEVID_PCI_VENDOR, DEVID_KEY_VENDOR(vendor));
}

const char *devids_pci_device(unsigned int vendor, unsigned int device)
{
	struct idsdb db;

	if (open_db(&db) != 0)
		return 0;
	return idsdb_name(&db, DEVID_PCI_DEVICE,
			  DEVID_KEY_DEVICE(vendor, device));
}

const char *devids_pci_top_class(unsigned int cls)
{
	struct idsdb db;

	if (open_db(&db) != 0)
		return 0;
	return idsdb_name(&db, DEVID_PCI_CLASS, DEVID_KEY_TOPCLASS(cls));
}

const char *devids_pci_subclass(unsigned int cls, unsigned int sub)
{
	struct idsdb db;

	if (open_db(&db) != 0)
		return 0;
	return idsdb_name(&db, DEVID_PCI_CLASS, DEVID_KEY_CLASS(cls, sub, 0));
}

const char *devids_pci_progif(unsigned int cls, unsigned int sub,
			      unsigned int prog)
{
	struct idsdb db;

	if (!prog || open_db(&db) != 0)
		return 0;
	return idsdb_name(&db, DEVID_PCI_CLASS,
			  DEVID_KEY_CLASS(cls, sub, prog));
}

const char *devids_usb_vendor(unsigned int vendor)
{
	struct idsdb db;

	if (open_db(&db) != 0)
		return 0;
	return idsdb_name(&db, DEVID_USB_VENDOR, DEVID_KEY_VENDOR(vendor));
}

const char *devids_usb_product(unsigned int vendor, unsigned int product)
{
	struct idsdb db;

	if (open_db(&db) != 0)
		return 0;
	return idsdb_name(&db, DEVID_USB_PRODUCT,
			  DEVID_KEY_DEVICE(vendor, product));
}

const char *devids_usb_top_class(unsigned int cls)
{
	struct idsdb db;

	if (open_db(&db) != 0)
		return 0;
	return idsdb_name(&db, DEVID_USB_CLASS, DEVID_KEY_TOPCLASS(cls));
}

const char *devids_usb_subclass(unsigned int cls, unsigned int sub)
{
	struct idsdb db;

	if (open_db(&db) != 0)
		return 0;
	return idsdb_name(&db, DEVID_USB_CLASS, DEVID_KEY_CLASS(cls, sub, 0));
}

const char *devids_usb_protocol(unsigned int cls, unsigned int sub,
				unsigned int proto)
{
	struct idsdb db;

	if (!proto || open_db(&db) != 0)
		return 0;
	return idsdb_name(&db, DEVID_USB_CLASS,
			  DEVID_KEY_CLASS(cls, sub, proto));
}
