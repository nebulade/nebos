/* devids: pretty names for PCI and USB ids (pci.ids/usb.ids), used by the
 * `lspci` and `lsusb` commands.  The bundle is read straight out of the
 * command pack (no allocation); a missing bundle or entry just returns NULL
 * so the commands print the bare hex as before.
 *
 * `top_class` is the bare class name (`USB controller`); `subclass` and
 * `progif`/`protocol` are the exact entries for the next two levels, so a
 * caller can print e.g. "USB controller (OHCI)" without the fallback chain
 * duplicating a name. */
#ifndef DEVIDS_H
#define DEVIDS_H

const char *devids_pci_vendor(unsigned int vendor);
const char *devids_pci_device(unsigned int vendor, unsigned int device);
const char *devids_pci_top_class(unsigned int cls);
const char *devids_pci_subclass(unsigned int cls, unsigned int sub);
const char *devids_pci_progif(unsigned int cls, unsigned int sub,
			      unsigned int prog);

const char *devids_usb_vendor(unsigned int vendor);
const char *devids_usb_product(unsigned int vendor, unsigned int product);
const char *devids_usb_top_class(unsigned int cls);
const char *devids_usb_subclass(unsigned int cls, unsigned int sub);
const char *devids_usb_protocol(unsigned int cls, unsigned int sub,
				unsigned int proto);

#endif
