/* Kernel hot-reload over UDP: the host pushes kernel.bin as datagrams, the
 * board writes them into the kexec staging buffer, verifies the checksum and
 * jumps (kexec.c has the serial variant).
 *
 * Protocol (little-endian; UDP to NETKEXEC_PORT; the board replies to the
 * sender's IP/MAC/port):
 *
 *   host -> board  header   "KXN2" entry kernel_size pack_size csum (20 bytes)
 *   host -> board  data     "KXND" offset len payload...    (12 + len)
 *   board -> host  ack      "KXNA" next_offset status       (12 bytes)
 *                           status 0 = keep going, 1 = done, 2 = bad checksum
 *                           status 3 = persisted, 4 = persist failed
 *
 * The runtime pack replacement keeps the old 16-byte "KXNP" header
 * (magic, entry, size, csum) with the raw NBPAK1 pack as data.
 *
 * The persistent install uses "KXI2": the KXN2 header plus a 16-byte target
 * name, and a full NBROOT1 rootfs image (header + gzip pack) instead of the
 * raw gzip payload.  After the receive the board writes P2/P1, acks
 * ACK_INSTALLED/ACK_INSTALL_FAIL and then jumps with the gzip part.
 *
 * The board auto-detects the header from the WM loop (netkexec_pending());
 * program_netkexec_main() then runs stop-and-wait: every datagram is acked
 * with the next expected offset, so a lost or duplicated datagram costs one
 * retransmit.  The receive loop polls for a few milliseconds after each
 * datagram before it sleeps (an idle CPU runs its PIT at 100 Hz, so a 1 ms
 * sleep would cost 5-10 ms per packet) and yields the BKL every 64 packets
 * so the WM and the terminals keep drawing during the transfer.  Datagrams
 * addressed to the broadcast IP are accepted too, so
 * the host can push without knowing whether the board is up yet.  While the
 * receive owns the NIC it keeps answering ARP/ICMP, otherwise the host's
 * neighbour entry expires in the middle of a long upload and the host drops
 * every datagram while sendto() still succeeds.
 */

#include "install.h"
#include "io.h"
#include "kexec.h"
#include "net.h"
#include "netlog.h"
#include "netcore.h"
#include "netdev.h"
#include "tcp.h"
#include "process.h"
#include "serial.h"
#include "timer.h"
#include "netkexec.h"
#include "mm.h"
#include "ramfs.h"
#include "rootfs.h"
#include "vfs.h"

#define NETKEXEC_PORT       19288
#define NETKEXEC_DATA_MAX   1400

/* Stop-and-wait: after a transfer datagram the host sends the next one as soon
 * as it sees our ack, so it is normally here within a fraction of a
 * millisecond.  Poll for this long before sleeping: a 1 ms sleep puts the CPU
 * into the 100 Hz idle period (timer_set_hz(100) in schedule()) and the
 * sleeper only wakes on the next PIT tick, so waiting here used to cost
 * 5-10 ms per packet and capped the transfer at ~150-250 KB/s. */
#define NETKEXEC_POLL_MS    3
/* Defensive bound on the poll window above: if the PIT tick itself stopped
 * advancing, the time check could never end the spin. */
#define NETKEXEC_POLL_SPINS 16384
/* Hand the BKL (and with it the WM and the terminals) a slice every this many
 * datagrams: the receive thread holds it for the whole transfer otherwise. */
#define NETKEXEC_YIELD_PKTS 64

#define X_MAGIC_HDR   0x324E584Bu   /* "KXN2": kernel + rootfs */
#define X_MAGIC_PAY   0x504E584Bu   /* "KXNP": a command pack for /ramfs */
#define X_MAGIC_INST  0x3249584Bu   /* "KXI2": persist kernel + rootfs */
#define X_MAGIC_DATA  0x444E584Bu   /* "KXND" */
#define X_MAGIC_ACK   0x414E584Bu   /* "KXNA" */

#define ACK_CONTINUE     0
#define ACK_DONE         1
#define ACK_BADSUM       2
#define ACK_INSTALLED    3
#define ACK_INSTALL_FAIL 4

#define NETKEXEC_BUF_MAX 1520
/* One page-allocated lowmem page holds the receive and reply frame buffers
 * (rx at 0, reply 64-byte aligned at 2048); keeps 3 KB out of BSS. */
static unsigned char *rxbuf;
static unsigned char *replybuf;
static unsigned char ackbuf[12];

static int netkexec_bufs(void)
{
	unsigned int p;

	if (rxbuf)
		return 0;
	p = mm_alloc_page();
	if (!p)
		return -1;
	rxbuf = (unsigned char *)p;
	replybuf = rxbuf + 2048;
	return 0;
}

/* Page-allocated staging for a payload transfer (freed after the swap). */
static unsigned int pay_buf;
static unsigned int pay_size;

static int net_payload_alloc(unsigned int size)
{
	pay_size = size;
	pay_buf = mm_alloc_pages((size + 0xFFFu) >> 12);
	return pay_buf != 0;
}

static void net_payload_free(void)
{
	unsigned int i;

	for (i = 0; i * 0x1000 < pay_size; i++)
		mm_free_page(pay_buf + i * 0x1000);
	pay_buf = 0;
}

/* Pending transfer (filled by netkexec_pending). */
static int have_header;
static int payload_mode;         /* header was KXNP: replace the ramfs instead */
static int install_mode;         /* header was KXI2: persist to a block device */
static char x_install_target[16];
static unsigned int x_entry, x_size, x_csum;
static unsigned int x_kernel_size, x_pack_size;
static unsigned char peer_mac[6], peer_ip[4];
static unsigned int peer_port;

static unsigned int rd32(const unsigned char *p)
{
	return (unsigned int)p[0] | ((unsigned int)p[1] << 8) |
	       ((unsigned int)p[2] << 16) | ((unsigned int)p[3] << 24);
}

static void wr32(unsigned char *p, unsigned int v)
{
	p[0] = (unsigned char)(v & 0xFF);
	p[1] = (unsigned char)((v >> 8) & 0xFF);
	p[2] = (unsigned char)((v >> 16) & 0xFF);
	p[3] = (unsigned char)((v >> 24) & 0xFF);
}

/* Parse `f` as a UDP datagram to NETKEXEC_PORT; fill payload + peer address.
 * The management link may have a different address from the active test NIC
 * (ASIX 192.168.50.2 while e1000e is 192.168.178.240), so accept any
 * destination IP here: the KXN2/KXND magic and checksum are the gate.
 * Returns 1 on match. */
static int parse_udp(const unsigned char *f, unsigned int len,
		     const unsigned char **payload, unsigned int *plen,
		     unsigned char p_mac[6], unsigned char p_ip[4],
		     unsigned int *p_port)
{
	const unsigned char *ip = f + 14;
	const unsigned char *udp;
	unsigned int i, ihl, ip_len;

	if (len < 14 + 20 + 8)
		return 0;
	if ((((unsigned int)f[12] << 8) | f[13]) != ET_IPV4)
		return 0;
	if ((ip[0] >> 4) != 4)
		return 0;
	ihl = (unsigned int)(ip[0] & 0x0F) * 4;
	if (ihl < 20 || ip[9] != IPPROTO_UDP)
		return 0;
	ip_len = ((unsigned int)ip[2] << 8) | ip[3];
	if (ip_len < ihl + 8 || 14 + ip_len > len)
		return 0;

	udp = ip + ihl;
	if ((((unsigned int)udp[2] << 8) | udp[3]) != NETKEXEC_PORT)
		return 0;

	for (i = 0; i < 6; i++)
		p_mac[i] = f[6 + i];
	for (i = 0; i < 4; i++)
		p_ip[i] = ip[12 + i];
	*p_port = ((unsigned int)udp[0] << 8) | udp[1];
	*payload = udp + 8;
	*plen = ip_len - ihl - 8;
	return *plen > 0;
}

static int netkexec_poll_nd(const struct netdev *nd, int capture)
{
	unsigned int n;

	for (n = 0; n < 8; n++) {
		int len = netdev_rx_frame(nd, rxbuf, NETKEXEC_BUF_MAX);

		if (len < 0)
			break;
		if (capture && netkexec_capture_frame(rxbuf,
						      (unsigned int)len))
			return 1;

		/* Not a kexec datagram: stay reachable by answering ARP and
		 * ICMP echo requests for our IP (so the board can be pinged,
		 * and a host can resolve its MAC, without running a
		 * command).  Until an address is configured there is nothing
		 * to answer for.  Use the receiving NIC's MAC: this also
		 * runs for the active NIC when the management link is a
		 * different device.  A driver's link-local default address
		 * (ASIX) is answerable even when the active NIC has none. */
		if (net_is_configured() || nd->default_ip) {
			int rlen = net_build_reply_dev(nd, rxbuf,
						       (unsigned int)len,
						       replybuf,
						       NETKEXEC_BUF_MAX);
			if (rlen > 0)
				netdev_tx_frame(nd, replybuf, (unsigned int)rlen);
		}
	}
	return 0;
}

int netkexec_pending(void)
{
	const struct netdev *mgmt, *act;

	if (!rxbuf && netkexec_bufs() != 0)
		return 0;
	if (kexec_busy || netdev_in_use() || net_stack_busy())
		return 0;
	if (have_header)
		return 1;
	mgmt = netdev_mgmt();
	act = netdev_active();
	if (!mgmt && !act)
		return 0;

	/* Drain the active NIC through the shared stack.  tcp_client_input,
	 * tcp_srv_input, DNS, the KXN2/KXNP capture and ARP/ICMP all see the
	 * frame; a raw read here would discard the SYNs and segments of every
	 * shared listener (websrv, telnetd, user servers). */
	if (act)
		net_pump(8);
	if (have_header)
		return 1;

	/* A distinct management link is not used by listeners, so it keeps
	 * the direct poll (KXN2 headers and the netmon console prefer it). */
	if (mgmt && mgmt != act && netkexec_poll_nd(mgmt, 1))
		return 1;
	return have_header;
}

/* Validate one received frame as a KXN2/KXNP header and stash the transfer.
 * Returns 1 when it was captured.  The WebDAV server calls this while it
 * owns the receiver, so `make net-dev` hands the NIC back without waiting
 * for the host's header retransmits. */
int netkexec_capture_frame(const unsigned char *frame, unsigned int len)
{
	const unsigned char *payload;
	unsigned int plen, port, magic, i;
	unsigned char p_mac[6], p_ip[4];

	if (have_header)
		return 0;
	if (!parse_udp(frame, len, &payload, &plen, p_mac, p_ip, &port))
		return 0;
	if (plen < 16)
		return 0;

	magic = rd32(payload);
	if (magic != X_MAGIC_HDR && magic != X_MAGIC_PAY &&
	    magic != X_MAGIC_INST)
		return 0;

	x_entry = rd32(payload + 4);
	payload_mode = 0;
	install_mode = 0;
	if (magic == X_MAGIC_PAY) {
		x_size = rd32(payload + 8);
		x_csum = rd32(payload + 12);
		x_kernel_size = 0;
		x_pack_size = 0;
		payload_mode = 1;
	} else {
		if (plen < (magic == X_MAGIC_INST ? 36u : 20u))
			return 0;
		x_kernel_size = rd32(payload + 8);
		x_pack_size = rd32(payload + 12);
		x_csum = rd32(payload + 16);
		x_size = x_kernel_size + x_pack_size;
		if (x_kernel_size == 0 || x_pack_size > KEXEC_MAX ||
		    x_size < x_kernel_size || x_size > KEXEC_MAX)
			return 0;
		if (magic == X_MAGIC_INST) {
			unsigned int t;

			for (t = 0; t < sizeof(x_install_target) - 1; t++) {
				char c = (char)payload[20 + t];

				if (c == '\0')
					break;
				x_install_target[t] = c;
			}
			x_install_target[t] = '\0';
			if (!x_install_target[0])
				return 0;
			install_mode = 1;
		}
	}
	if (x_size == 0 || x_size > KEXEC_MAX)
		return 0;
	for (i = 0; i < 6; i++)
		peer_mac[i] = p_mac[i];
	for (i = 0; i < 4; i++)
		peer_ip[i] = p_ip[i];
	peer_port = port;
	have_header = 1;
	/* Report to the host that sent the image, now and after the jump
	 * (see netlog.h / bootinfo.h); broadcasts do not cross every AP. */
	netlog_set_host(peer_ip);
	kexec_set_netlog_host(peer_ip);
	return 1;
}

static void send_ack(const struct netdev *nd, unsigned int next_offset,
		     unsigned int status)
{
	unsigned char src[4];

	if (!nd)
		return;
	net_get_ip(src);
	wr32(ackbuf, X_MAGIC_ACK);
	wr32(ackbuf + 4, next_offset);
	wr32(ackbuf + 8, status);
	net_udp_send_from_dev(nd, src, peer_mac, peer_ip, NETKEXEC_PORT,
			      peer_port, ackbuf, sizeof(ackbuf));
}

/* A single lost terminal ack would make the host report a failure after a
 * transfer that actually succeeded (and for KXI2 skip its disk-write wait, or
 * wait ten minutes for an ACK_INSTALLED that never comes), so send the final
 * status three times.  The host takes the first matching datagram and ignores
 * the rest; a retransmitted data datagram is answered as before. */
static void send_ack_burst(const struct netdev *nd, unsigned int next_offset,
			   unsigned int status)
{
	int n;

	for (n = 0; n < 3; n++)
		send_ack(nd, next_offset, status);
}

static int netkexec_recv(unsigned int stage_base)
{
	volatile unsigned char *stage = (volatile unsigned char *)stage_base;
	const struct netdev *nd = netdev_mgmt();
	unsigned int offset = 0, retries = 0, sum = 0;
	unsigned int deadline = get_ticks_ms() + 3000;
	unsigned int last_rx = get_ticks_ms();
	unsigned int spins = 0, packets = 0;
	/* A trickling host must not hold the NIC hostage forever, but a full
	 * pack on a slow link (or a 10 Mbit/1 Mbit board) is a legitimate
	 * transfer: a dead host is still detected by the per-datagram retry
	 * (10 s) and the sender's own no-progress guard. */
	unsigned int hard_deadline = get_ticks_ms() + 300000;

	if (!nd || netkexec_bufs() != 0)
		return -1;
	kexec_total = x_size;
	kexec_progress = 0;
	send_ack(nd, 0, ACK_CONTINUE);      /* header ok, send from offset 0 */

	while (offset < x_size) {
		const unsigned char *payload;
		unsigned int plen, doff, dlen;
		unsigned char p_mac[6], p_ip[4];
		unsigned int p_port;
		int len, i;

		/* A host that trickles one datagram at a time can keep the
		 * per-packet deadline alive forever, holding the NIC (and
		 * the auto-detect loop) hostage.  Cap the whole transfer as
		 * well. */
		if ((int)(get_ticks_ms() - hard_deadline) > 0)
			return -1;

		if ((int)(get_ticks_ms() - deadline) > 0) {
			if (++retries > 10)
				return -1;      /* host gave up */
			send_ack(nd, offset, ACK_CONTINUE);
			deadline = get_ticks_ms() + 1000;
			continue;
		}

		len = netdev_rx_frame(nd, rxbuf, NETKEXEC_BUF_MAX);
		if (len < 0) {
			/* Poll a short window before sleeping: the next
			 * datagram of a healthy transfer is already on its way
			 * (see NETKEXEC_POLL_MS).  Only when nothing arrives
			 * (a lost datagram, a slow link, a paused host) do we
			 * sleep and let the WM and the terminals run; the host
			 * retransmits on its own timeout. */
			if (get_ticks_ms() - last_rx <= NETKEXEC_POLL_MS &&
			    spins < NETKEXEC_POLL_SPINS) {
				spins++;
				continue;
			}
			spins = 0;
			process_sleep_ms(1);
			continue;
		}

		/* We own the NIC for the whole transfer, so the idle loop's
		 * ARP/ICMP responder cannot run.  Keep answering here: a
		 * multi-megabyte upload lasts long enough for the host's
		 * neighbour entry to go STALE, and once its probes go
		 * unanswered the host drops every datagram while sendto()
		 * still returns success (the transfer would stall at a
		 * random offset until the host gives up). */
		if (!parse_udp(rxbuf, (unsigned int)len, &payload, &plen,
			       p_mac, p_ip, &p_port) ||
		    plen < 12 || rd32(payload) != X_MAGIC_DATA) {
			net_arp_input(rxbuf, (unsigned int)len);
			if (net_is_configured() || nd->default_ip) {
				int rlen = net_build_reply_dev(nd, rxbuf,
							       (unsigned int)len,
							       replybuf,
							       NETKEXEC_BUF_MAX);
				if (rlen > 0)
					netdev_tx_frame(nd, replybuf, (unsigned int)rlen);
			}
			/* Yield after a frame that was not ours (ARP/ICMP or
			 * a stray datagram), so a broadcast storm cannot keep
			 * the BKL for the whole transfer.  A yield, not a
			 * sleep: it returns at once, while a sleep would wait
			 * for the 100 Hz idle tick.  Only transfer datagrams
			 * advance last_rx, so a storm does not extend the
			 * poll window. */
			sched_yield();
			continue;
		}
		last_rx = get_ticks_ms();
		spins = 0;

		doff = rd32(payload + 4);
		dlen = rd32(payload + 8);
		if (dlen > NETKEXEC_DATA_MAX || plen < 12 + dlen)
			continue;

		if (doff == offset) {
			for (i = 0; i < (int)dlen; i++) {
				stage[offset + i] = payload[12 + i];
				sum += payload[12 + i];
			}
			for (i = 0; i < 6; i++)
				peer_mac[i] = p_mac[i];
			for (i = 0; i < 4; i++)
				peer_ip[i] = p_ip[i];
			peer_port = p_port;
			offset += dlen;
			kexec_progress = offset;
			retries = 0;
			deadline = get_ticks_ms() + 1000;
			if ((offset & 0x3FFF) == 0)
				io_putchar('.');
		}
		if (offset < x_size)
			send_ack(nd, offset, ACK_CONTINUE); /* acks duplicates */
		if (++packets >= NETKEXEC_YIELD_PKTS) {
			packets = 0;
			sched_yield();      /* let the WM draw a frame */
		}
	}

	if (sum != x_csum) {
		send_ack_burst(nd, offset, ACK_BADSUM);
		return -1;
	}
	send_ack_burst(nd, x_size, ACK_DONE);
	return 0;
}

void program_netkexec_main(void)
{
	if (!have_header) {
		io_putstr("netkexec: no transfer pending\n");
		kexec_busy = 0;
		return;
	}
	if (tcp_client_count() != 0) {
		io_putstr("netkexec: NIC busy (close network clients first)\n");
		kexec_busy = 0;
		return;
	}
	have_header = 0;
	netdev_acquire();

	io_putstr("netkexec: receiving ");
	io_puthex(x_size);
	io_putstr(" bytes over UDP...\n");

	if (payload_mode) {
		unsigned int buf = 0;

		if (!net_payload_alloc(x_size)) {
			io_putstr("netkexec: out of memory (staging)\n");
			netdev_release();
			kexec_busy = 0;
			return;
		}
		buf = pay_buf;

		if (netkexec_recv(buf) != 0) {
			io_putstr("\nnetkexec: aborted (timeout or checksum)\n");
			net_payload_free();
			netdev_release();
			kexec_busy = 0;
			return;
		}

		io_putstr("\nnetkexec: received ");
		io_puthex(x_size);
		io_putstr(" bytes, ");
		if (ramfs_replace((const void *)buf, x_size) != 0) {
			io_putstr("not a valid pack (unchanged)\n");
			net_payload_free();     /* the ramfs kept the old pack */
		} else {
			vfs_refresh_ramfs();
			io_putstr("pack installed (");
			io_puthex(ramfs_count());
			io_putstr(" files)\n");
			pay_buf = 0;            /* ownership moved to the ramfs */
			pay_size = 0;
		}
		netdev_release();
		kexec_busy = 0;
		return;
	}

	if (!kexec_stage_alloc(x_size)) {
		io_putstr("netkexec: out of memory (staging)\n");
		netdev_release();
		kexec_busy = 0;
		return;
	}

	if (netkexec_recv(kexec_stage) != 0) {
		io_putstr("\nnetkexec: aborted (timeout or checksum)\n");
		kexec_stage_free();
		netdev_release();
		kexec_busy = 0;
		return;
	}

	io_putstr("\nnetkexec: received kernel ");
	io_puthex(x_kernel_size);
	io_putstr(" bytes, rootfs ");
	io_puthex(x_pack_size);
	io_putstr(" bytes, entry ");
	io_puthex(x_entry);
	io_putchar('\n');

	if (install_mode) {
		const struct rootfs_hdr *rh =
			(const struct rootfs_hdr *)(kexec_stage + x_kernel_size);
		int r;

		if (x_pack_size < ROOTFS_HDR_SIZE ||
		    rh->pack_bytes > x_pack_size - ROOTFS_HDR_SIZE) {
			io_putstr("netinstall: bad rootfs image\n");
			send_ack_burst(netdev_mgmt(), x_size, ACK_INSTALL_FAIL);
			kexec_stage_free();
			netdev_release();
			kexec_busy = 0;
			return;
		}
		r = install_ram_image(x_install_target,
				      (const void *)kexec_stage, x_kernel_size,
				      rh, x_pack_size);
		if (r != 0) {
			io_putstr("netinstall: failed; disk not updated\n");
			send_ack_burst(netdev_mgmt(), x_size, ACK_INSTALL_FAIL);
			kexec_stage_free();
			netdev_release();
			kexec_busy = 0;
			return;
		}
		send_ack_burst(netdev_mgmt(), x_size, ACK_INSTALLED);
		io_putstr("netinstall: persisted to ");
		io_putstr(x_install_target);
		io_putstr(" -> jumping\n");
		kexec_jump(x_entry, x_kernel_size,
			   (unsigned int)rh + ROOTFS_HDR_SIZE,
			   rh->pack_bytes);
	}

	io_putstr(" -> jumping\n");
	kexec_jump(x_entry, x_kernel_size, kexec_stage + x_kernel_size,
		   x_pack_size);          /* never returns */
}
