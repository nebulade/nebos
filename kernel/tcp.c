/* Minimal TCP client: see tcp.h. */

#include "io.h"
#include "timer.h"
#include "mm.h"
#include "netcore.h"
#include "netdev.h"
#include "net.h"
#include "process.h"
#include "tcp.h"

/* TCP flags. */
#define TCP_FIN 0x01
#define TCP_SYN 0x02
#define TCP_RST 0x04
#define TCP_PSH 0x08
#define TCP_ACK 0x10

#define TCP_MSS_OURS  1460
#define TCP_WINDOW    4096          /* fallback only; clients use rxq_mask */
#define TCP_RETRY_MS  500
#define TCP_RETRIES   3

/* Client sockets: one per process, plus a little headroom.  Each connection
 * gets a 64 KB receive queue from the frame allocator, which fills the
 * unscaled 16-bit window.  Less is used when the allocator cannot find a
 * contiguous run.  64 KB / RTT instead of 4 KB / RTT is the difference
 * between ~130 KB/s and ~2 MB/s at a 30 ms round trip. */
#define TCP_CLIENT_MAX  12
#define TCP_RXQ_PAGES   16
#define TCP_SRV_RXQ_SIZE 4096

/* What all client connections together may have in flight towards us.
 * The NICs are polled, and a small RX ring (64 descriptors on the
 * RTL8111/8168) overflows when several fast senders each fill a 64 KB
 * window at once -- the browser's four parallel module downloads on the
 * ION.  Every overflow costs the peer a retransmission timeout, because
 * out-of-order segments are not kept, so the loads stalled for minutes.
 * The budget (~32 full frames) is split evenly between the open client
 * connections, with a floor of four segments each; a single download
 * keeps ~45 KB. */
#define TCP_RX_BUDGET   (32u * TCP_MSS_OURS)
#define TCP_RX_FLOOR    (4u * TCP_MSS_OURS)
static unsigned int tcp_rx_share(void);

/* Frame buffers are file scope: a 4 KB process stack cannot hold them.  The
 * receive side uses the shared frame scratch (netdev_rx_scratch()). */
static unsigned char tx_frame[14 + 20 + 20 + TCP_MSS_OURS];

/* In-order payload accepted from the peer but not yet handed to the
 * application.  Every connection owns a queue, so one socket's data can
 * never be read or reset by another.  Data can arrive while the app is inside
 * a send (a TLS server sends session tickets right after the handshake), so
 * it must be buffered, never ACKed and dropped.  A segment that does not fit
 * is left unacknowledged and the peer retransmits it. */
void tcp_conn_init(struct tcp_conn *c, unsigned char *buf, unsigned int size)
{
	c->rxq = buf;
	c->rxq_mask = size - 1;
	c->rxq_head = c->rxq_tail = 0;
}

static unsigned int rxq_len(const struct tcp_conn *c)
{
	return (c->rxq_head - c->rxq_tail) & c->rxq_mask;
}

static unsigned int rxq_space(const struct tcp_conn *c)
{
	return c->rxq_mask - rxq_len(c);
}

static void rxq_put(struct tcp_conn *c, const unsigned char *p,
		    unsigned int n)
{
	while (n--) {
		c->rxq[c->rxq_head] = *p++;
		c->rxq_head = (c->rxq_head + 1) & c->rxq_mask;
	}
}

static void rxq_get(struct tcp_conn *c, unsigned char *p, unsigned int n)
{
	while (n--) {
		*p++ = c->rxq[c->rxq_tail];
		c->rxq_tail = (c->rxq_tail + 1) & c->rxq_mask;
	}
}

static unsigned int rd16(const unsigned char *p)
{
	return ((unsigned int)p[0] << 8) | p[1];
}

static void wr16(unsigned char *p, unsigned int v)
{
	p[0] = (unsigned char)(v >> 8);
	p[1] = (unsigned char)v;
}

static unsigned int rd32(const unsigned char *p)
{
	return ((unsigned int)p[0] << 24) | ((unsigned int)p[1] << 16) |
	       ((unsigned int)p[2] << 8) | p[3];
}

static void wr32(unsigned char *p, unsigned int v)
{
	p[0] = (unsigned char)(v >> 24);
	p[1] = (unsigned char)(v >> 16);
	p[2] = (unsigned char)(v >> 8);
	p[3] = (unsigned char)v;
}

/* Build and transmit one segment.  `seq` is the sequence of the first byte
 * (for SYN/FIN that is the flag's own sequence).  Returns 0 / -1 (tx). */
static int tcp_send_segment_wnd(struct tcp_conn *c, unsigned char flags,
				unsigned int seq, unsigned int ack,
				const unsigned char *payload, unsigned int len,
				int with_mss, unsigned int wnd)
{
	const struct netdev *nd = netdev_active();
	unsigned char my_mac[6], my_ip[4];
	unsigned char *ip = tx_frame + 14;
	unsigned char *tcp = ip + 20;
	unsigned short cs;
	unsigned int total, optlen = 0, i;

	if (!nd)
		return -1;
	nd->get_mac(my_mac);
	net_get_ip(my_ip);

	/* Ethernet. */
	for (i = 0; i < 6; i++)
		tx_frame[i] = c->dst_mac[i];
	for (i = 0; i < 6; i++)
		tx_frame[6 + i] = my_mac[i];
	tx_frame[12] = 0x08;
	tx_frame[13] = 0x00;

	/* IPv4 header (IHL 5, no options). */
	total = 20 + 20 + (with_mss ? 4 : 0) + len;
	for (i = 0; i < 20; i++)
		ip[i] = 0;
	ip[0] = 0x45;
	wr16(ip + 2, total);
	ip[8] = 64;                       /* TTL */
	ip[9] = IPPROTO_TCP;
	for (i = 0; i < 4; i++)
		ip[12 + i] = my_ip[i];
	for (i = 0; i < 4; i++)
		ip[16 + i] = c->dst_ip[i];
	cs = net_checksum(ip, 20);
	wr16(ip + 10, cs);

	/* TCP header (+ MSS option on SYN). */
	if (with_mss) {
		tcp[20] = 2;              /* kind: MSS */
		tcp[21] = 4;              /* length */
		wr16(tcp + 22, TCP_MSS_OURS);
		optlen = 4;
	}
	wr16(tcp + 0, c->sport);
	wr16(tcp + 2, c->dport);
	wr32(tcp + 4, seq);
	wr32(tcp + 8, ack);
	tcp[12] = (unsigned char)((5 + optlen / 4) << 4);
	tcp[13] = flags;
	wr16(tcp + 14, wnd > 0xFFFFu ? 0xFFFFu : wnd);
	wr16(tcp + 16, 0);                /* checksum */
	wr16(tcp + 18, 0);                /* urgent pointer */
	for (i = 0; i < len; i++)
		tcp[20 + optlen + i] = payload[i];

	cs = net_checksum_tcp(my_ip, c->dst_ip, tcp, 20 + optlen + len);
	wr16(tcp + 16, cs);

	return netdev_tx_frame(nd, tx_frame, 14 + total);
}

static int tcp_send_segment(struct tcp_conn *c, unsigned char flags,
			    unsigned int seq, unsigned int ack,
			    const unsigned char *payload, unsigned int len,
			    int with_mss)
{
	/* The SYN advertises the receive queue size; ACKs advertise the space
	 * currently left in it.  Both fit the 16-bit field because the queue
	 * is at most 64 KB. */
	unsigned int wnd = with_mss ? (c->rxq_mask ? c->rxq_mask : TCP_WINDOW)
				    : rxq_space(c);
	unsigned int share = tcp_rx_share();

	if (wnd > share)
		wnd = share;
	return tcp_send_segment_wnd(c, flags, seq, ack, payload, len,
				    with_mss, wnd);
}

/* One received segment. */
struct tcp_seg {
	unsigned int  seq, ack;
	unsigned char flags;
	const unsigned char *data;
	unsigned int  len;
	const unsigned char *tcp;   /* for option parsing */
	unsigned int  doff;
};

/* Parse one frame as a TCP segment from the peer.  Returns 1 on match.
 * Incoming checksums are not validated (same as the UDP path). */
static int tcp_parse(const unsigned char *f, unsigned int flen,
		     const unsigned char *peer_ip,
		     unsigned int peer_port, unsigned int local_port,
		     struct tcp_seg *s)
{
	const unsigned char *ip = f + 14;
	const unsigned char *tcp;
	unsigned char my_ip[4];
	unsigned int i, ihl, ip_len, doff;

	if (flen < 14 + 20)
		return 0;
	if ((((unsigned int)f[12] << 8) | f[13]) != ET_IPV4)
		return 0;
	if ((ip[0] >> 4) != 4)
		return 0;
	ihl = (unsigned int)(ip[0] & 0x0F) * 4;
	if (ihl < 20 || ip[9] != IPPROTO_TCP)
		return 0;
	/* Fragments are not reassembled: MF or a nonzero offset. */
	if ((ip[6] & 0x3F) != 0 || ip[7] != 0)
		return 0;
	ip_len = rd16(ip + 2);
	if (ip_len < ihl + 20 || ip_len > flen - 14)
		return 0;

	net_get_ip(my_ip);
	for (i = 0; i < 4; i++) {
		if (ip[12 + i] != peer_ip[i])
			return 0;
		if (ip[16 + i] != my_ip[i])
			return 0;
	}

	tcp = ip + ihl;
	if (rd16(tcp + 0) != peer_port || rd16(tcp + 2) != local_port)
		return 0;
	doff = (unsigned int)(tcp[12] >> 4) * 4;
	if (doff < 20 || ihl + doff > ip_len)
		return 0;

	s->seq = rd32(tcp + 4);
	s->ack = rd32(tcp + 8);
	s->flags = tcp[13];
	s->data = tcp + doff;
	s->len = ip_len - ihl - doff;
	s->tcp = tcp;
	s->doff = doff;
	return 1;
}

/* Parse the peer's MSS option (default stays when absent); 1 if present. */
static int tcp_parse_mss(const unsigned char *tcp, unsigned int doff,
			 unsigned int *mss)
{
	unsigned int o = 20;

	while (o < doff) {
		unsigned char kind = tcp[o];

		if (kind == 0)                    /* end of options */
			return 0;
		if (kind == 1) {                  /* NOP */
			o++;
			continue;
		}
		if (o + 1 >= doff)
			return 0;
		if (tcp[o + 1] < 2 || o + tcp[o + 1] > doff)
			return 0;
		if (kind == 2 && tcp[o + 1] == 4) {
			*mss = rd16(tcp + o + 2);
			return 1;
		}
		o += tcp[o + 1];
	}
	return 0;
}

/* Take an incoming segment's payload/FIN into the receive queue.  Returns
 * -2 on RST, 0 otherwise.  Duplicate/out-of-order data is re-ACKed to resync;
 * a segment that does not fit the queue is not ACKed at all. */
static int tcp_rx_data(struct tcp_conn *c, const struct tcp_seg *s)
{
	if (s->flags & TCP_RST)
		return -2;
	if (s->tcp)
		c->peer_wnd = rd16(s->tcp + 14);

	if (s->len) {
		if (s->seq == c->rcv_nxt && s->len <= rxq_space(c)) {
			rxq_put(c, s->data, s->len);
			c->rcv_nxt += s->len;
			tcp_send_segment(c, TCP_ACK, c->snd_nxt, c->rcv_nxt,
					 0, 0, 0);
		} else if (s->seq != c->rcv_nxt) {
			tcp_send_segment(c, TCP_ACK, c->snd_nxt, c->rcv_nxt,
					 0, 0, 0);
		}
	}
	if ((s->flags & TCP_FIN) && !c->peer_fin &&
	    s->seq + s->len == c->rcv_nxt) {
		c->peer_fin = 1;
		c->rcv_nxt++;
		tcp_send_segment(c, TCP_ACK, c->snd_nxt, c->rcv_nxt,
				 0, 0, 0);
	}
	return 0;
}

/* ---- Client table ---- */

struct tcp_client {
	struct tcp_conn c;
	unsigned int owner;
	int used;
	int err;              /* last reset reason while a connect waits */
};

static struct tcp_client clients[TCP_CLIENT_MAX];

static unsigned int tcp_rx_share(void)
{
	unsigned int i, n = 0, share;

	for (i = 0; i < TCP_CLIENT_MAX; i++)
		if (clients[i].used)
			n++;
	share = TCP_RX_BUDGET / (n ? n : 1);
	return share < TCP_RX_FLOOR ? TCP_RX_FLOOR : share;
}
static unsigned int next_sport = 0xC000;

static struct tcp_client *client_find(unsigned int pid)
{
	unsigned int i;

	for (i = 0; i < TCP_CLIENT_MAX; i++)
		if (clients[i].used && clients[i].owner == pid)
			return &clients[i];
	return 0;
}

int tcp_client_count(void)
{
	unsigned int i, n = 0;

	for (i = 0; i < TCP_CLIENT_MAX; i++)
		if (clients[i].used)
			n++;
	return (int)n;
}

static int ip4_eq(const unsigned char *a, const unsigned char *b)
{
	return a[0] == b[0] && a[1] == b[1] &&
	       a[2] == b[2] && a[3] == b[3];
}

static unsigned int alloc_sport(const unsigned char *dst_ip,
				unsigned int dport)
{
	unsigned int i, guard = 0;

	for (;;) {
		unsigned int sport = next_sport++;
		int used = 0;

		if (next_sport < 0xC000 || next_sport > 0xFFFE)
			next_sport = 0xC000;
		/* Never pick a port one of our own listeners is bound to. */
		if (tcp_srv_port_used(sport))
			used = 1;
		for (i = 0; i < TCP_CLIENT_MAX && !used; i++) {
			if (!clients[i].used)
				continue;
			if (clients[i].c.sport == sport &&
			    clients[i].c.dport == dport &&
			    ip4_eq(clients[i].c.dst_ip, dst_ip)) {
				used = 1;
				break;
			}
		}
		if (!used || ++guard > 0x3FFF)
			return sport;
	}
}

static struct tcp_client *client_alloc(unsigned int pid)
{
	static const unsigned int pages[] = {
		TCP_RXQ_PAGES, TCP_RXQ_PAGES / 2, TCP_RXQ_PAGES / 4
	};
	unsigned int i, j;

	for (i = 0; i < TCP_CLIENT_MAX; i++) {
		struct tcp_client *cl = &clients[i];
		unsigned char *q = 0;
		unsigned int bytes = 0;

		if (cl->used)
			continue;
		for (j = 0; j < sizeof(pages) / sizeof(pages[0]); j++) {
			q = (unsigned char *)mm_alloc_pages(pages[j]);
			if (q) {
				bytes = pages[j] * PAGE_SIZE;
				break;
			}
		}
		if (!q)
			return 0;
		tcp_conn_init(&cl->c, q, bytes);
		cl->used = 1;
		cl->owner = pid;
		cl->err = 0;
		return cl;
	}
	return 0;
}

static void client_free(struct tcp_client *cl)
{
	if (cl->c.rxq) {
		mm_free_range((unsigned int)cl->c.rxq, cl->c.rxq_mask + 1);
		cl->c.rxq = 0;
		cl->c.rxq_mask = 0;
	}
	cl->used = 0;
	cl->owner = 0;
	cl->err = 0;
	cl->c.state = TCP_STATE_CLOSED;
}

/* Feed one frame to the client table.  See tcp.h. */
int tcp_client_input(const unsigned char *frame, unsigned int len)
{
	unsigned int i;

	for (i = 0; i < TCP_CLIENT_MAX; i++) {
		struct tcp_client *cl = &clients[i];
		struct tcp_conn *c = &cl->c;
		struct tcp_seg s;

		if (!cl->used)
			continue;
		if (!tcp_parse(frame, len, c->dst_ip, c->dport, c->sport, &s))
			continue;

		if (s.flags & TCP_RST) {
			c->state = TCP_STATE_CLOSED;
			cl->err = -2;
			return 1;
		}

		if (c->state == TCP_STATE_SYN_SENT) {
			if ((s.flags & (TCP_SYN | TCP_ACK)) ==
			    (TCP_SYN | TCP_ACK) &&
			    s.ack == c->snd_nxt + 1) {
				unsigned int mss;

				c->rcv_nxt = s.seq + 1;
				c->snd_nxt++;
				c->snd_una = c->snd_nxt;
				c->peer_wnd = rd16(s.tcp + 14);
				if (tcp_parse_mss(s.tcp, s.doff, &mss) &&
				    mss >= 64 && mss <= TCP_MSS_OURS)
					c->peer_mss = mss;
				tcp_send_segment(c, TCP_ACK, c->snd_nxt,
						 c->rcv_nxt, 0, 0, 0);
				c->state = TCP_STATE_ESTABLISHED;
				cl->err = 0;
			}
			return 1;
		}

		if (c->state != TCP_STATE_ESTABLISHED &&
		    c->state != TCP_STATE_FIN_WAIT)
			return 1;

		if (c->need_wnd && (s.flags & TCP_ACK)) {
			tcp_send_segment(c, TCP_ACK, c->snd_nxt, c->rcv_nxt,
					 0, 0, 0);
			c->need_wnd = 0;
		}
		if ((unsigned)(s.ack - c->snd_una) <=
		    (unsigned)(c->snd_nxt - c->snd_una))
			c->snd_una = s.ack;
		c->peer_wnd = rd16(s.tcp + 14);
		if (tcp_rx_data(c, &s) == -2) {
			c->state = TCP_STATE_CLOSED;
			cl->err = -2;
		}
		return 1;
	}
	return 0;
}

int tcp_client_connect(unsigned int pid, const unsigned char mac[6],
		       const unsigned char ip[4], unsigned int port)
{
	const struct netdev *nd = netdev_active();
	struct tcp_client *cl;
	struct tcp_conn *c;
	unsigned int tries, i;

	if (client_find(pid))
		return -4;
	if (netdev_in_use())
		return -4;
	if (!nd || !net_is_configured())
		return -3;

	cl = client_alloc(pid);
	if (!cl)
		return -4;
	c = &cl->c;
	for (i = 0; i < 6; i++)
		c->dst_mac[i] = mac[i];
	for (i = 0; i < 4; i++)
		c->dst_ip[i] = ip[i];
	c->dport = port;
	c->sport = alloc_sport(ip, port);
	c->snd_una = c->snd_nxt =
		(get_ticks_ms() << 16) ^ (c->sport << 8) ^ 0x5EED0000u;
	c->rcv_nxt = 0;
	c->peer_mss = 536;
	c->peer_wnd = 4096;
	c->peer_fin = 0;
	c->need_wnd = 0;
	c->state = TCP_STATE_SYN_SENT;
	cl->err = 0;

	for (tries = 0; tries < TCP_RETRIES; tries++) {
		unsigned int deadline = get_ticks_ms() + TCP_RETRY_MS;
		unsigned int flags;
		int r;

		/* A SYN-ACK may have arrived just after the previous
		 * deadline check; do not send a second SYN on an open
		 * connection. */
		if (c->state == TCP_STATE_ESTABLISHED)
			return 0;
		if (c->state == TCP_STATE_CLOSED) {
			r = cl->err ? cl->err : -2;
			client_free(cl);
			return r;
		}

		flags = net_irq_enter();
		r = tcp_send_segment(c, TCP_SYN, c->snd_nxt, 0, 0, 0, 1);
		net_irq_exit(flags);
		if (r != 0) {
			client_free(cl);
			return -3;
		}

		while ((int)(get_ticks_ms() - deadline) < 0) {
			net_pump_burst(64);
			if (c->state == TCP_STATE_ESTABLISHED)
				return 0;
			if (c->state == TCP_STATE_CLOSED) {
				r = cl->err ? cl->err : -2;
				client_free(cl);
				return r;
			}
			process_sleep_ms(1);
		}
	}
	if (c->state == TCP_STATE_ESTABLISHED)
		return 0;
	if (c->state == TCP_STATE_CLOSED) {
		int err = cl->err ? cl->err : -2;

		client_free(cl);
		return err;
	}
	client_free(cl);
	return -1;
}

int tcp_client_send(unsigned int pid, const void *buf, unsigned int len)
{
	struct tcp_client *cl = client_find(pid);
	struct tcp_conn *c;
	unsigned int seq;
	unsigned int tries;

	if (!cl)
		return -4;
	c = &cl->c;
	if (c->state != TCP_STATE_ESTABLISHED)
		return -4;
	if (len > c->peer_mss)
		return -3;

	seq = c->snd_nxt;
	c->snd_nxt = seq + len;

	for (tries = 0; tries < TCP_RETRIES; tries++) {
		unsigned int deadline = get_ticks_ms() + TCP_RETRY_MS;
		unsigned int flags;
		int r;

		/* An ACK may have arrived just after the previous deadline
		 * check; never resend the payload at a fresh sequence. */
		if ((int)(c->snd_una - (seq + len)) >= 0)
			return 0;

		flags = net_irq_enter();
		r = tcp_send_segment(c, TCP_PSH | TCP_ACK, seq, c->rcv_nxt,
				     (const unsigned char *)buf, len, 0);
		net_irq_exit(flags);
		if (r != 0) {
			c->state = TCP_STATE_CLOSED;
			cl->err = -3;
			return -3;
		}

		while ((int)(get_ticks_ms() - deadline) < 0) {
			net_pump_burst(64);
			if (c->state == TCP_STATE_CLOSED)
				return cl->err ? cl->err : -2;
			if ((int)(c->snd_una - (seq + len)) >= 0)
				return 0;
			process_sleep_ms(1);
		}
		/* Retransmit the whole segment at the same sequence. */
	}
	c->state = TCP_STATE_CLOSED;
	cl->err = -1;
	return -1;
}

int tcp_client_recv(unsigned int pid, void *vbuf, unsigned int max,
		    unsigned int deadline_ms)
{
	struct tcp_client *cl = client_find(pid);
	struct tcp_conn *c;
	unsigned char *buf = (unsigned char *)vbuf;

	if (!cl)
		return -4;
	c = &cl->c;

	for (;;) {
		if (rxq_len(c)) {
			unsigned int n = rxq_len(c);
			unsigned int flags;

			if (n > max)
				n = max;
			rxq_get(c, buf, n);
			flags = net_irq_enter();
			tcp_send_segment(c, TCP_ACK, c->snd_nxt, c->rcv_nxt,
					 0, 0, 0);
			net_irq_exit(flags);
			return (int)n;
		}
		if (c->peer_fin)
			return 0;
		if (c->state == TCP_STATE_CLOSED)
			return cl->err ? cl->err : -2;
		if ((int)(get_ticks_ms() - deadline_ms) >= 0)
			return -1;
		net_pump_burst(64);
		if (!rxq_len(c) && c->state != TCP_STATE_CLOSED)
			process_sleep_ms(1);
	}
}

void tcp_client_close(unsigned int pid)
{
	struct tcp_client *cl = client_find(pid);
	struct tcp_conn *c;

	if (!cl)
		return;
	c = &cl->c;
	/* Send our FIN and free the slot at once.  Every send is synchronous,
	 * so all our data is already acknowledged; waiting for the peer's FIN
	 * only cost a round trip (up to 500 ms) per closed connection, which
	 * every redirect hop and helper teardown paid.  A late FIN/ACK
	 * matches no client (source ports rotate) and is dropped. */
	if (c->state == TCP_STATE_ESTABLISHED) {
		unsigned int flags;

		flags = net_irq_enter();
		tcp_send_segment(c, TCP_FIN | TCP_ACK, c->snd_nxt,
				 c->rcv_nxt, 0, 0, 0);
		net_irq_exit(flags);
	}
	client_free(cl);
}

int tcp_client_peer_mss(unsigned int pid)
{
	struct tcp_client *cl = client_find(pid);

	return cl ? (int)cl->c.peer_mss : -1;
}

void tcp_client_reap(unsigned int pid)
{
	unsigned int i;

	for (i = 0; i < TCP_CLIENT_MAX; i++) {
		struct tcp_client *cl = &clients[i];
		struct tcp_conn *c = &cl->c;

		if (!cl->used || cl->owner != pid)
			continue;
		if (c->state != TCP_STATE_CLOSED) {
			unsigned int flags = net_irq_enter();

			tcp_send_segment(c, TCP_RST | TCP_ACK, c->snd_nxt,
					 c->rcv_nxt, 0, 0, 0);
			net_irq_exit(flags);
		}
		client_free(cl);
	}
}

/* ---- Server side ----
 *
 * A listener is a (port, owner pid) pair.  A connection belongs to the
 * listener whose SYN created it and carries a handle (slot + generation)
 * the ring-3 caller uses.  Every accepted connection owns a 4 KB receive
 * queue, so several connections can transfer at the same time; a
 * handshake-complete connection waits in its listener's backlog with a zero
 * window and up to SRV_PRE_MAX bytes of the first request held until the
 * command accepts it.
 */

#define TCP_LISTEN_MAX     8
#define TCP_SCONN_MAX      16
#define TCP_SRV_BACKLOG    4
#define TCP_SRV_RXQ_SIZE   4096
#define TCP_SRV_CLOSE_MS   2000
#define TCP_SRV_BACKLOG_MS 30000

enum {
	SRV_FREE = 0,
	SRV_BACKLOG,
	SRV_ACTIVE,
	SRV_CLOSING
};

#define SRV_PRE_MAX 1024

struct tcp_listener {
	unsigned int port;
	unsigned int pid;
	int used;
};

struct tcp_sconn {
	struct tcp_conn c;
	int used;
	int state;
	int listener;             /* index, -1 once its listener closed */
	unsigned int pid;         /* owner, copied from the listener */
	unsigned int gen;         /* handle generation */
	unsigned int last_ms;
	unsigned char pre[SRV_PRE_MAX];   /* first request, held until accept */
	unsigned int pre_len;
};

static struct tcp_listener srv_listeners[TCP_LISTEN_MAX];
static struct tcp_sconn *srv_conns;      /* page-allocated table */
static unsigned char *srv_rxq_pool;      /* TCP_SCONN_MAX * 4 KB */
static int srv_tables_ok;
/* Pids whose listeners a raw packet-level command dropped; their next
 * SYS_TCP_ACCEPT returns -4 and they re-listen afterwards. */
static unsigned int srv_kicked[TCP_LISTEN_MAX];

static void srv_clear(int i);

struct tcp_rx {
	unsigned int seq, ack;
	unsigned char flags;
	const unsigned char *data;
	unsigned int len;
	const unsigned char *tcp;
	unsigned int doff;
	unsigned char src_mac[6];
	unsigned char src_ip[4];
	unsigned int sport, dport;
};

/* Parse any IPv4/TCP frame addressed to us (no connection match). */
static int tcp_parse_any(const unsigned char *f, unsigned int flen,
			 struct tcp_rx *s)
{
	const unsigned char *ip = f + 14;
	const unsigned char *tcp;
	unsigned char my_ip[4];
	unsigned int i, ihl, ip_len, doff;

	if (flen < 14 + 20)
		return 0;
	if ((((unsigned int)f[12] << 8) | f[13]) != ET_IPV4)
		return 0;
	if ((ip[0] >> 4) != 4)
		return 0;
	ihl = (unsigned int)(ip[0] & 0x0F) * 4;
	if (ihl < 20 || ip[9] != IPPROTO_TCP)
		return 0;
	if ((ip[6] & 0x3F) != 0 || ip[7] != 0)
		return 0;
	ip_len = rd16(ip + 2);
	if (ip_len < ihl + 20 || ip_len > flen - 14)
		return 0;

	net_get_ip(my_ip);
	for (i = 0; i < 4; i++)
		if (ip[16 + i] != my_ip[i])
			return 0;

	tcp = ip + ihl;
	doff = (unsigned int)(tcp[12] >> 4) * 4;
	if (doff < 20 || ihl + doff > ip_len)
		return 0;

	for (i = 0; i < 6; i++)
		s->src_mac[i] = f[6 + i];
	for (i = 0; i < 4; i++)
		s->src_ip[i] = ip[12 + i];
	s->sport = rd16(tcp);
	s->dport = rd16(tcp + 2);
	s->seq = rd32(tcp + 4);
	s->ack = rd32(tcp + 8);
	s->flags = tcp[13];
	s->data = tcp + doff;
	s->len = ip_len - ihl - doff;
	s->tcp = tcp;
	s->doff = doff;
	return 1;
}

static int srv_match(const struct tcp_conn *c, const struct tcp_rx *s)
{
	unsigned int i;

	if (s->sport != c->dport || s->dport != c->sport)
		return 0;
	for (i = 0; i < 4; i++)
		if (s->src_ip[i] != c->dst_ip[i])
			return 0;
	return 1;
}

/* ---- listener/connection table ---- */

static int srv_tables_init(void)
{
	unsigned int bytes, pages, i;
	unsigned char *p;

	if (srv_tables_ok)
		return 1;
	bytes = (unsigned int)sizeof(struct tcp_sconn) * TCP_SCONN_MAX;
	bytes = (bytes + PAGE_SIZE - 1) & ~(PAGE_SIZE - 1);
	pages = bytes / PAGE_SIZE + TCP_SCONN_MAX;
	p = (unsigned char *)mm_alloc_pages(pages);
	if (!p)
		return 0;
	/* mm_alloc_pages() hands out raw RAM: zero it before use. */
	for (i = 0; i < pages * PAGE_SIZE; i++)
		p[i] = 0;
	srv_conns = (struct tcp_sconn *)p;
	srv_rxq_pool = p + bytes;
	srv_tables_ok = 1;
	return 1;
}

static int listener_find(unsigned int pid, unsigned int port)
{
	int i;

	for (i = 0; i < TCP_LISTEN_MAX; i++)
		if (srv_listeners[i].used &&
		    srv_listeners[i].pid == pid &&
		    srv_listeners[i].port == port)
			return i;
	return -1;
}

static int listener_by_port(unsigned int port)
{
	int i;

	for (i = 0; i < TCP_LISTEN_MAX; i++)
		if (srv_listeners[i].used && srv_listeners[i].port == port)
			return i;
	return -1;
}

static void srv_unkick(unsigned int pid)
{
	int i;

	for (i = 0; i < TCP_LISTEN_MAX; i++)
		if (srv_kicked[i] == pid)
			srv_kicked[i] = 0;
}

static void srv_mark_kicked(unsigned int pid)
{
	int i;

	for (i = 0; i < TCP_LISTEN_MAX; i++)
		if (srv_kicked[i] == pid)
			return;
	for (i = 0; i < TCP_LISTEN_MAX; i++)
		if (!srv_kicked[i]) {
			srv_kicked[i] = pid;
			return;
		}
}

int tcp_srv_is_listener(unsigned int pid, unsigned int port)
{
	return listener_find(pid, port) >= 0;
}

int tcp_srv_port_used(unsigned int port)
{
	return listener_by_port(port) >= 0;
}

int tcp_srv_listening(void)
{
	int i;

	for (i = 0; i < TCP_LISTEN_MAX; i++)
		if (srv_listeners[i].used)
			return 1;
	return 0;
}

int tcp_srv_sessions(void)
{
	int i, n = 0;

	if (!srv_tables_ok)
		return 0;
	for (i = 0; i < TCP_SCONN_MAX; i++)
		if (srv_conns[i].used)
			n++;
	return n;
}

int tcp_srv_listen(unsigned int pid, unsigned int port)
{
	int i;

	if (port == 0 || port > 65535)
		return -1;
	if (!srv_tables_init())
		return -1;
	if (listener_find(pid, port) >= 0) {
		srv_unkick(pid);
		return 0;
	}
	if (listener_by_port(port) >= 0)
		return -1;
	for (i = 0; i < TCP_LISTEN_MAX; i++) {
		if (srv_listeners[i].used)
			continue;
		srv_listeners[i].pid = pid;
		srv_listeners[i].port = port;
		srv_listeners[i].used = 1;
		srv_unkick(pid);
		return 0;
	}
	return -1;
}

int tcp_srv_unlisten(unsigned int pid, unsigned int port)
{
	int i, j;

	i = listener_find(pid, port);
	if (i < 0)
		return -1;
	srv_listeners[i].used = 0;
	if (srv_tables_ok) {
		for (j = 0; j < TCP_SCONN_MAX; j++) {
			if (!srv_conns[j].used || srv_conns[j].listener != i)
				continue;
			if (srv_conns[j].state == SRV_BACKLOG)
				srv_clear(j);
			else
				srv_conns[j].listener = -1;
		}
	}
	return 0;
}

static void srv_clear(int i)
{
	struct tcp_sconn *e = &srv_conns[i];

	e->used = 0;
	e->state = SRV_FREE;
	e->pre_len = 0;
	e->listener = -1;
	e->pid = 0;
	e->c.rxq = 0;
	e->c.rxq_mask = 0;
	e->c.state = TCP_STATE_CLOSED;
}

static void srv_expire(void)
{
	unsigned int now = get_ticks_ms();
	int i;

	if (!srv_tables_ok)
		return;
	for (i = 0; i < TCP_SCONN_MAX; i++) {
		if (!srv_conns[i].used)
			continue;
		if (srv_conns[i].state == SRV_CLOSING &&
		    now - srv_conns[i].last_ms >= TCP_SRV_CLOSE_MS) {
			srv_clear(i);
		} else if (srv_conns[i].state == SRV_BACKLOG &&
			   now - srv_conns[i].last_ms >= TCP_SRV_BACKLOG_MS) {
			srv_clear(i);
		}
	}
}

static int srv_backlog_count(int li)
{
	int i, n = 0;

	for (i = 0; i < TCP_SCONN_MAX; i++)
		if (srv_conns[i].used &&
		    srv_conns[i].state == SRV_BACKLOG &&
		    srv_conns[i].listener == li)
			n++;
	return n;
}

static struct tcp_sconn *srv_alloc(unsigned int pid, int li)
{
	int i;

	for (i = 0; i < TCP_SCONN_MAX; i++) {
		struct tcp_sconn *e = &srv_conns[i];

		if (e->used && e->state != SRV_CLOSING)
			continue;
		if (e->used)
			srv_clear(i);          /* reuse the linger slot */
		e->used = 1;
		e->gen = (e->gen + 1) & 0xFF;
		if (!e->gen)
			e->gen = 1;
		e->pid = pid;
		e->listener = li;
		e->state = SRV_BACKLOG;
		e->last_ms = get_ticks_ms();
		e->pre_len = 0;
		e->c.rxq = 0;
		e->c.rxq_mask = 0;
		return e;
	}
	return 0;
}

static unsigned int srv_isn(void)
{
	return (get_ticks_ms() * 1103515245u) ^ 0x5EED0000u;
}

static void srv_resend_synack(struct tcp_sconn *e)
{
	tcp_send_segment_wnd(&e->c, TCP_SYN | TCP_ACK, e->c.snd_una - 1,
			     e->c.rcv_nxt, 0, 0, 1, 0);
}

/* Build a connection from a SYN and answer SYN-ACK. */
static int srv_new(const struct tcp_rx *s, int li)
{
	struct tcp_sconn *e;
	unsigned int mss = 536, i;

	/* A SYN that matches a connection which just closed is a late
	 * duplicate of the one that already ended (the client's retransmitted
	 * SYN, or a delayed one from a slow link).  Resurrecting it would run
	 * a second session on the same 4-tuple and send the banner twice;
	 * ignore it and let the client reconnect after the linger. */
	for (i = 0; i < TCP_SCONN_MAX; i++) {
		if (srv_conns[i].used && srv_conns[i].state == SRV_CLOSING &&
		    srv_match(&srv_conns[i].c, s))
			return 1;
	}

	/* Retransmitted SYN: answer with the same ISN.  A SYN for the same
	 * 4-tuple with a *different* sequence number is a new connection that
	 * reuses an old client port (QEMU's slirp does this): the stale entry
	 * must be dropped, or the client would get a SYN-ACK for a sequence
	 * it never sent and the connection would hang. */
	for (i = 0; i < TCP_SCONN_MAX; i++) {
		if (!srv_conns[i].used ||
		    srv_conns[i].state == SRV_CLOSING)
			continue;
		if (!srv_match(&srv_conns[i].c, s))
			continue;
		if (s->seq + 1 == srv_conns[i].c.rcv_nxt) {
			srv_resend_synack(&srv_conns[i]);
			return 1;
		}
		srv_clear(i);
	}

	srv_expire();
	if (srv_backlog_count(li) >= TCP_SRV_BACKLOG)
		return 1;                 /* backlog full: drop, the client retries */

	e = srv_alloc(srv_listeners[li].pid, li);
	if (!e)
		return 1;                 /* no room: drop, the client retries */

	for (i = 0; i < 6; i++)
		e->c.dst_mac[i] = s->src_mac[i];
	for (i = 0; i < 4; i++)
		e->c.dst_ip[i] = s->src_ip[i];
	e->c.sport = srv_listeners[li].port;
	e->c.dport = s->sport;
	e->c.snd_una = e->c.snd_nxt = srv_isn();
	e->c.rcv_nxt = s->seq + 1;
	e->c.peer_fin = 0;
	e->c.need_wnd = 0;
	e->c.peer_mss = 536;
	e->c.peer_wnd = rd16(s->tcp + 14);
	if (!e->c.peer_wnd)
		e->c.peer_wnd = 4096;
	if (tcp_parse_mss(s->tcp, s->doff, &mss) &&
	    mss >= 64 && mss <= TCP_MSS_OURS)
		e->c.peer_mss = mss;

	tcp_send_segment_wnd(&e->c, TCP_SYN | TCP_ACK, e->c.snd_nxt,
			     e->c.rcv_nxt, 0, 0, 1, 0);
	/* The SYN consumed one sequence number. */
	e->c.snd_nxt++;
	e->c.snd_una = e->c.snd_nxt;
	return 1;
}

static void srv_send_rst(const struct tcp_rx *s)
{
	struct tcp_conn c;
	unsigned int ack = s->seq + s->len;
	unsigned int i;

	if (s->flags & TCP_SYN)
		ack++;
	if (s->flags & TCP_FIN)
		ack++;

	for (i = 0; i < 6; i++)
		c.dst_mac[i] = s->src_mac[i];
	for (i = 0; i < 4; i++)
		c.dst_ip[i] = s->src_ip[i];
	c.sport = s->dport;
	c.dport = s->sport;
	c.snd_una = c.snd_nxt = s->ack;
	c.rcv_nxt = ack;
	c.peer_mss = 536;
	c.peer_fin = 0;
	c.rxq = 0;
	c.rxq_mask = 0;
	tcp_send_segment_wnd(&c, TCP_RST | TCP_ACK, s->ack, ack, 0, 0, 0, 0);
}

static void srv_rx_data(struct tcp_conn *c, const struct tcp_rx *r)
{
	struct tcp_seg s;

	s.seq = r->seq;
	s.ack = r->ack;
	s.flags = r->flags;
	s.data = r->data;
	s.len = r->len;
	s.tcp = r->tcp;
	s.doff = r->doff;
	tcp_rx_data(c, &s);
}

int tcp_srv_input(const unsigned char *f, unsigned int len)
{
	struct tcp_rx s;
	int i, li;

	if (!srv_tables_ok || !tcp_parse_any(f, len, &s))
		return 0;

	/* An established, pending or closing connection. */
	for (i = 0; i < TCP_SCONN_MAX; i++) {
		struct tcp_sconn *e = &srv_conns[i];

		if (!e->used || !srv_match(&e->c, &s))
			continue;
		if (e->state == SRV_CLOSING) {
			if (s.flags & TCP_FIN) {
				e->c.rcv_nxt++;
				tcp_send_segment(&e->c, TCP_ACK,
						 e->c.snd_nxt, e->c.rcv_nxt,
						 0, 0, 0);
			}
			if (s.flags & TCP_RST)
				srv_clear(i);
			return 1;
		}
		if (s.flags & TCP_RST) {
			srv_clear(i);
			return 1;
		}
		if ((s.flags & (TCP_SYN | TCP_ACK | TCP_RST)) == TCP_SYN) {
			srv_resend_synack(e);
			return 1;
		}
		if ((unsigned)(s.ack - e->c.snd_una) <=
		    (unsigned)(e->c.snd_nxt - e->c.snd_una))
			e->c.snd_una = s.ack;

		if (e->state == SRV_ACTIVE) {
			if (e->c.need_wnd && (s.flags & TCP_ACK)) {
				tcp_send_segment(&e->c, TCP_ACK,
						 e->c.snd_nxt, e->c.rcv_nxt,
						 0, 0, 0);
				e->c.need_wnd = 0;
			}
			srv_rx_data(&e->c, &s);
			e->last_ms = get_ticks_ms();
			return 1;
		}

		/* Backlog: hold the first request (small HTTP headers) until
		 * the command accepts this connection.  ACK it so the client
		 * does not have to wait for an RTO; if it does not fit, leave
		 * it unacknowledged and the client retransmits after accept. */
		if (s.len && s.seq == e->c.rcv_nxt &&
		    s.len <= SRV_PRE_MAX - e->pre_len) {
			unsigned int k;

			for (k = 0; k < s.len; k++)
				e->pre[e->pre_len + k] = s.data[k];
			e->pre_len += s.len;
			e->c.rcv_nxt += s.len;
			if ((s.flags & TCP_FIN) &&
			    s.seq + s.len == e->c.rcv_nxt) {
				e->c.peer_fin = 1;
				e->c.rcv_nxt++;
			}
			/* Keep the queued connection's window closed so it
			 * does not send a body we have nowhere to put. */
			tcp_send_segment_wnd(&e->c, TCP_ACK,
					     e->c.snd_nxt, e->c.rcv_nxt,
					     0, 0, 0, 0);
		}
		e->last_ms = get_ticks_ms();
		return 1;
	}

	/* A new connection for one of the listening ports. */
	li = listener_by_port(s.dport);
	if ((s.flags & (TCP_SYN | TCP_ACK | TCP_RST)) == TCP_SYN && li >= 0)
		return srv_new(&s, li);

	/* TCP for us on a port we do not serve: refuse it while we are
	 * listening at all (otherwise the frame is simply dropped, as when
	 * no server has ever run). */
	if (tcp_srv_listening())
		srv_send_rst(&s);
	return 1;
}

unsigned int tcp_srv_accept(unsigned int pid, unsigned int port)
{
	int li, i, best = -1;
	struct tcp_sconn *e;

	if (!srv_tables_ok)
		return 0;
	li = listener_find(pid, port);
	if (li < 0)
		return 0;
	srv_expire();
	for (i = 0; i < TCP_SCONN_MAX; i++) {
		e = &srv_conns[i];
		if (!e->used || e->state != SRV_BACKLOG || e->listener != li)
			continue;
		if (best < 0 ||
		    (int)(e->last_ms - srv_conns[best].last_ms) < 0)
			best = i;
	}
	if (best < 0)
		return 0;

	e = &srv_conns[best];
	e->c.rxq = srv_rxq_pool + (unsigned int)best * TCP_SRV_RXQ_SIZE;
	tcp_conn_init(&e->c, e->c.rxq, TCP_SRV_RXQ_SIZE);
	e->state = SRV_ACTIVE;
	e->last_ms = get_ticks_ms();
	if (e->pre_len) {
		rxq_put(&e->c, e->pre, e->pre_len);
		e->pre_len = 0;
	}
	/* The SYN-ACK advertised a zero window while this connection waited
	 * for the command; open it now with the real queue space. */
	tcp_send_segment(&e->c, TCP_ACK, e->c.snd_nxt, e->c.rcv_nxt, 0, 0, 0);
	/* If this update raced ahead of the client's final ACK it may have
	 * been discarded; repeat it when that ACK reaches us. */
	e->c.need_wnd = 1;
	return (e->gen << 8) | (unsigned int)(best + 1);
}

static struct tcp_sconn *sconn_find(unsigned int pid, unsigned int handle)
{
	unsigned int idx = handle & 0xFF;
	unsigned int gen = handle >> 8;
	struct tcp_sconn *e;

	if (!srv_tables_ok || !idx || idx > TCP_SCONN_MAX)
		return 0;
	e = &srv_conns[idx - 1];
	if (!e->used || e->pid != pid || e->gen != gen)
		return 0;
	return e;
}

static int sconn_live(const struct tcp_sconn *e)
{
	return e && e->used && e->state != SRV_CLOSING;
}

int tcp_srv_alive(unsigned int pid, unsigned int handle)
{
	return sconn_live(sconn_find(pid, handle));
}

/* Send up to four segments before waiting for the cumulative ACK.  Linux
 * delays the ACK of a lone small segment by up to 40 ms; a burst makes the
 * peer acknowledge every second segment immediately, which is the difference
 * between ~35 KB/s and a few MB/s on a LAN.  The peer's advertised window
 * caps the burst. */
int tcp_srv_send(unsigned int pid, unsigned int handle,
		 const void *data, unsigned int len)
{
	const struct netdev *nd = netdev_active();
	struct tcp_sconn *e = sconn_find(pid, handle);
	struct tcp_conn *c;
	const unsigned char *p = data;
	unsigned int mss;

	if (!sconn_live(e))
		return -2;
	if (!nd)
		return -3;
	c = &e->c;
	mss = c->peer_mss;
	if (mss < 64)
		mss = 64;

	while (len) {
		struct {
			unsigned int seq;
			unsigned int len;
			const unsigned char *data;
		} seg[4];
		unsigned int nseg = 0, off = 0, total = 0, cap, wnd;
		unsigned int tries, i;

		/* A sleep below drops the BKL, so the slot could have been
		 * cleared or reused; always resolve the handle again. */
		e = sconn_find(pid, handle);
		if (!sconn_live(e))
			return -2;
		c = &e->c;

		wnd = c->peer_wnd ? c->peer_wnd : 4096;
		cap = mss * 4;
		if (cap > wnd)
			cap = wnd;
		if (cap < mss)
			cap = mss;

		while (off < len && nseg < 4 && total < cap) {
			unsigned int n = len - off;

			if (n > mss)
				n = mss;
			if (total + n > cap)
				n = cap - total;
			if (!n)
				break;
			seg[nseg].seq = c->snd_nxt;
			seg[nseg].len = n;
			seg[nseg].data = p + off;
			if (tcp_send_segment(c, TCP_PSH | TCP_ACK, c->snd_nxt,
					     c->rcv_nxt, p + off, n, 0) != 0)
				return -3;
			c->snd_nxt += n;
			off += n;
			total += n;
			nseg++;
		}

		for (tries = 0; ; tries++) {
			unsigned int deadline = get_ticks_ms() + TCP_RETRY_MS;

			/* A shared listener does not own the NIC: pump the
			 * stack (the peer's ACK reaches tcp_srv_input through
			 * net_pump) and sleep between passes, which drops the
			 * BKL so the rest of the system keeps running. */
			while ((int)(get_ticks_ms() - deadline) < 0) {
				net_pump(16);
				e = sconn_find(pid, handle);
				if (!sconn_live(e))
					return -2;
				c = &e->c;
				if ((int)(c->snd_una - c->snd_nxt) >= 0)
					goto burst_done;
				process_sleep_ms(1);
			}
			e = sconn_find(pid, handle);
			if (!sconn_live(e))
				return -2;
			c = &e->c;
			if (tries >= TCP_RETRIES)
				return -1;
			/* Retransmit the still-unacknowledged part of this
			 * burst (duplicates are harmless). */
			for (i = 0; i < nseg; i++) {
				if ((int)(seg[i].seq + seg[i].len -
					  c->snd_una) <= 0)
					continue;
				tcp_send_segment(c, TCP_PSH | TCP_ACK,
						 seg[i].seq, c->rcv_nxt,
						 seg[i].data, seg[i].len, 0);
			}
		}
burst_done:
		p += off;
		len -= off;
	}
	return 0;
}

/* Read from an accepted connection.  The caller does not own the NIC, so
 * this pumps the stack instead of polling the device, and sleeps between
 * passes (sched_sleep_ms drops the BKL) to keep the CPU available.  A zero
 * timeout still makes one pump pass, which is what an interactive session
 * uses to check for typed-ahead input and Ctrl-C while a command runs. */
int tcp_srv_recv(unsigned int pid, unsigned int handle, unsigned char *out,
		 unsigned int maxlen, unsigned int deadline_ms)
{
	struct tcp_sconn *e = sconn_find(pid, handle);

	if (!sconn_live(e))
		return -2;

	for (;;) {
		unsigned int n;

		/* process_sleep_ms() drops the BKL, so re-resolve the handle
		 * every pass (a reset slot may have been reused meanwhile). */
		e = sconn_find(pid, handle);
		if (!sconn_live(e))
			return -2;
		n = rxq_len(&e->c);
		if (n) {
			if (n > maxlen)
				n = maxlen;
			rxq_get(&e->c, out, n);
			tcp_send_segment(&e->c, TCP_ACK, e->c.snd_nxt,
					 e->c.rcv_nxt, 0, 0, 0);
			return (int)n;
		}
		if (e->c.peer_fin)
			return 0;

		net_pump(16);

		e = sconn_find(pid, handle);
		if (!sconn_live(e))
			return -2;
		if (rxq_len(&e->c))
			continue;
		if (e->c.peer_fin)
			return 0;
		if ((int)(get_ticks_ms() - deadline_ms) >= 0)
			return -1;
		process_sleep_ms(1);
	}
}

void tcp_srv_close(unsigned int pid, unsigned int handle)
{
	struct tcp_sconn *e = sconn_find(pid, handle);

	if (!e || e->state == SRV_CLOSING)
		return;
	tcp_send_segment(&e->c, TCP_FIN | TCP_ACK, e->c.snd_nxt,
			 e->c.rcv_nxt, 0, 0, 0);
	e->c.snd_nxt++;
	e->state = SRV_CLOSING;
	e->last_ms = get_ticks_ms();
	/* The queued data is irrelevant now; the linger only absorbs the
	 * peer's FIN/ACK. */
	e->c.rxq = 0;
	e->c.rxq_mask = 0;
}

int tcp_srv_peer(unsigned int pid, unsigned int handle,
		 unsigned char ip[4], unsigned int *port)
{
	struct tcp_sconn *e = sconn_find(pid, handle);
	unsigned int i;

	if (!e)
		return -1;
	if (ip)
		for (i = 0; i < 4; i++)
			ip[i] = e->c.dst_ip[i];
	if (port)
		*port = e->c.dport;
	return 0;
}

void tcp_srv_kick_all(void)
{
	int i;

	if (srv_tables_ok) {
		for (i = 0; i < TCP_SCONN_MAX; i++) {
			struct tcp_sconn *e = &srv_conns[i];

			if (!e->used)
				continue;
			if (e->state == SRV_ACTIVE) {
				tcp_send_segment(&e->c, TCP_FIN | TCP_ACK,
						 e->c.snd_nxt, e->c.rcv_nxt,
						 0, 0, 0);
			}
			srv_clear(i);
		}
	}
	for (i = 0; i < TCP_LISTEN_MAX; i++) {
		if (!srv_listeners[i].used)
			continue;
		srv_mark_kicked(srv_listeners[i].pid);
		srv_listeners[i].used = 0;
	}
}

int tcp_srv_was_kicked(unsigned int pid)
{
	int i;

	for (i = 0; i < TCP_LISTEN_MAX; i++) {
		if (srv_kicked[i] != pid)
			continue;
		srv_kicked[i] = 0;
		return 1;
	}
	return 0;
}

void tcp_srv_reap(unsigned int pid)
{
	int i;

	for (i = 0; i < TCP_LISTEN_MAX; i++)
		if (srv_listeners[i].used && srv_listeners[i].pid == pid)
			srv_listeners[i].used = 0;
	if (srv_tables_ok) {
		for (i = 0; i < TCP_SCONN_MAX; i++) {
			struct tcp_sconn *e = &srv_conns[i];

			if (!e->used || e->pid != pid)
				continue;
			if (e->state == SRV_ACTIVE) {
				unsigned int flags = net_irq_enter();

				tcp_send_segment(&e->c, TCP_FIN | TCP_ACK,
						 e->c.snd_nxt, e->c.rcv_nxt,
						 0, 0, 0);
				net_irq_exit(flags);
			}
			srv_clear(i);
		}
	}
	srv_unkick(pid);
}

void tcp_srv_reset(void)
{
	int i;

	for (i = 0; i < TCP_LISTEN_MAX; i++) {
		srv_listeners[i].used = 0;
		srv_kicked[i] = 0;
	}
	if (srv_tables_ok) {
		for (i = 0; i < TCP_SCONN_MAX; i++)
			srv_clear(i);
	}
}
