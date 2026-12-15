/* NIC driver registry: see netdev.h. */

#include "netdev.h"
#include "asix.h"
#include "e100.h"
#include "e1000e.h"
#include "io.h"
#include "ne2000.h"
#include "net.h"
#include "netmgr.h"
#include "process.h"
#include "r8168.h"
#include "rndis.h"
#include "tcp.h"
#include "3c900.h"
#include "via_rhine.h"
#include "wifi.h"
#include "wifi_fw.h"
static const struct netdev *const netdev_drivers[] = {
	/* e1000e is the active test NIC; the ASIX is kept as the management
	 * link by netdev_mgmt() even while e1000e is active. */
	&e1000e_netdev,
	&r8168_netdev,
	&e100_netdev,
	&via_rhine_netdev,
	&c900_netdev,
	&ne2000_netdev,
	&asix_netdev,
	&rndis_netdev,
	/* Last: it only wins when nothing wired is present, and its link is
	 * down until `wifi connect` (boot DHCP checks link_up). */
	&wifi_netdev,
};

static const struct netdev *active;
static int probed;
static unsigned int busy;
static unsigned int owner_pid;   /* process that took the NIC (busy > 0) */

/* One bit per netdev_drivers[] entry, set when that driver's init() succeeded
 * (boot probe, manual select, USB hotplug or the Settings device list).  The
 * automatic link policy lists candidates from here instead of re-probing
 * absent hardware. */
static unsigned int present_mask;

static int nd_slot(const struct netdev *nd)
{
	unsigned int i;

	for (i = 0; i < sizeof(netdev_drivers) / sizeof(netdev_drivers[0]);
	     i++) {
		if (netdev_drivers[i] == nd)
			return (int)i;
	}
	return -1;
}

void netdev_note_present(const struct netdev *nd)
{
	int i = nd_slot(nd);

	if (i >= 0)
		present_mask |= 1u << i;
}

int netdev_present(const struct netdev *nd)
{
	int i = nd_slot(nd);

	return i >= 0 && (present_mask & (1u << i)) != 0;
}

const struct netdev *netdev_wired_link(void)
{
	unsigned int i;

	for (i = 0; i < sizeof(netdev_drivers) / sizeof(netdev_drivers[0]);
	     i++) {
		const struct netdev *nd = netdev_drivers[i];

		/* WiFi is the fallback: its link_up() is the association
		 * state, not a cable. */
		if (nd == &wifi_netdev)
			continue;
		if (!(present_mask & (1u << i)))
			continue;
		if (netdev_link(nd))
			return nd;
	}
	return 0;
}

/* Shared receive scratch: see netdev.h.  One buffer, reused by every protocol
 * that polls frames (they never run at the same time: the NIC is owned by one
 * command via netdev_acquire()). */
static unsigned char rx_scratch[NETDEV_FRAME_MAX];

/* Kernel-wide frame byte counters behind SYS_NET_INFO; every driver feeds
 * them.  Only the Ethernet header and payload are counted, a failed send adds
 * nothing and a zero-length receive leaves them alone. */
static unsigned int rx_total, tx_total;

unsigned char *netdev_rx_scratch(void)
{
	return rx_scratch;
}

int netdev_rx_frame(const struct netdev *nd, unsigned char *buf,
		    unsigned int maxlen)
{
	int len;

	if (!nd || !nd->rx)
		return -1;
	len = nd->rx(buf, maxlen);
	if (len > 0)
		rx_total += (unsigned int)len;
	return len;
}

int netdev_tx_frame(const struct netdev *nd, const unsigned char *buf,
		    unsigned int len)
{
	int ret;

	if (!nd || !nd->tx)
		return -1;
	ret = nd->tx(buf, len);
	if (ret == 0)
		tx_total += len;
	return ret;
}

void netdev_byte_counters(unsigned int *rx, unsigned int *tx)
{
	if (rx)
		*rx = rx_total;
	if (tx)
		*tx = tx_total;
}

void netdev_acquire(void)
{
	if (busy == 0 && current_proc())
		owner_pid = current_proc()->pid;
	busy++;
}

void netdev_release(void)
{
	if (busy && --busy == 0)
		owner_pid = 0;
}

/* The process currently owning the NIC (0 when free), and a hard reset for
 * the reaper: a process killed while inside a net operation must not leave
 * the receiver owned forever (it would pause the kexec watcher). */
unsigned int netdev_owner(void)
{
	return owner_pid;
}

void netdev_release_all(void)
{
	busy = 0;
	owner_pid = 0;
}

int netdev_in_use(void)
{
	return busy != 0;
}

/* Apply the driver's link-local/static default when it becomes active.
 * The ASIX direct link uses 192.168.50.2/24; the e1000e keeps the router
 * subnet at 192.168.178.240. */
static void netdev_apply_defaults(const struct netdev *nd)
{
	if (nd && nd->default_ip)
		net_configure(nd->default_ip, nd->default_mask, 0);
}

const struct netdev *netdev_active(void)
{
	unsigned int i;

	if (!probed) {
		probed = 1;
		for (i = 0; i < sizeof(netdev_drivers) / sizeof(netdev_drivers[0]); i++) {
			if (netdev_drivers[i]->init() == 0) {
				active = netdev_drivers[i];
				netdev_note_present(active);
				netdev_apply_defaults(active);
				break;
			}
		}
	}
	return active;
}

unsigned int netdev_count(void)
{
	return sizeof(netdev_drivers) / sizeof(netdev_drivers[0]);
}

const struct netdev *netdev_at(unsigned int index)
{
	if (index >= netdev_count())
		return 0;
	return netdev_drivers[index];
}

int netdev_probed(void)
{
	return probed;
}

int netdev_link(const struct netdev *nd)
{
	if (!nd)
		return 0;
	if (!nd->link_up)
		return 1;
	return nd->link_up() ? 1 : 0;
}

/* The ASIX dongle is the direct management link when present.  Keeping
 * netlog/netkexec here lets the active driver be switched to e1000e for
 * testing without losing the netmon console or `make net-dev`. */
const struct netdev *netdev_mgmt(void)
{
	if (asix_netdev.init() == 0) {
		netdev_note_present(&asix_netdev);
		return &asix_netdev;
	}
	return netdev_active();
}

/* Called from a USB NIC probe after a successful hotplug enumeration.  The
 * boot-time probe caches a NULL result, so without this a dongle or phone
 * plugged in later would only be usable through `netdev <name>`. */
void netdev_hotplug(void)
{
	int asix = asix_netdev.init() == 0;
	int rndis = 0;

	if (asix) {
		netdev_note_present(&asix_netdev);
	} else {
		rndis = rndis_netdev.init() == 0;
		if (rndis)
			netdev_note_present(&rndis_netdev);
	}
	if (active || !probed)
		return;
	if (asix) {
		active = &asix_netdev;
		netdev_apply_defaults(active);
		return;
	}
	if (rndis) {
		active = &rndis_netdev;
		netdev_apply_defaults(active);
	}
}

/* Stop the NICs before kexec overwrites the kernel.  A still-running
 * receive ring can DMA into pages the new kernel has already reused. */
void netdev_shutdown(void)
{
	const struct netdev *mgmt = netdev_mgmt();
	const struct netdev *act = netdev_active();

	if (mgmt && mgmt->stop)
		mgmt->stop();
	if (act && act != mgmt && act->stop)
		act->stop();
	/* The WiFi card DMAs into its RX ring even when it is not the active
	 * netdev; stop it so the next kernel does not get its pages written. */
	if (act != &wifi_netdev && mgmt != &wifi_netdev)
		wifi_shutdown();
}

int netdev_get_mac(unsigned char mac[6])
{
	const struct netdev *nd = netdev_active();
	unsigned int i;

	if (!nd) {
		for (i = 0; i < 6; i++)
			mac[i] = 0;
		return -1;
	}
	nd->get_mac(mac);
	return 0;
}

static int name_eq(const char *a, const char *b)
{
	while (*a && *b) {
		if (*a != *b)
			return 0;
		a++;
		b++;
	}
	return *a == 0 && *b == 0;
}

int netdev_select(const char *name)
{
	unsigned int i;

	if (!name || !*name || busy || tcp_client_count() != 0)
		return -1;
	while (*name == ' ')
		name++;
	for (i = 0; i < sizeof(netdev_drivers) / sizeof(netdev_drivers[0]);
	     i++) {
		if (!name_eq(netdev_drivers[i]->name, name))
			continue;
		if (active == netdev_drivers[i]) {
			probed = 1;
			netdev_note_present(netdev_drivers[i]);
			return netdev_drivers[i]->init() == 0 ? 0 : -1;
		}
		if (netdev_drivers[i]->init() != 0)
			return -1;
		active = netdev_drivers[i];
		probed = 1;
		netdev_note_present(active);
		netdev_apply_defaults(active);
		return 0;
	}
	return -1;
}

const char *netdev_chip(const struct netdev *nd)
{
	if (nd == &wifi_netdev) {
		const char *c = wififw_chip_name();

		return c[0] != 'n' ? c : nd->chip;    /* "none" */
	}
	return nd->chip;
}

static void print_netdev(const char *label, const struct netdev *nd)
{
	io_putstr("netdev: ");
	io_putstr(label);
	io_putstr(nd->name);
	io_putstr(" (");
	io_putstr(netdev_chip(nd));
	io_putstr(")\n");
}

void program_netdev_main(const char *arg)
{
	const struct netdev *mgmt;

	if (arg && *arg) {
		while (*arg == ' ')
			arg++;
		if (netdev_select(arg) != 0) {
			io_putstr("netdev: cannot select '");
			io_putstr(arg);
			io_putstr("'\n");
			return;
		}
		/* An explicit choice suspends the automatic link policy until
		 * the next Ethernet link change (netmgr.c). */
		netmgr_note_manual();
	} else if (!netdev_active()) {
		io_putstr("netdev: no NIC\n");
		return;
	}

	print_netdev("active ", netdev_active());
	if (netdev_active()->print_info)
		netdev_active()->print_info();
	mgmt = netdev_mgmt();
	if (mgmt && mgmt != netdev_active())
		print_netdev("mgmt   ", mgmt);
	if (!(arg && *arg))
		io_putstr("netdev: use netdev asix|rndis|e1000e|r8168|e100|via_rhine|3c900|ne2000\n");
}
