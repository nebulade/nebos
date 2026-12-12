/* Host test for the NBDID1 device-name bundle: builds nothing itself, it
 * checks the bundle tools/mkdevids.c produced from testdata/devids/ and the
 * validation in common/idsdb.c.  Run through `make test-devids`. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "idsdb.h"

static int failures;

static void check(const char *what, const char *got, const char *want)
{
	if ((got == NULL) != (want == NULL) ||
	    (got && strcmp(got, want) != 0)) {
		fprintf(stderr, "FAIL %s: got \"%s\", want \"%s\"\n", what,
			got ? got : "(null)", want ? want : "(null)");
		failures++;
	}
}

static unsigned char *read_file(const char *path, unsigned int *size)
{
	FILE *f = fopen(path, "rb");
	unsigned char *buf;
	long n;

	if (!f) {
		fprintf(stderr, "cannot open %s\n", path);
		return NULL;
	}
	fseek(f, 0, SEEK_END);
	n = ftell(f);
	fseek(f, 0, SEEK_SET);
	buf = malloc((size_t)n);
	if (!buf || fread(buf, 1, (size_t)n, f) != (size_t)n) {
		fprintf(stderr, "cannot read %s\n", path);
		fclose(f);
		free(buf);
		return NULL;
	}
	fclose(f);
	*size = (unsigned int)n;
	return buf;
}

static void check_names(const struct idsdb *db)
{
	check("pci vendor", idsdb_name(db, DEVID_PCI_VENDOR, 0x1014), "IBM");
	check("pci vendor 2", idsdb_name(db, DEVID_PCI_VENDOR, 0x1002),
	      "Advanced Micro Devices, Inc. [AMD/ATI]");
	check("pci device", idsdb_name(db, DEVID_PCI_DEVICE,
				       DEVID_KEY_DEVICE(0x1014, 0x0002)),
	      "Test Device");
	check("pci device folded", idsdb_name(db, DEVID_PCI_DEVICE,
					      DEVID_KEY_DEVICE(0x1014, 0x0003)),
	      "Unicode Network Adapter");
	check("pci device last", idsdb_name(db, DEVID_PCI_DEVICE,
					    DEVID_KEY_DEVICE(0x1014, 0xffff)),
	      "Unknown Device");
	check("pci class", idsdb_name(db, DEVID_PCI_CLASS,
				      DEVID_KEY_CLASS(0x01, 0x06, 0)),
	      "SATA controller");
	check("pci class prog", idsdb_name(db, DEVID_PCI_CLASS,
					   DEVID_KEY_CLASS(0x01, 0x06, 0x01)),
	      "AHCI 1.0");
	check("pci class no sub", idsdb_name(db, DEVID_PCI_CLASS,
					     DEVID_KEY_CLASS(0x03, 0, 0)),
	      "VGA compatible controller");
	check("pci top class", idsdb_name(db, DEVID_PCI_CLASS,
					  DEVID_KEY_TOPCLASS(0x01)),
	      "Mass storage controller");
	check("pci missing vendor", idsdb_name(db, DEVID_PCI_VENDOR, 0x1234),
	      NULL);
	check("pci missing device", idsdb_name(db, DEVID_PCI_DEVICE,
					       DEVID_KEY_DEVICE(0x1014, 0x0004)),
	      NULL);
	check("pci missing class", idsdb_name(db, DEVID_PCI_CLASS,
					      DEVID_KEY_CLASS(0x01, 0x06, 0x02)),
	      NULL);

	check("usb vendor", idsdb_name(db, DEVID_USB_VENDOR, 0x046d),
	      "Logitech, Inc.");
	check("usb product", idsdb_name(db, DEVID_USB_PRODUCT,
					DEVID_KEY_DEVICE(0x046d, 0xc52b)),
	      "Unifying Receiver");
	check("usb class", idsdb_name(db, DEVID_USB_CLASS,
				      DEVID_KEY_CLASS(0x03, 0, 0)),
	      "No Subclass");
	check("usb top class", idsdb_name(db, DEVID_USB_CLASS,
					  DEVID_KEY_TOPCLASS(0x03)),
	      "Human Interface Device");
	check("usb class sub", idsdb_name(db, DEVID_USB_CLASS,
					  DEVID_KEY_CLASS(0x03, 0x01, 0)),
	      "Boot Interface Subclass");
	check("usb class proto", idsdb_name(db, DEVID_USB_CLASS,
					    DEVID_KEY_CLASS(0x03, 0x01, 0x01)),
	      "Keyboard");
	check("usb missing product", idsdb_name(db, DEVID_USB_PRODUCT,
						DEVID_KEY_DEVICE(0x046d, 0x1234)),
	      NULL);
}

static void check_reject(const char *what, const unsigned char *data,
			 unsigned int size)
{
	struct idsdb db;

	if (idsdb_open(&db, data, size) == 0) {
		fprintf(stderr, "FAIL %s: bundle accepted\n", what);
		failures++;
	}
}

int main(int argc, char **argv)
{
	unsigned char *data, *copy;
	unsigned int size;
	struct idsdb db;
	struct devid_file_hdr *h;
	struct devid_file_rec *rec;

	if (argc != 2) {
		fprintf(stderr, "usage: %s <devids.bin>\n", argv[0]);
		return 2;
	}
	data = read_file(argv[1], &size);
	if (!data)
		return 2;
	if (idsdb_open(&db, data, size) != 0) {
		fprintf(stderr, "FAIL: bundle did not open\n");
		return 1;
	}
	check_names(&db);

	copy = malloc(size);
	if (!copy)
		return 2;

	memcpy(copy, data, size);
	check_reject("empty bundle", copy, 0);
	check_reject("short bundle", copy, (unsigned int)sizeof(*h) - 1);

	memcpy(copy, data, size);
	copy[0] ^= 0xFF;
	check_reject("bad magic", copy, size);

	memcpy(copy, data, size);
	h = (struct devid_file_hdr *)copy;
	h->version = 99;
	check_reject("bad version", copy, size);

	memcpy(copy, data, size);
	h = (struct devid_file_hdr *)copy;
	h->str_off = size;
	h->str_size = 8;
	check_reject("str pool past end", copy, size);

	memcpy(copy, data, size);
	h = (struct devid_file_hdr *)copy;
	h->tab[DEVID_PCI_VENDOR].count = 0xFFFFFFFFu;
	check_reject("table count overflow", copy, size);

	/* A record whose name points outside the pool is not returned. */
	memcpy(copy, data, size);
	h = (struct devid_file_hdr *)copy;
	rec = (struct devid_file_rec *)(copy + h->tab[DEVID_PCI_VENDOR].off);
	rec[0].name = h->str_off + h->str_size;
	if (idsdb_open(&db, copy, size) != 0) {
		fprintf(stderr, "FAIL: corrupted-name bundle did not open\n");
		failures++;
	} else {
		const char *n = idsdb_name(&db, DEVID_PCI_VENDOR,
					   rec[0].key);

		if (n) {
			fprintf(stderr, "FAIL: out-of-pool name returned\n");
			failures++;
		}
	}

	free(copy);
	free(data);
	if (failures) {
		fprintf(stderr, "devids: %d failure(s)\n", failures);
		return 1;
	}
	printf("devids: bundle ok\n");
	return 0;
}
