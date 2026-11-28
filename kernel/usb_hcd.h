/* USB host controller driver (HCD) interface.
 *
 * usb.c drives enumeration, bus scans and the transfer consumers (USB mouse
 * + keyboard, USB Ethernet) through this vtable; uhci.c/ohci.c/ehci.c/xhci.c
 * each implement it for their controller type.  One "controller instance" is
 * one PCI function (MCP79 exposes four OHCI ones, for example).  A machine
 * with EHCI and UHCI/OHCI companions drives all of them: high-speed devices
 * enumerate on EHCI, the rest on the companions. */
#ifndef USB_HCD_H
#define USB_HCD_H

#define USB_HCD_MAX_CTRL 4

/* Interrupt-IN endpoints serviced concurrently; usbhid manages which
   slot carries which device (mice + keyboards, composite devices). */
#define USB_HCD_INT_SLOTS 6

/* One interface of one device, filled in during a scan and passed to the
 * scan probe.  ep_addr is 0 when the interface has no interrupt-IN endpoint. */
struct usb_iface_info {
	unsigned int ctrl;        /* controller instance index */
	unsigned int addr;        /* device address on that controller's bus */
	unsigned int mps;         /* device EP0 max packet size */
	int low_speed;
	unsigned int port;        /* root port the device hangs off (0xFF: behind a hub) */
	unsigned int route;       /* xHCI route string (0 = directly on the root port) */
	unsigned int vendor, product;
	unsigned int cls, subcls, proto;   /* interface class/subclass/protocol */
	unsigned int iface_num;
	unsigned int config_value;
	unsigned int ep_addr;     /* endpoint address byte (0x81 = EP1 IN) */
	unsigned int ep_mps;
	unsigned int ep_interval;
};

/* Called once per interface during a scan; return 1 when claimed. */
typedef int (*usb_probe_fn)(const struct usb_iface_info *info);

struct usb_hcd_ops {
	const char *name;

	/* Find + reset the controller(s).  Returns the number of instances
	 * found (0 = none).  Idempotent: only brings hardware up on the
	 * first successful call. */
	int (*init)(void);
	unsigned int (*count)(void);

	/* PCI location and register base of one instance (for the `lsusb`
	 * header).  *mmio is 1 for a memory-mapped register block. */
	void (*info)(unsigned int ctrl, unsigned int *bus, unsigned int *dev,
		     unsigned int *func, unsigned int *base, int *mmio);

	/* Control transfer on endpoint 0.  Returns bytes transferred
	 * (>= 0) or -1.  mps = EP0 max packet size (used to split the data
	 * stage).  dir_in: 1 = IN data stage, 0 = OUT or no data stage. */
	int (*control_transfer)(unsigned int ctrl, unsigned int addr,
				unsigned int mps, int low_speed,
				const unsigned char *setup, unsigned char *data,
				unsigned int len, int dir_in);

	/* Root hub ports of one instance.  Port numbers are 0-based. */
	unsigned int (*port_count)(unsigned int ctrl);
	int (*port_connected)(unsigned int ctrl, unsigned int port);
	int (*port_low_speed)(unsigned int ctrl, unsigned int port);
	int (*port_reset)(unsigned int ctrl, unsigned int port);
	/* Returns 1 (and clears the hardware latch) when a connection change
	 * was detected since the last call. */
	int (*port_take_change)(unsigned int ctrl, unsigned int port);

	/* Interrupt-IN endpoints (one slot per HID device; see
	 * USB_HCD_INT_SLOTS).  The transfer stays armed in the schedule;
	 * the controller retries NAKs itself.  poll: > 0 report bytes
	 * (auto re-armed), 0 nothing yet, -1 error (still armed, toggle
	 * preserved; the caller may count errors and re-init).  mps is the
	 * endpoint's wMaxPacketSize; len is the report buffer size (up to
	 * USB_INT_MAX, so multi-packet HID reports fit). */
#define USB_INT_MAX 32
	int (*int_in_start)(unsigned int ctrl, unsigned int slot,
			    unsigned int addr, unsigned int ep,
			    unsigned int mps, unsigned int len, int low_speed,
			    unsigned int interval);
	int (*int_in_poll)(unsigned int slot, unsigned char *buf,
			   unsigned int len);
	void (*int_in_stop)(unsigned int slot);

	/* Bulk transfers (USB Ethernet / mass storage).  bulk_in is
	 * start-or-poll: the first call arms the transfer and returns 0;
	 * later calls return the completed length, 0 while it is still in
	 * progress, or -1.  The transfer is armed with exactly that call's
	 * length, so a device that ends an exact multiple of the max packet
	 * size without a zero-length packet still completes; the next call
	 * after a completion arms a new transfer with its own length.  The
	 * delivered chunk is copied into the caller's buffer before the
	 * return.  `zero_packet` asks bulk OUT to append a zero-length
	 * packet when len is a multiple of the max packet size (protocols
	 * that delimit by a short packet, such as USB Ethernet); a BOT data
	 * stage passes 0 because its CBW already carries the length and the
	 * device NAKs an unexpected ZLP.  May be NULL. */
	int (*bulk_out)(unsigned int ctrl, unsigned int addr,
			unsigned int ep, unsigned int mps,
			const unsigned char *buf, unsigned int len,
			int zero_packet);
	int (*bulk_in)(unsigned int ctrl, unsigned int addr,
		       unsigned int ep, unsigned int mps,
		       unsigned char *buf, unsigned int len);

	/* Abort a bulk transfer and reset the host-side endpoint state
	 * (data toggle, armed qTD/ring), so the next bulk_in/out starts
	 * clean after a timeout or a BOT reset.  May be NULL. */
	void (*bulk_reset)(unsigned int ctrl, unsigned int addr,
			   unsigned int ep, int dir_in);

	/* Optional: print raw root-port status during `lsusb` (print mode
	 * only).  Used by EHCI to show PORTSC while debugging routing. */
	void (*print_ports)(unsigned int ctrl);

	/* Optional: record the root port, route string, parent hub address
	 * and device speed for the next address assignment.  xHCI needs the
	 * route string to reach a device behind a hub, the parent hub's slot
	 * id as the TT hub for a low/full-speed device, and the device's own
	 * speed (the root port runs at the hub's upstream speed).  speed_hint
	 * is 0 for a root-port device (use the port speed), 1 low, 2 full,
	 * 3 high; USB2 HCDs ignore it.  parent_addr is 0 for a root-port
	 * device. */
	void (*set_route)(unsigned int ctrl, unsigned int port,
			  unsigned int route, unsigned int parent_addr,
			  unsigned int speed_hint);

	/* Optional: the core read a hub descriptor and knows the hub's port
	 * count.  xHCI needs the Hub bit and Number of Ports in the hub's
	 * slot context before a low/full-speed device behind it can have its
	 * periodic endpoint configured (the TT is otherwise invalid and
	 * Configure Endpoint returns Parameter Error).  May be NULL. */
	int (*set_hub)(unsigned int ctrl, unsigned int addr,
		       unsigned int nports);
};

extern const struct usb_hcd_ops usb_uhci_ops;
extern const struct usb_hcd_ops usb_ohci_ops;
extern const struct usb_hcd_ops usb_ehci_ops;
extern const struct usb_hcd_ops usb_xhci_ops;

#endif
