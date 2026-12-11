/* Automatic link policy: keep the best usable connection without asking.
 *
 * A present wired NIC is preferred whenever its cable reports link, and the
 * saved WiFi networks are joined when no cable is up.  The policy reacts to
 * plug/unplug events at run time, not just at boot: a cable plugged in after
 * boot (or a USB dongle appearing) switches to Ethernet and runs DHCP, and an
 * unplugged cable falls back to WiFi.  It runs from the kworker's
 * housekeeping and never blocks -- DHCP runs in a short-lived kernel thread
 * and the WiFi supplicant in its own process, because a 4 s network wait in
 * the kworker would freeze input and the window flushing.
 *
 * A manual choice (Settings, `netdev`, `wifi connect`) pauses automation
 * until the next Ethernet link edge; a manual `wifi disconnect` only stops
 * automatic WiFi joins, and `netmgr auto off` disables it until reboot.  See
 * AGENTS.md and docs/network.html. */

#include "netmgr.h"
#include "io.h"
#include "netdev.h"
#include "process.h"
#include "serial.h"
#include "spinlock.h"
#include "sys_net.h"
#include "timer.h"
#include "vfs.h"
#include "wifi.h"
#include "wifi_cfg.h"

/* Poll cadence.  A cable must read up (or down) for two polls in a row before
 * it counts: autonegotiation and a USB port reset report brief transients. */
#define NETMGR_POLL_MS           1000
#define NETMGR_LINK_POLLS        2

/* Saved-network retries while nothing is connected.  Only attempted when
 * /data/WIFI.CFG exists; every wired link edge restarts the fast retry. */
#define NETMGR_WIFI_RETRY_MS     15000
#define NETMGR_WIFI_RETRY_MAX_MS 120000

/* DHCP attempts per wired link session and the gap between them. */
#define NETMGR_DHCP_RETRY_MS     8000
#define NETMGR_DHCP_TRIES        2

static int started;
static int auto_on = 1;
static int paused;              /* manual NIC choice: hands off */
static int wifi_off;            /* user disconnected WiFi: no auto join */
static unsigned int poll_at;

static const struct netdev *wired;   /* stable link-up wired NIC, or NULL */
static int up_streak, down_streak;

static unsigned int wifi_pid;        /* saved-network helper, 0 = none */
static unsigned int wifi_at;         /* next attempt tick */
static unsigned int wifi_backoff = NETMGR_WIFI_RETRY_MS;

static unsigned int dhcp_pid;        /* DHCP thread, 0 = none */
static int dhcp_ok;                  /* thread result: 1 lease, -1 failed */
static int dhcp_done;                /* this link session has an address */
static unsigned int dhcp_tries;
static unsigned int dhcp_at;         /* next attempt tick */

static void nm_puts(const char *s)
{
	serial_puts(SERIAL_COM1, "netmgr: ");
	serial_puts(SERIAL_COM1, s);
	serial_puts(SERIAL_COM1, "\n");
}

static void nm_dev(const char *what, const char *name)
{
	serial_puts(SERIAL_COM1, "netmgr: ");
	serial_puts(SERIAL_COM1, what);
	serial_puts(SERIAL_COM1, " ");
	serial_puts(SERIAL_COM1, name);
	serial_puts(SERIAL_COM1, "\n");
}

static int due(unsigned int when)
{
	return (int)(get_ticks_ms() - when) >= 0;
}

/* Only a saved-network list makes an automatic join possible; a board with no
 * /data or no configured WiFi is left alone. */
static int have_saved_networks(void)
{
	unsigned int size = 0;
	int is_dir = 0;

	return vfs_stat(WIFI_CRED_PATH, &size, &is_dir) == 0 &&
	       !is_dir && size > 0;
}

static unsigned int wifi_helper_start(void)
{
	struct vfs_file f;
	struct vfs_mount *m = 0;
	int pid;

	if (vfs_load_file("/ramfs/bin/wifi", &f, &m) != 0)
		return 0;
	/* Detached root process: the helper runs the scan and WPA2 handshake
	 * itself and starts the background rekey keeper. */
	pid = process_create_user_full("wifi", f.data, f.size, "autoconnect",
				       "/", 0, 0, 0);
	vfs_release_file(m, &f);
	return pid > 0 ? (unsigned int)pid : 0;
}

/* DHCP runs in its own kernel thread: the kworker must keep polling input and
 * flushing the window manager while the client waits for a server.
 * sys_dhcp_run() pauses the BKL and enables interrupts for its waits and
 * leaves them off like a syscall return, so restore this thread's own flag
 * before it returns to the scheduler. */
static void dhcp_thread(void)
{
	unsigned int flags = spin_irq_save_disable();

	dhcp_ok = sys_dhcp_run(4000) == 0 ? 1 : -1;
	spin_irq_restore(flags);
}

static void dhcp_start(void)
{
	int pid;

	if (dhcp_pid)
		return;
	dhcp_ok = 0;
	dhcp_tries++;
	pid = process_create_root("netdhcp", dhcp_thread);
	if (pid <= 0) {
		nm_puts("dhcp: no process slot");
		dhcp_tries = NETMGR_DHCP_TRIES;
		dhcp_done = 1;
		return;
	}
	dhcp_pid = (unsigned int)pid;
	nm_puts("dhcp requested");
}

/* A stable wired link: switch to it and configure the address. */
static void wired_up(const struct netdev *nd, int changed)
{
	const struct netdev *act;

	if (changed) {
		/* A cable event ends a manual selection's hold. */
		paused = 0;
		dhcp_done = 0;
		dhcp_tries = 0;
		dhcp_at = 0;
		wifi_backoff = NETMGR_WIFI_RETRY_MS;
	}
	if (!auto_on || paused)
		return;
	act = netdev_active();
	if (act != nd) {
		/* netdev_select() refuses while a TCP client or a raw command
		 * owns the receiver; keep the current link and retry. */
		if (netdev_select(nd->name) != 0)
			return;
		nm_dev("switched to", nd->name);
		if (act == &wifi_netdev)
			wifi_disconnect_link();
		dhcp_done = 0;
		dhcp_tries = 0;
		dhcp_at = 0;
	}
	if (!dhcp_done && !dhcp_pid && due(dhcp_at))
		dhcp_start();
}

static void nm_step(void)
{
	const struct netdev *wl;
	unsigned int now = get_ticks_ms();

	/* Reap finished jobs. */
	if (dhcp_pid && !process_is_alive(dhcp_pid)) {
		dhcp_pid = 0;
		if (dhcp_ok > 0) {
			dhcp_done = 1;
			nm_puts("dhcp done");
		} else if (dhcp_tries < NETMGR_DHCP_TRIES) {
			dhcp_at = now + NETMGR_DHCP_RETRY_MS;
			nm_puts("dhcp failed, retrying");
		} else {
			/* Keep the static/default address like a boot without
			 * a server; the next link edge tries again. */
			dhcp_done = 1;
			nm_puts("dhcp failed");
		}
	}
	if (wifi_pid && !process_is_alive(wifi_pid)) {
		wifi_pid = 0;
		if (netdev_link(&wifi_netdev)) {
			wifi_backoff = NETMGR_WIFI_RETRY_MS;
			nm_puts("wifi connected");
		} else if (!wired && auto_on && !paused && !wifi_off) {
			unsigned int next = wifi_backoff * 2;

			wifi_at = now + wifi_backoff;
			if (next > NETMGR_WIFI_RETRY_MAX_MS)
				next = NETMGR_WIFI_RETRY_MAX_MS;
			wifi_backoff = next;
			nm_puts("wifi: nothing joined, will retry");
		}
	}

	/* Debounce the wired link. */
	wl = netdev_wired_link();
	if (wl) {
		if (up_streak < NETMGR_LINK_POLLS)
			up_streak++;
		down_streak = 0;
	} else {
		if (down_streak < NETMGR_LINK_POLLS)
			down_streak++;
		up_streak = 0;
	}

	if (wl && up_streak >= NETMGR_LINK_POLLS) {
		int changed = 0;

		if (wired != wl) {
			changed = 1;
			if (!wired) {
				nm_dev("ethernet link up:", wl->name);
				wifi_at = 0;
			} else {
				nm_dev("ethernet now:", wl->name);
			}
			wired = wl;
		}
		wired_up(wl, changed);
		return;
	}

	if (!wl && wired && down_streak >= NETMGR_LINK_POLLS) {
		wired = 0;
		dhcp_done = 0;
		dhcp_tries = 0;
		dhcp_at = 0;
		wifi_backoff = NETMGR_WIFI_RETRY_MS;
		wifi_at = 0;              /* fall back at once */
		nm_puts("ethernet link down");
	}
	if (wl || (wired && down_streak < NETMGR_LINK_POLLS))
		return;

	/* No wired link: keep a working WiFi link, else join a saved network. */
	if (!auto_on || paused || wifi_off)
		return;
	{
		const struct netdev *act = netdev_active();

		if (act == &wifi_netdev && netdev_link(act)) {
			wifi_backoff = NETMGR_WIFI_RETRY_MS;
			return;
		}
	}
	if (wifi_pid || !due(wifi_at))
		return;
	if (!have_saved_networks()) {
		/* /data may appear with a USB volume later: look again, but
		 * not on every poll. */
		wifi_at = now + NETMGR_WIFI_RETRY_MAX_MS;
		return;
	}
	wifi_pid = wifi_helper_start();
	if (wifi_pid) {
		nm_puts("wifi: trying saved networks");
	} else {
		wifi_at = now + NETMGR_WIFI_RETRY_MAX_MS;
		nm_puts("wifi: cannot start the helper");
	}
}

void netmgr_start(int dhcp_ran)
{
	if (started)
		return;
	started = 1;
	if (dhcp_ran) {
		/* The boot DHCP (or a retained kexec configuration) already
		 * configured the link that is up now.  Seed the state so it
		 * is not treated as a fresh cable event. */
		dhcp_done = 1;
		dhcp_tries = NETMGR_DHCP_TRIES;
		up_streak = NETMGR_LINK_POLLS;
		wired = netdev_wired_link();
	} else {
		dhcp_done = 0;
		dhcp_tries = 0;
		up_streak = 0;
	}
	wifi_at = 0;
	poll_at = 0;
	nm_step();
}

void netmgr_poll(void)
{
	unsigned int now;

	if (!started)
		return;
	now = get_ticks_ms();
	if ((int)(now - poll_at) < 0)
		return;
	poll_at = now + NETMGR_POLL_MS;
	nm_step();
}

void netmgr_note_manual(void)
{
	if (!started)
		return;
	/* A manual NIC pick or a manual WiFi join: hands off until the next
	 * cable edge, and WiFi may be tried again once automation resumes. */
	wifi_off = 0;
	if (paused)
		return;
	paused = 1;
	nm_puts("manual selection, auto paused");
}

/* The user disconnected WiFi: never rejoin a saved network behind their back.
 * The Ethernet preference above stays active (a manual disconnect must not
 * keep the board off a working cable).  Cleared by a manual WiFi join, by
 * `netmgr auto on` and by reboot, not by a cable edge. */
void netmgr_note_wifi_off(void)
{
	if (!started || wifi_off)
		return;
	wifi_off = 1;
	nm_puts("wifi disconnected by hand, automatic join off");
}

int netmgr_auto_allowed(void)
{
	return auto_on && !paused && !wifi_off;
}

static void print_dev(const char *label, const struct netdev *nd)
{
	io_putstr("netmgr: ");
	io_putstr(label);
	if (nd) {
		io_putstr(nd->name);
		io_putstr(netdev_link(nd) ? " (link up)" : " (link down)");
	} else {
		io_putstr("none");
	}
	io_putstr("\n");
}

void program_netmgr_main(const char *arg)
{
	const char *a = arg;

	while (a && (*a == ' ' || *a == '\t'))
		a++;
	if (a && a[0] == 'a' && a[1] == 'u' && a[2] == 't' && a[3] == 'o' &&
	    (!a[4] || a[4] == ' ' || a[4] == '\t')) {
		a += 4;
		while (*a == ' ' || *a == '\t')
			a++;
		if (a[0] == 'o' && a[1] == 'n' && !a[2]) {
			auto_on = 1;
			paused = 0;
			wifi_off = 0;
			io_putstr("netmgr: automatic linking on\n");
			poll_at = 0;
			netmgr_poll();
		} else if (a[0] == 'o' && a[1] == 'f' && a[2] == 'f' &&
			   !a[3]) {
			auto_on = 0;
			io_putstr("netmgr: automatic linking off\n");
		} else {
			io_putstr("usage: netmgr [auto on|off]\n");
		}
		return;
	}

	io_putstr("netmgr: automatic linking ");
	io_putstr(auto_on ? "on" : "off");
	io_putstr(paused ? ", paused by a manual selection" : "");
	io_putstr(wifi_off ? ", WiFi auto-join off" : "");
	io_putstr("\n");
	print_dev("active  ", netdev_active());
	print_dev("wired   ", netdev_wired_link());
	print_dev("wifi    ", &wifi_netdev);
	io_putstr("netmgr: dhcp ");
	io_putstr(dhcp_done ? "done" : "pending");
	io_putstr(dhcp_pid ? " (running)\n" : "\n");
}
