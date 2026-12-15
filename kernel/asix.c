/* ASIX AX88772 USB 2.0 Ethernet driver.
 *
 * The AX88772 is a vendor-specific USB device with one bulk IN and one bulk
 * OUT endpoint.  Configuration, the PHY and the MAC are reached with
 * the ASIX vendor control requests; the receive path prepends a 4-byte header
 * (length in the low 16 bits and its complement in the high 16 bits), the
 * transmit path expects the same header before the Ethernet frame.
 *
 * Supported IDs are the ASIX-branded AX88772/A/B and the D-Link DUB-E100
 * hardware revision B1 (both of its vendor IDs), which carries the same chip
 * behind an external ICPlus IP101 PHY.  The PHY address is read from the chip
 * (0x10 is the embedded PHY, anything else an external one on the MDIO bus);
 * a board with an external PHY gets the reference reset sequence, which keeps
 * the embedded PHY powered down instead of pulling it out of reset.
 *
 * The USB core's bulk API is start-or-poll: usb_bulk_in() arms on the first
 * call and leaves the transfer disarmed after delivering a chunk, so the
 * RX buffer stays stable while its (possibly several) frames are consumed. */

#include "asix.h"
#include "io.h"
#include "mm.h"
#include "netdev.h"
#include "timer.h"
#include "usb.h"

/* ASIX vendor requests. */
#define AX_CMD_SET_SW_MII	0x06
#define AX_CMD_READ_MII_REG	0x07
#define AX_CMD_WRITE_MII_REG	0x08
#define AX_CMD_STATMNGSTS_REG	0x09
#define AX_CMD_SET_HW_MII	0x0A
#define AX_CMD_READ_RX_CTL	0x0F
#define AX_CMD_WRITE_RX_CTL	0x10
#define AX_CMD_WRITE_IPG0	0x12
#define AX_CMD_READ_NODE_ID	0x13
#define AX_CMD_WRITE_NODE_ID	0x14
#define AX_CMD_READ_PHY_ID	0x19
#define AX_CMD_WRITE_MEDIUM_MODE 0x1B
#define AX_CMD_WRITE_GPIOS	0x1F
#define AX_CMD_SW_RESET		0x20
#define AX_CMD_SW_PHY_SELECT	0x22

#define AX_GPIO_RSE		0x80
#define AX_GPIO_GPO_2		0x20
#define AX_GPIO_GPO2EN		0x10
#define AX_HOST_EN		0x01

#define AX_SWRESET_CLEAR	0x00
#define AX_SWRESET_PRTE		0x04
#define AX_SWRESET_PRL		0x08
#define AX_SWRESET_IPRL		0x20
#define AX_SWRESET_IPPD		0x40

#define AX88772_IPG0_DEFAULT	0x15
#define AX88772_IPG1_DEFAULT	0x0C
#define AX88772_IPG2_DEFAULT	0x12

#define AX_MEDIUM_FD		0x0002
#define AX_MEDIUM_AC		0x0004
#define AX_MEDIUM_RFC		0x0010
#define AX_MEDIUM_TFC		0x0020
#define AX_MEDIUM_RE		0x0100
#define AX_MEDIUM_PS		0x0200
#define AX88772_MEDIUM_DEFAULT	(AX_MEDIUM_FD | AX_MEDIUM_RFC | \
				 AX_MEDIUM_TFC | AX_MEDIUM_PS | \
				 AX_MEDIUM_AC | AX_MEDIUM_RE)

#define AX_RX_CTL_SO		0x0080
#define AX_RX_CTL_AB		0x0008
#define AX_DEFAULT_RX_CTL	(AX_RX_CTL_SO | AX_RX_CTL_AB)

#define MII_BMCR		0
#define MII_BMSR		1
#define MII_ADVERTISE		4
#define BMCR_RESET		0x8000
#define BMCR_ANENABLE		0x1000
#define BMCR_ANRESTART		0x0200
#define BMSR_LSTATUS		0x0004
#define BMSR_10HALF		0x0800
#define BMSR_10FULL		0x1000
#define BMSR_100HALF		0x2000
#define BMSR_100FULL		0x4000
#define ADVERTISE_ALL		0x01E0
#define ADVERTISE_CSMA		0x0001

#define ASIX_RX_MAX		2048
/* 1514-byte frame, 4-byte header, and one 4-byte empty-header pad word when
 * the transfer would otherwise end on a max-packet boundary. */
#define ASIX_TX_MAX		(1514 + 8)


struct asix_dev {
	int present;
	int chip_ready;
	int link;
	int ext_phy;
	const char *model;
	unsigned int ctrl;
	unsigned int addr;
	unsigned int mps;
	unsigned int port;
	int low;
	unsigned int ep_in, ep_in_mps;
	unsigned int ep_out, ep_out_mps;
	unsigned int phy;
	unsigned char mac[6];
};

struct asix_id {
	unsigned short vendor;
	unsigned short product;
	int ext_phy;
	const char *model;
};

/* The D-Link DUB-E100 revision B1 carries an AX88772 with an external PHY
 * (its two vendor IDs are the same hardware).  The ASIX-branded parts use
 * the embedded PHY. */
static const struct asix_id asix_ids[] = {
	{ 0x0B95, 0x7720, 0, "ASIX AX88772" },
	{ 0x0B95, 0x772A, 0, "ASIX AX88772A" },
	{ 0x0B95, 0x772B, 0, "ASIX AX88772B" },
	{ 0x07D1, 0x3C05, 1, "D-Link DUB-E100" },
	{ 0x2001, 0x3C05, 1, "D-Link DUB-E100" },
};

static struct asix_dev dev;
/* The two DMA buffers live in one page-allocated lowmem page (fits both,
 * 64-byte aligned), keeping ~3.5 KB out of the kernel BSS. */
static unsigned char *rx_buf;
static unsigned char *tx_buf;
static unsigned int rx_pos, rx_end;



/* Sleeps inside a sleepable bus scan (the probe runs there); busy-waits
 * in the netdev paths, which may run with interrupts off. */
static void delay_ms(unsigned int ms)
{
	usb_delay_ms(ms);
}

static int read_cmd(unsigned char cmd, unsigned short value,
		    unsigned short index, void *buf, unsigned int len)
{
	int n = usb_control_in(dev.ctrl, dev.addr, dev.mps, dev.low,
			       0xC0, cmd, value, index, (unsigned char *)buf,
			       len);
	return n == (int)len ? 0 : -1;
}

static int write_cmd(unsigned char cmd, unsigned short value,
		     unsigned short index, const void *buf, unsigned int len)
{
	if (len) {
		int n = usb_control_out_data(dev.ctrl, dev.addr, dev.mps,
					     dev.low, 0x40, cmd, value, index,
					     (const unsigned char *)buf, len);
		return n < 0 ? -1 : 0;
	}
	return usb_control_out(dev.ctrl, dev.addr, dev.mps, dev.low,
			       0x40, cmd, value, index) < 0 ? -1 : 0;
}

/* The chip's internal host controller arbitrates the MII bus: Linux hangs
 * SET_SW_MII off AX_CMD_STATMNGSTS_REG's host-enable bit before every MDIO
 * cycle.  Best effort here, so a clone that does not report the bit still
 * gets the old behaviour. */
static void mdio_host_enable(void)
{
	unsigned char st;
	unsigned int i;

	for (i = 0; i < 30; i++) {
		if (write_cmd(AX_CMD_SET_SW_MII, 0, 0, 0, 0) < 0)
			return;
		delay_ms(1);
		if (read_cmd(AX_CMD_STATMNGSTS_REG, 0, 0, &st, 1) < 0)
			continue;
		if (st & AX_HOST_EN)
			return;
	}
}

static int mdio_read(unsigned int loc)
{
	unsigned char b[2];

	mdio_host_enable();
	if (read_cmd(AX_CMD_READ_MII_REG, (unsigned short)dev.phy,
		     (unsigned short)loc, b, 2) < 0) {
		write_cmd(AX_CMD_SET_HW_MII, 0, 0, 0, 0);
		return -1;
	}
	write_cmd(AX_CMD_SET_HW_MII, 0, 0, 0, 0);
	return (int)((unsigned int)b[0] | ((unsigned int)b[1] << 8));
}

static void mdio_write(unsigned int loc, unsigned int val)
{
	unsigned char b[2];

	b[0] = (unsigned char)(val & 0xFF);
	b[1] = (unsigned char)((val >> 8) & 0xFF);
	mdio_host_enable();
	write_cmd(AX_CMD_WRITE_MII_REG, (unsigned short)dev.phy,
		  (unsigned short)loc, b, 2);
	write_cmd(AX_CMD_SET_HW_MII, 0, 0, 0, 0);
}

/* Medium mode for the duplex/speed the PHY reports in BMSR.  The MAC must
 * match the negotiated result: a link that comes up at 10 Mb/s or half duplex
 * would otherwise clock the frames at the 100/full default. */
static unsigned int medium_from_bmsr(int bmsr)
{
	unsigned int m = AX_MEDIUM_AC | AX_MEDIUM_RE |
			 AX_MEDIUM_RFC | AX_MEDIUM_TFC;

	if (bmsr & BMSR_100FULL)
		m |= AX_MEDIUM_FD | AX_MEDIUM_PS;
	else if (bmsr & BMSR_100HALF)
		m |= AX_MEDIUM_PS;
	else if (bmsr & BMSR_10FULL)
		m |= AX_MEDIUM_FD;
	return m;
}

static int chip_init(void)
{
	unsigned char b[2];
	unsigned int phy, rx_ctl, i, ext;
	int bmcr;

	dev.chip_ready = 0;
	dev.link = 0;

	if (write_cmd(AX_CMD_WRITE_GPIOS,
		      AX_GPIO_RSE | AX_GPIO_GPO_2 | AX_GPIO_GPO2EN,
		      0, 0, 0) < 0)
		return -1;
	delay_ms(5);

	if (read_cmd(AX_CMD_READ_PHY_ID, 0, 0, b, 2) < 0)
		return -1;
	phy = b[1];
	dev.phy = phy;
	ext = (phy & 0x1F) != 0x10;

	if (write_cmd(AX_CMD_SW_PHY_SELECT, ext ? 0 : 1, 0, 0, 0) < 0)
		return -1;

	if (dev.ext_phy && ext) {
		/* External PHY (D-Link DUB-E100): keep the embedded PHY
		 * powered down and leave the external reset released, the
		 * same branch as Linux's ax88772_hw_reset().  Bringing the
		 * embedded PHY up here would take over the MDIO bus. */
		if (write_cmd(AX_CMD_SW_RESET, AX_SWRESET_IPPD | AX_SWRESET_PRL,
			      0, 0, 0) < 0)
			return -1;
		delay_ms(150);
	} else {
		if (write_cmd(AX_CMD_SW_RESET, AX_SWRESET_IPPD | AX_SWRESET_PRL,
			      0, 0, 0) < 0)
			return -1;
		delay_ms(150);
		if (write_cmd(AX_CMD_SW_RESET, AX_SWRESET_CLEAR, 0, 0, 0) < 0)
			return -1;
		delay_ms(150);
		if (ext)
			write_cmd(AX_CMD_SW_RESET, AX_SWRESET_PRTE, 0, 0, 0);
		else
			write_cmd(AX_CMD_SW_RESET, AX_SWRESET_IPRL, 0, 0, 0);
		delay_ms(150);
	}

	if (read_cmd(AX_CMD_READ_RX_CTL, 0, 0, b, 2) < 0)
		return -1;
	rx_ctl = (unsigned int)b[0] | ((unsigned int)b[1] << 8);
	(void)rx_ctl;
	if (write_cmd(AX_CMD_WRITE_RX_CTL, 0, 0, 0, 0) < 0)
		return -1;

	if (read_cmd(AX_CMD_READ_NODE_ID, 0, 0, dev.mac, 6) < 0)
		return -1;

	/* PHY reset and 10/100 autonegotiation.  A PHY may take up to 500 ms
	 * to clear BMCR.RESET, so poll it; starting autonegotiation while the
	 * reset is still running leaves the advertise register unwritten. */
	mdio_write(MII_BMCR, BMCR_RESET);
	for (i = 0; i < 100; i++) {
		bmcr = mdio_read(MII_BMCR);
		if (bmcr >= 0 && !(bmcr & BMCR_RESET))
			break;
		delay_ms(5);
	}
	mdio_write(MII_ADVERTISE, ADVERTISE_ALL | ADVERTISE_CSMA);
	bmcr = mdio_read(MII_BMCR);
	if (bmcr >= 0 && (bmcr & BMCR_ANENABLE))
		mdio_write(MII_BMCR, (unsigned int)bmcr | BMCR_ANRESTART);

	if (write_cmd(AX_CMD_WRITE_MEDIUM_MODE, AX88772_MEDIUM_DEFAULT,
		      0, 0, 0) < 0)
		return -1;
	if (write_cmd(AX_CMD_WRITE_IPG0,
		      AX88772_IPG0_DEFAULT | AX88772_IPG1_DEFAULT,
		      AX88772_IPG2_DEFAULT, 0, 0) < 0)
		return -1;
	if (write_cmd(AX_CMD_WRITE_RX_CTL, AX_DEFAULT_RX_CTL,
		      0, 0, 0) < 0)
		return -1;
	if (write_cmd(AX_CMD_WRITE_NODE_ID, 0, 0, dev.mac, 6) < 0)
		return -1;

	/* Wait for the PHY link, but do not fail the NIC if no cable is
	 * plugged in yet: dhcp/netinfo can retry later.  The probe runs in the
	 * boot USB scan, which is not preemptible, so the wait is bounded to
	 * two seconds (a cold 100BASE-TX autonegotiation takes about that
	 * long).  This is the only automatic sample: netinfo re-reads the PHY
	 * and netreset re-runs chip_init. */
	for (i = 0; i < 40; i++) {
		int st = mdio_read(MII_BMSR);
		if (st >= 0 && (st & BMSR_LSTATUS)) {
			dev.link = 1;
			/* The MAC follows the negotiated duplex/speed. */
			write_cmd(AX_CMD_WRITE_MEDIUM_MODE,
				  medium_from_bmsr(st), 0, 0, 0);
			break;
		}
		delay_ms(50);
	}

	dev.chip_ready = 1;
	return 0;
}

static void put_mac(void)
{
	unsigned int i;

	for (i = 0; i < 6; i++) {
		static const char hex[] = "0123456789ABCDEF";
		if (i)
			io_putchar(':');
		io_putchar(hex[(dev.mac[i] >> 4) & 0xF]);
		io_putchar(hex[dev.mac[i] & 0xF]);
	}
}

static int net_init(void)
{
	if (!dev.present || !rx_buf)
		return -1;
	if (!dev.chip_ready && chip_init() < 0)
		return -1;
	return 0;
}

static void net_get_mac(unsigned char mac[6])
{
	unsigned int i;

	for (i = 0; i < 6; i++)
		mac[i] = dev.mac[i];
}

static int net_rx(unsigned char *buf, unsigned int maxlen)
{
	unsigned int hdr, len, i;
	int n;

	if (!dev.present || !rx_buf)
		return -1;

	for (;;) {
		if (rx_pos < rx_end) {
			if (rx_pos + 4 > rx_end) {
				rx_pos = rx_end;
				return -1;
			}
			hdr = (unsigned int)rx_buf[rx_pos] |
			      ((unsigned int)rx_buf[rx_pos + 1] << 8) |
			      ((unsigned int)rx_buf[rx_pos + 2] << 16) |
			      ((unsigned int)rx_buf[rx_pos + 3] << 24);
			len = hdr & 0x7FF;
			if (((~hdr >> 16) & 0x7FF) != len ||
			    len < 14 || len > maxlen ||
			    rx_pos + 4 + len > rx_end) {
				rx_pos = rx_end;
				return -1;
			}
			for (i = 0; i < len; i++)
				buf[i] = rx_buf[rx_pos + 4 + i];
			rx_pos += 4 + ((len + 1) & ~1u);
			return (int)len;
		}

		n = usb_bulk_in(dev.ctrl, dev.addr, dev.ep_in,
				dev.ep_in_mps, rx_buf, ASIX_RX_MAX);
		if (n <= 0)
			return -1;
		rx_pos = 0;
		rx_end = (unsigned int)n;
	}
}

static int net_tx(const unsigned char *buf, unsigned int len)
{
	unsigned int hdr, total, mps;

	if (!dev.present || len > 1514)
		return -1;
	hdr = len | ((~len & 0xFFFF) << 16);
	tx_buf[0] = (unsigned char)(hdr & 0xFF);
	tx_buf[1] = (unsigned char)((hdr >> 8) & 0xFF);
	tx_buf[2] = (unsigned char)((hdr >> 16) & 0xFF);
	tx_buf[3] = (unsigned char)((hdr >> 24) & 0xFF);
	{
		unsigned int i;
		for (i = 0; i < len; i++)
			tx_buf[4 + i] = buf[i];
	}
	total = len + 4;

	/* A transfer that ends exactly on a max-packet boundary would need a
	 * zero-length packet as its terminator.  The AX88772 frames by the
	 * 4-byte header length instead (Linux's asix_tx_fixup pads the same
	 * way): append an empty header word so the transfer is short. */
	mps = dev.ep_out_mps ? dev.ep_out_mps : 64;
	if (total % mps == 0) {
		tx_buf[total + 0] = 0x00;
		tx_buf[total + 1] = 0x00;
		tx_buf[total + 2] = 0xFF;
		tx_buf[total + 3] = 0xFF;
		total += 4;
	}

	return usb_bulk_out(dev.ctrl, dev.addr, dev.ep_out,
			    dev.ep_out_mps, tx_buf, total, 1) == 0 ? 0 : -1;
}

static void net_print_info(void)
{
	int st;

	io_putstr(dev.model ? dev.model : "ASIX AX88772");
	io_putstr(" USB 2.0 Ethernet\n");
	io_putstr("  MAC ");
	put_mac();
	io_putstr("\n");
	st = dev.phy ? mdio_read(MII_BMSR) : -1;
	dev.link = st >= 0 && (st & BMSR_LSTATUS);
	if (!dev.link) {
		io_putstr("  link down\n");
	} else if (st & BMSR_100FULL) {
		io_putstr("  link up, 100 Mbit full duplex\n");
	} else if (st & BMSR_100HALF) {
		io_putstr("  link up, 100 Mbit half duplex\n");
	} else if (st & BMSR_10FULL) {
		io_putstr("  link up, 10 Mbit full duplex\n");
	} else {
		io_putstr("  link up, 10 Mbit half duplex\n");
	}
}

/* Probe-time link state (chip_init samples the PHY for one second): the boot
 * network policy prefers this link over the saved WiFi network.  Do not read
 * the PHY here: link_up() is called from the boot context after the desktop
 * is up, and an MDIO cycle at that point (control transfers interleaved with
 * the armed HID interrupt endpoints) wedged the xHCI controller, stopping
 * the PIT.  `netinfo`/`netreset` refresh the state instead. */
static int net_link_up(void)
{
	return dev.present && dev.chip_ready && dev.link;
}

static void net_reset(void)
{
	rx_pos = 0;
	rx_end = 0;
	dev.chip_ready = 0;
	if (dev.present)
		chip_init();
}

static const unsigned char asix_default_ip[4] = { 192, 168, 50, 2 };
static const unsigned char asix_default_mask[4] = { 255, 255, 255, 0 };

const struct netdev asix_netdev = {
	"asix",
	"AX88772 USB 2.0 Ethernet",
	net_init,
	net_get_mac,
	net_rx,
	net_tx,
	net_print_info,
	0,
	0,
	net_reset,
	0,
	0,
	asix_default_ip,
	asix_default_mask,
	0,
	0,
	net_link_up,
};

/* Read and parse the configuration descriptor.  The AX88772 has one
 * vendor-specific interface with a bulk IN and a bulk OUT endpoint. */
static int asix_config(void)
{
	unsigned char cfg[128];
	unsigned int total, i, config_value = 0;
	unsigned int ep_in = 0, ep_out = 0, ep_in_mps = 0, ep_out_mps = 0;

	if (usb_control_in(dev.ctrl, dev.addr, dev.mps, dev.low,
			   0x80, 0x06, 0x0200, 0, cfg, 9) < 0)
		return -1;
	total = (unsigned int)cfg[2] | ((unsigned int)cfg[3] << 8);
	if (total < 9)
		return -1;
	if (total > sizeof(cfg))
		total = sizeof(cfg);
	if (usb_control_in(dev.ctrl, dev.addr, dev.mps, dev.low,
			   0x80, 0x06, 0x0200, 0, cfg, total) < 0)
		return -1;

	config_value = cfg[5];
	i = 0;
	while (i + 2 <= total) {
		unsigned int blen = cfg[i];
		unsigned int btype = cfg[i + 1];

		if (blen < 2 || i + blen > total)
			break;
		if (btype == 0x05 && blen >= 7) {
			unsigned int epa = cfg[i + 2];
			unsigned int attr = cfg[i + 3] & 3u;
			unsigned int mps = ((unsigned int)cfg[i + 4] |
					    ((unsigned int)cfg[i + 5] << 8)) &
					   0x7FFu;

			if (attr == 2) {
				if (epa & 0x80) {
					ep_in = epa & 0x0F;
					ep_in_mps = mps;
				} else {
					ep_out = epa & 0x0F;
					ep_out_mps = mps;
				}
			}
		}
		i += blen;
	}

	if (!ep_in || !ep_out || !config_value)
		return -1;
	if (usb_control_out(dev.ctrl, dev.addr, dev.mps, dev.low,
			    0x00, 0x09, (unsigned short)config_value, 0) < 0)
		return -1;

	dev.ep_in = ep_in;
	dev.ep_in_mps = ep_in_mps ? ep_in_mps : 64;
	dev.ep_out = ep_out;
	dev.ep_out_mps = ep_out_mps ? ep_out_mps : 64;
	return 0;
}

static int device_probe(unsigned int ctrl, unsigned int addr,
			unsigned int mps, int low_speed, unsigned int port,
			unsigned int vendor, unsigned int product)
{
	const struct asix_id *id = 0;
	unsigned int i;

	for (i = 0; i < sizeof(asix_ids) / sizeof(asix_ids[0]); i++) {
		if (asix_ids[i].vendor == vendor &&
		    asix_ids[i].product == product) {
			id = &asix_ids[i];
			break;
		}
	}
	if (!id)
		return 0;

	usb_client_claim_device(ctrl, addr);
	dev.ctrl = ctrl;
	dev.addr = addr;
	dev.mps = mps;
	dev.low = low_speed;
	dev.port = port;
	dev.present = 1;
	dev.chip_ready = 0;
	dev.ext_phy = id->ext_phy;
	dev.model = id->model;
	rx_pos = rx_end = 0;

	if (asix_config() < 0) {
		dev.present = 0;
		return 0;
	}
	if (chip_init() < 0) {
		dev.present = 0;
		return 0;
	}

	netdev_hotplug();
	return 1;
}

void asix_register(void)
{
	unsigned int p = mm_alloc_page();

	if (!p)
		return;
	rx_buf = (unsigned char *)p;
	tx_buf = rx_buf + ASIX_RX_MAX;
	usb_register_device_probe(device_probe);
}
