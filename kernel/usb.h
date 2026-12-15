/* USB core: device enumeration, descriptor parsing, hub recursion, bus
   scans and the hotplug watcher.  Controller-specific work (transfers, root
   ports) goes through the usb_hcd_ops vtable (uhci.c / ohci.c / ehci.c /
   xhci.c). */
#ifndef USB_H
#define USB_H

#include "usb_hcd.h"

/* `lsusb` command: full scan, print the tree. */
void usb_enumerate_and_print(void);

/* Find + bring up every host controller; 0 when at least one is available. */
int usb_hcd_init(void);
const char *usb_hcd_name(void);
/* Name of the controller type behind one global controller index. */
const char *usb_hcd_name_ctrl(unsigned int ctrl);

/* Full bus scan: resets every connected root port, re-enumerates and calls
   the probe for each interface (probe may be NULL to print instead).
   Returns 0, -1 (no controller) or -2 (a scan is already running); every
   completed scan bumps the generation counter. */
int usb_scan(usb_probe_fn probe);

/* Delay used by the USB core and every HCD.  Inside a bus scan owned by a
 * sleepable process (lsusb, the kworker's HID rescan), or a command the
 * storage rescan issues with the bus claimed, it sleeps, which drops the
 * BKL so the WM and other processes keep running through port resets and
 * settle times; otherwise it busy-waits as before. */
void usb_delay_ms(unsigned int ms);
/* Call from every HCD completion-poll loop (outside its spinlock) with the
 * loop's start time: once the wait has run 2 ms, a sleepable bus owner
 * yields (dropping the BKL for any waiter) instead of spinning with it
 * held.  A no-op otherwise. */
void usb_poll_relax(unsigned int t0);
/* Claim the controllers for the calling process (nests).  Returns -1 when
 * another context owns them.  Every USB transaction that may sleep in a
 * wait loop must run inside a claim, so no other context can touch the
 * controller while the owner sleeps.  `scan` says a bus scan owns the
 * controllers (port resets, freed slots): HID polling is blocked then.
 * A mass-storage I/O claim passes 0; when its owner is a kernel-thread
 * command (format, install) HID polling stays enabled, so input survives a
 * long format. */
int usb_bus_claim(void);
int usb_bus_claim_kind(int scan);
/* Claim, waiting up to `ms` milliseconds for a short foreign transfer to
 * finish (a NIC frame).  A sleepable caller only; returns -1 when the bus
 * stays owned (a scan) or the caller cannot sleep. */
int usb_bus_claim_wait(unsigned int ms);
void usb_bus_release(void);
/* 1 while another context is doing a bus scan, or owns a mass-storage
 * command from a ring-3 process.  A kernel-thread storage command (format,
 * install) runs on the BSP and may keep the HID interrupt endpoints polled,
 * so a long format does not freeze mouse/keyboard input; a scan (which
 * resets ports and frees slots) and a ring-3 command (which can run on an AP
 * while the kworker polls on the BSP) still block it. */
int usb_hid_foreign(void);

/* Cheap periodic watcher: enumerates devices on root ports whose connect
   state changed since the last call (internally throttled).  Returns the
   number of ports with a new device. */
int usb_hotplug_poll(usb_probe_fn probe);

/* Incremented by every scan; consumers re-init when it changes. */
unsigned int usb_generation(void);
/* Force every consumer to re-enumerate (a host controller reset). */
void usb_generation_bump(void);

/* Root-port query (used to watch the port the mouse hangs off). */
int usb_port_connected(unsigned int ctrl, unsigned int port);

/* Control request helpers.  rt is the raw bmRequestType (standard 0x80/0x00,
   class 0xA0/0x20, other 0xA3/0x23); the rest is the raw setup fields. */
int usb_control_in(unsigned int ctrl, unsigned int addr, unsigned int mps,
		   int low_speed, unsigned char rt, unsigned char req,
		   unsigned short value, unsigned short index,
		   unsigned char *buf, unsigned int len);
int usb_control_out(unsigned int ctrl, unsigned int addr, unsigned int mps,
		    int low_speed, unsigned char rt, unsigned char req,
		    unsigned short value, unsigned short index);
int usb_control_out_data(unsigned int ctrl, unsigned int addr,
			 unsigned int mps, int low_speed, unsigned char rt,
			 unsigned char req, unsigned short value,
			 unsigned short index, const unsigned char *buf,
			 unsigned int len);

/* Bulk transfers: bulk_in is start-or-poll (see usb_hcd.h). */
int usb_bulk_out(unsigned int ctrl, unsigned int addr, unsigned int ep,
		 unsigned int mps, const unsigned char *buf,
		 unsigned int len, int zero_packet);
int usb_bulk_in(unsigned int ctrl, unsigned int addr, unsigned int ep,
		unsigned int mps, unsigned char *buf, unsigned int len);
/* Cancel a bulk transfer and reset the endpoint's host-side state (toggle,
 * armed qTD/ring) after a timeout or a BOT reset. */
void usb_bulk_reset(unsigned int ctrl, unsigned int addr, unsigned int ep,
		    int dir_in);

/* 1 when the controller behind `ctrl` implements both bulk directions.
 * UHCI/OHCI do not, so device drivers that need bulk must check this. */
int usb_bulk_supported(unsigned int ctrl);

/* Device-level probe for drivers that do not use HID interfaces (the
 * USB Ethernet and mass-storage drivers parse the whole configuration
 * themselves).  Return 1 when the device was claimed.  Several probes may
 * register; each is called (in registration order) for every non-hub
 * device during a scan, before the per-interface HID probe. */
typedef int (*usb_device_probe_fn)(unsigned int ctrl, unsigned int addr,
				   unsigned int mps, int low_speed,
				   unsigned int port, unsigned int vendor,
				   unsigned int product);
void usb_register_device_probe(usb_device_probe_fn fn);

/* Interrupt-IN endpoints (slots 0..USB_HCD_INT_SLOTS-1; usbhid assigns
   one per HID interface it claims). */
int usb_int_in_start(unsigned int ctrl, unsigned int slot, unsigned int addr,
		     unsigned int ep, unsigned int mps, unsigned int len,
		     int low_speed, unsigned int interval);
int usb_int_in_poll(unsigned int slot, unsigned char *buf, unsigned int len);
void usb_int_in_stop(unsigned int slot);

/* Generic ring-3 USB client support.  The enumerated interface records are
 * kept in page-allocated memory and refreshed by every full bus scan; drivers
 * that own an interface mark it kernel-owned so user sessions cannot open
 * it.  usb_bus_claim_wait_hid() claims the controllers like
 * usb_bus_claim_wait() but keeps HID interrupt polling alive (the HCD access
 * is still serialized by the BKL). */
struct sys_usb_iface;
int usb_client_count(void);
int usb_client_info(unsigned int index, struct sys_usb_iface *out);
void usb_client_claim_device(unsigned int ctrl, unsigned int addr);
int usb_bus_claim_wait_hid(unsigned int ms);

#endif
