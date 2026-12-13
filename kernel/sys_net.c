/* Network service for ring-3 commands (see syscall.h for the ABI).
 *
 * The stack (net.c/dns.c/tcp.c) and the NIC drivers stay in the kernel; user
 * commands get the configuration, the DNS/DHCP clients and the raw frame
 * paths, so the packet-level commands (ping, pong, netrecv, ...) port over
 * their existing frame code.
 *
 * Packet-level commands take an exclusive raw lease (netdev_acquire); the
 * background kexec watcher pauses while one owns the receiver, and the reaper
 * releases it if that process dies.  TCP clients do NOT take that lease: each
 * process may hold one client connection in tcp.c, and every stack syscall
 * drives the shared net_pump() so several apps can transfer concurrently.
 * Server listeners are shared too (tcp.c keeps one per port, up to
 * TCP_LISTEN_MAX), so telnetd, websrv and user servers run side by side; a
 * packet-level command kicks them and they re-listen when it releases the
 * NIC. */

#include "syscall.h"
#include "dhcp.h"
#include "dns.h"
#include "io.h"
#include "net.h"
#include "netcore.h"
#include "netdev.h"
#include "netkexec.h"
#include "netlog.h"
#include "netmgr.h"
#include "ntp.h"
#include "process.h"
#include "tcp.h"
#include "timer.h"
#include "wm.h"

/* We do not keep any accepted connection here: tcp.c owns the listener and
 * connection tables, and each process's selected connection handle lives in
 * its PCB (struct process.tcp_conn). */

/* Long waits inside the stack (ARP/DNS/DHCP/TCP) spin on get_ticks_ms(), so
 * they need interrupts: the syscall stub entered with them off, and a frozen
 * tick counter would never satisfy a deadline.  The netdev ownership already
 * serializes net users, so running with IRQs on (and being preempted) is
 * safe. */
static void net_enter(void)
{
	/* ARP/DNS/DHCP/TCP waits spin on the PIT and can take seconds.  Give
	 * the other CPU's syscalls (and the WM) the kernel while we wait; the
	 * NIC ownership still serializes every stack user. */
	bkl_pause();
	__asm__ volatile ("sti");
}

static void net_exit(void)
{
	__asm__ volatile ("cli");
	bkl_resume();
}

/* Shared listeners keep the BKL (net_pump requires it) but run with
 * interrupts on so ticks and preemption are not frozen while they wait. */
static void net_shared_enter(void)
{
	__asm__ volatile ("sti");
}

static void net_shared_exit(void)
{
	__asm__ volatile ("cli");
}

/* A packet-level command takes the raw receiver: FIN every accepted
 * connection and drop every listener, remembering the owners so their next
 * accept returns -4 and they re-listen after the raw command released the
 * NIC.  A live session is closed too -- a raw command cannot share the
 * receiver with it, and refusing would make every packet-level command
 * impossible to run from the remote shell. */
static void srv_kick(void)
{
	tcp_srv_kick_all();
}

static unsigned int caller_pid(void)
{
	return current_proc()->pid;
}

static int nd_name_eq(const char *a, const char *b)
{
	while (*a && *b) {
		if (*a != *b)
			return 0;
		a++;
		b++;
	}
	return *a == *b;
}

static void nd_copy_name(char *dst, unsigned int max, const char *src)
{
	unsigned int i;

	for (i = 0; src && src[i] && i + 1 < max; i++)
		dst[i] = src[i];
	dst[i] = '\0';
}

static unsigned int nd_kind(const struct netdev *nd)
{
	if (nd_name_eq(nd->name, "wifi"))
		return SYS_NETDEV_WIFI;
	if (nd_name_eq(nd->name, "rndis"))
		return SYS_NETDEV_USB;
	return SYS_NETDEV_WIRED;
}

/* Called from the scheduler's reap loop for every dead process. */
void sys_net_reap(unsigned int pid)
{
	tcp_srv_reap(pid);
	if (netdev_owner() == pid) {
		netdev_release_all();
		tcp_srv_reset();
	}
	tcp_client_reap(pid);
	dns_reap(pid);
	net_stack_reap(pid);
}

int sys_net_info(struct sys_netinfo *out)
{
	const struct netdev *nd;
	unsigned int i;

	for (i = 0; i < sizeof(*out); i++)
		((unsigned char *)out)[i] = 0;
	out->mirror_on = netlog_get_enabled() ? 1 : 0;
	netlog_get_host(out->mirror_host);

	/* The first SYS_NET_INFO may be the first NIC probe (the WM's top-bar
	 * poll runs before the boot DHCP on some boots).  Driver init waits on
	 * the PHY/USB with tick-based delays, so run it with interrupts on and
	 * the BKL released.  Once probed, this is just a cached lookup. */
	if (!netdev_probed()) {
		/* Not for the WM: its first top-bar poll comes before its first
		 * frame, and a NIC probe (PHY reset, USB control transfers) would
		 * hold that frame back.  kernel_main probes right after the WM
		 * starts and the WM polls again every second. */
		if (wm_server_is_wm())
			return 0;
		net_enter();
		nd = netdev_active();
		net_exit();
	} else {
		nd = netdev_active();
	}
	if (!nd)
		return 0;

	out->present = 1;
	if (nd->get_mac)
		nd->get_mac(out->mac);
	net_get_ip(out->ip);
	net_get_mask(out->mask);
	net_get_gateway(out->gw);
	net_get_dns(out->dns);
	for (i = 0; nd->name[i] && i + 1 < sizeof(out->name); i++)
		out->name[i] = nd->name[i];
	{
		const char *chip = netdev_chip(nd);

		for (i = 0; chip[i] && i + 1 < sizeof(out->chip); i++)
			out->chip[i] = chip[i];
	}
	out->link = (unsigned int)netdev_link(nd);
	netdev_byte_counters(&out->rx_bytes, &out->tx_bytes);
	return 1;
}

/* Probe every registered driver once and return the ones that are present.
 * The menu calls this when it opens, so a plain USB dongle or phone that was
 * not the boot-time active NIC still shows up.  Driver init() can wait on the
 * PHY/USB, so it runs with interrupts on and the BKL released. */
int sys_net_devlist(struct sys_netdev *out, unsigned int max)
{
	const struct netdev *act;
	unsigned int i, n = 0;

	if (!out || !max)
		return 0;
	net_enter();
	act = netdev_active();
	for (i = 0; i < netdev_count() && n < max; i++) {
		const struct netdev *nd = netdev_at(i);
		unsigned int j;
		int present;

		if (!nd)
			continue;
		present = (nd == act);
		if (!present && nd->init)
			present = nd->init() == 0;
		if (!present)
			continue;
		netdev_note_present(nd);

		for (j = 0; j < sizeof(out[n]); j++)
			((unsigned char *)&out[n])[j] = 0;
		nd_copy_name(out[n].name, sizeof(out[n].name), nd->name);
		nd_copy_name(out[n].chip, sizeof(out[n].chip), netdev_chip(nd));
		out[n].kind = nd_kind(nd);
		out[n].active = (nd == act);
		out[n].link = (unsigned int)(nd == act ? netdev_link(nd) :
					     (nd->link_up ? (nd->link_up() ? 1 : 0)
							  : 1));
		n++;
	}
	net_exit();
	return (int)n;
}

int sys_net_select(const char *name)
{
	int r;

	if (!name || !*name)
		return -1;
	net_enter();
	r = netdev_select(name);
	net_exit();
	if (r == 0)
		netmgr_note_manual();
	return r;
}

int sys_net_print_info(void)
{
	const struct netdev *nd = netdev_active();

	if (!nd || !nd->print_info || tcp_client_count() != 0)
		return -1;
	/* print_info reads the PHY via MDIC and can wait on the PHY/ME
	 * semaphore; the syscall stub entered with interrupts off. */
	net_enter();
	nd->print_info();
	net_exit();
	return 0;
}

/* The owner must be the caller: the syscall runs in its process context. */
static int owns_nic(void)
{
	return netdev_owner() == caller_pid();
}

int sys_net_acquire(void)
{
	if (owns_nic())
		return 0;
	/* Raw commands consume every frame, so they cannot coexist with a
	 * shared TCP client (whose data the pump must dispatch). */
	if (netdev_in_use() || tcp_client_count() != 0)
		return -1;
	/* telnetd and any user server listen from boot; their listeners (with
	 * live sessions) are dropped and told to re-listen rather than making
	 * every raw command fail for the whole uptime.  The FIN needs
	 * interrupts for its TX timeout, but the tables must stay protected by
	 * the BKL, so enable IRQs without dropping it. */
	net_shared_enter();
	srv_kick();
	net_shared_exit();
	netdev_acquire();
	return 0;
}

int sys_net_release(void)
{
	if (owns_nic())
		netdev_release();
	return 0;
}

int sys_net_mac(unsigned char mac[6])
{
	const struct netdev *nd = netdev_active();

	if (!nd || !nd->get_mac)
		return -1;
	nd->get_mac(mac);
	return 0;
}

void sys_net_get_ip(unsigned char ip[4])       { net_get_ip(ip); }
void sys_net_set_ip(const unsigned char ip[4]) { net_set_ip(ip); }
void sys_net_get_mask(unsigned char m[4])      { net_get_mask(m); }
void sys_net_get_gw(unsigned char gw[4])       { net_get_gateway(gw); }
void sys_net_get_dns(unsigned char d[4])       { net_get_dns(d); }
void sys_net_set_dns(const unsigned char d[4]) { net_set_dns(d); }

int sys_net_tx(const unsigned char *buf, unsigned int len)
{
	const struct netdev *nd = netdev_active();

	if (!nd || !owns_nic())
		return -1;
	return netdev_tx_frame(nd, buf, len);
}

int sys_net_rx(unsigned char *buf, unsigned int max)
{
	const struct netdev *nd = netdev_active();

	if (!nd || !owns_nic())
		return -1;
	return netdev_rx_frame(nd, buf, max);
}

void sys_net_decode(const unsigned char *buf, unsigned int len)
{
	net_decode_frame(buf, len);
}

/* The reply buffer is always a full frame (the callers carry one). */
int sys_net_reply(const unsigned char *in, unsigned int len, unsigned char *out)
{
	if (!owns_nic())
		return -1;
	return net_build_reply(in, len, out, NETDEV_FRAME_MAX);
}

int sys_net_loopback(int on)
{
	const struct netdev *nd = netdev_active();

	if (!nd || !nd->set_loopback)
		return -1;
	return nd->set_loopback(on);
}

int sys_net_regs(void)
{
	const struct netdev *nd = netdev_active();

	if (!nd || !nd->dump_regs || tcp_client_count() != 0)
		return -1;
	net_enter();
	nd->dump_regs();
	net_exit();
	return 0;
}

int sys_net_reset(void)
{
	const struct netdev *nd = netdev_active();

	if (!nd || !nd->reset)
		return -1;
	if (tcp_client_count() != 0 ||
	    (netdev_in_use() && !owns_nic()))
		return -1;
	/* Own the receiver for the whole reset, so the netlog kworker cannot
	 * submit frames while the MAC and rings are being reinitialised. */
	netdev_acquire();
	/* The reset waits on ticks (reset timeouts, PHY autoneg); the syscall
	 * entered with interrupts off. */
	net_enter();
	nd->reset();
	net_exit();
	netdev_release();
	return 0;
}

/* net100 fallback: force 100M or restore auto.  The driver drops and
 * renegotiates the link, which can take a few seconds; own the receiver so
 * the background watcher cannot poll frames while the link is down. */
int sys_net_speed(unsigned int mbps)
{
	const struct netdev *nd = netdev_active();
	int r;

	if (!nd || !nd->set_speed)
		return -1;
	if (sys_net_acquire() != 0)
		return -2;
	net_enter();
	r = nd->set_speed(mbps);
	net_exit();
	sys_net_release();
	return r;
}

int sys_net_mac_set(const unsigned char mac[6])
{
	const struct netdev *nd = netdev_active();

	if (!nd || !nd->set_mac)
		return -1;
	if (sys_net_acquire() != 0)
		return -2;
	nd->set_mac(mac);
	sys_net_release();
	return 0;
}

int sys_dhcp_run(unsigned int timeout_ms)
{
	int r;

	if (netdev_in_use() || tcp_client_count() != 0)
		return -1;
	/* DHCP takes the raw receiver for its run; a live listener/session on
	 * this machine would lose frames while it does, so refuse instead. */
	if (tcp_srv_sessions())
		return -1;
	net_enter();
	r = dhcp_run(timeout_ms);
	net_exit();
	return r;
}

int sys_dhcp_info(unsigned char server[4], unsigned int *lease)
{
	return dhcp_last_info(server, lease);
}

int sys_dns_resolve(const char *name, unsigned char ip[4])
{
	int r;

	/* A raw owner keeps its direct poll path; stack users share the pump.
	 * Refuse only when another process owns the raw lease. */
	if (netdev_in_use() && !owns_nic())
		return -1;
	if (owns_nic()) {
		net_enter();
		r = dns_resolve(name, ip);
		net_exit();
		return r;
	}
	return dns_resolve(name, ip);
}

/* SNTP sync for ring-3 callers.  The service owns the receiver for the
 * duration (unless the caller already does), so the Settings Date & Time
 * page does not have to take SYS_NET_ACQUIRE itself.  A second network user
 * gets SYS_NTP_EBUSY. */
int sys_ntp_sync(const char *server, unsigned int timeout_ms,
		 struct sys_datetime *out)
{
	unsigned int pid = caller_pid();
	int acquired = 0;
	int r;

	if (!netdev_active())
		return SYS_NTP_ENONIC;
	if (netdev_in_use()) {
		if (netdev_owner() != pid)
			return SYS_NTP_EBUSY;
	} else if (tcp_client_count() != 0) {
		return SYS_NTP_EBUSY;
	} else {
		netdev_acquire();
		acquired = 1;
	}

	net_enter();
	r = ntp_sync(server, timeout_ms, out);
	net_exit();
	if (acquired)
		netdev_release();
	return r;
}

/* ---- TCP client ---- */

int sys_tcp_connect(const unsigned char mac[6], const unsigned char ip[4],
		    unsigned int port)
{
	return tcp_client_connect(caller_pid(), mac, ip, port);
}

int sys_tcp_peer_mss(void)
{
	return tcp_client_peer_mss(caller_pid());
}

int sys_tcp_send(const void *buf, unsigned int len)
{
	return tcp_client_send(caller_pid(), buf, len);
}

int sys_tcp_recv(void *buf, unsigned int max, unsigned int timeout_ms)
{
	return tcp_client_recv(caller_pid(), buf, max,
			       get_ticks_ms() + timeout_ms);
}

void sys_tcp_close(void)
{
	tcp_client_close(caller_pid());
}

/* ---- TCP server ---- */

int sys_tcp_listen(unsigned int port)
{
	unsigned int pid = caller_pid();

	if (port == 0 || port > 65535)
		return -1;
	/* Listeners are shared: they run off net_pump() like a TCP client.
	 * They must not probe the NIC themselves, so telnetd retries until
	 * the boot probe finished and no raw command owns the receiver. */
	if (!netdev_probed() || netdev_in_use() || !netdev_active())
		return -1;
	return tcp_srv_listen(pid, port);
}

int sys_tcp_listen_close(unsigned int port)
{
	return tcp_srv_unlisten(caller_pid(), port);
}

/* Pump the stack and accept one pending connection on a listener.  net_pump()
 * also answers ARP/ICMP and captures a netkexec header, so a listening
 * command never loses frames to the housekeeping watcher. */
int sys_tcp_accept(unsigned int port)
{
	unsigned int pid = caller_pid();
	unsigned int h;

	if (tcp_srv_was_kicked(pid))
		return -4;
	if (!tcp_srv_is_listener(pid, port))
		return -2;

	h = tcp_srv_accept(pid, port);
	if (!h) {
		/* Dispatch client, listener, DNS, ARP and netkexec traffic;
		 * the listener takes its share there. */
		net_pump(32);
		h = tcp_srv_accept(pid, port);
	}
	if (!h)
		return 0;
	current_proc()->tcp_conn = h;
	return (int)h;
}

int sys_tcp_select(unsigned int handle)
{
	unsigned int pid = caller_pid();

	if (!tcp_srv_alive(pid, handle))
		return -1;
	current_proc()->tcp_conn = handle;
	return 0;
}

int sys_tcp_srv_recv(void *buf, unsigned int max, unsigned int timeout_ms)
{
	unsigned int pid = caller_pid();
	unsigned int h = current_proc()->tcp_conn;
	int r;

	/* The session was closed because a raw command took the receiver:
	 * tell the shell so it can end the session without treating the
	 * command it was running as dead. */
	if (tcp_srv_was_kicked(pid))
		return -4;
	if (!h || !tcp_srv_alive(pid, h))
		return -2;
	net_shared_enter();
	r = tcp_srv_recv(pid, h, buf, max, get_ticks_ms() + timeout_ms);
	net_shared_exit();
	return r;
}

int sys_tcp_srv_send(const void *buf, unsigned int len)
{
	unsigned int pid = caller_pid();
	unsigned int h = current_proc()->tcp_conn;
	int r;

	if (tcp_srv_was_kicked(pid))
		return -4;
	if (!h || !tcp_srv_alive(pid, h))
		return -3;
	net_shared_enter();
	r = tcp_srv_send(pid, h, buf, len);
	net_shared_exit();
	return r;
}

void sys_tcp_srv_close(void)
{
	unsigned int pid = caller_pid();
	unsigned int h = current_proc()->tcp_conn;

	if (!h)
		return;
	net_shared_enter();
	tcp_srv_close(pid, h);
	net_shared_exit();
	current_proc()->tcp_conn = 0;
}

/* Peer of the selected accepted connection (for the server's log). */
int sys_tcp_peer(unsigned char ip[4], unsigned int *port)
{
	return tcp_srv_peer(caller_pid(), current_proc()->tcp_conn, ip, port);
}

int sys_net_next_hop(const unsigned char dst[4], unsigned char hop[4])
{
	net_next_hop(dst, hop);
	return 0;
}

int sys_net_arp(const unsigned char ip[4], unsigned char mac[6])
{
	int r;

	/* Raw owners keep the direct poll path; stack users share the pump. */
	if (netdev_in_use() && !owns_nic())
		return -2;
	if (owns_nic()) {
		net_enter();
		r = net_arp_resolve(ip, mac);
		net_exit();
		return r;
	}
	return net_arp_resolve(ip, mac);
}

int sys_net_configured(void)
{
	return net_is_configured();
}

int sys_netlog(const char *text)
{
	static const unsigned char bcast_mac[6] = {
		0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF
	};
	unsigned char dst[4];
	unsigned int len = 0;

	while (text[len] && len < NET_UDP_MAX)
		len++;
	netlog_get_host(dst);
	return net_udp_send(bcast_mac, dst, NETLOG_PORT, NETLOG_PORT, text, len);
}

int sys_netlog_conf(int enabled, const unsigned char *ip)
{
	if (enabled >= 0)
		netlog_set_enabled(enabled);
	if (ip)
		netlog_set_host(ip);
	return 0;
}
