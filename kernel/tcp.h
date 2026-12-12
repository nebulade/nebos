/* Minimal TCP (RFC 793 subset) for outgoing client connections and shared
 * server listeners.
 *
 * Client side: a small table of per-process connections.  Each connection has
 * its own in-order receive queue (64 KB preferred, 32/16 KB when the frame
 * allocator is fragmented); every stack entry point drains the NIC through
 * net_pump(), so several processes can download at the same time.  There is no
 * out-of-order reassembly, window scaling or congestion control.
 *
 * Server side: up to TCP_LISTEN_MAX ports owned by ring-3 processes, a
 * connection table with per-connection receive queues and a per-listener SYN
 * backlog.  Listeners are always shared (they never take the raw NIC lease);
 * a packet-level command still kicks them while it owns the receiver.
 */
#ifndef TCP_H
#define TCP_H

#define TCP_STATE_CLOSED      0
#define TCP_STATE_SYN_SENT    1
#define TCP_STATE_ESTABLISHED 2
#define TCP_STATE_FIN_WAIT    3

struct tcp_conn {
	unsigned char dst_mac[6];
	unsigned char dst_ip[4];
	unsigned int  sport, dport;
	unsigned int  snd_una;    /* oldest unacknowledged sequence */
	unsigned int  snd_nxt;    /* next sequence number to send */
	unsigned int  rcv_nxt;    /* next sequence number expected from peer */
	unsigned int  peer_mss;   /* from the SYN-ACK option; 536 when absent */
	unsigned int  peer_wnd;   /* peer's advertised receive window (raw) */
	int           peer_fin;   /* peer FIN consumed (EOF) */
	int           need_wnd;   /* re-send the window update after the final ACK */
	int           state;      /* TCP_STATE_* */
	unsigned char *rxq;       /* receive queue (power-of-two size) */
	unsigned int  rxq_mask;
	unsigned int  rxq_head, rxq_tail;
};

/* Initialise a connection's receive queue.  `size` must be a power of two. */
void tcp_conn_init(struct tcp_conn *c, unsigned char *buf, unsigned int size);

/* ---- Client table (one connection per process) ----
 *
 * `pid` is the calling process.  Returns:
 *   connect: 0 established, -1 timeout, -2 refused/reset, -3 no NIC/tx,
 *            -4 busy (raw NIC owner) or no free slot / already connected.
 *   send:    0 / -1 timeout / -2 reset / -3 transmit or bad length /
 *            -4 no socket.
 *   recv:    >0 bytes, 0 EOF, -1 timeout, -2 reset/-4 no socket.
 */
int  tcp_client_connect(unsigned int pid, const unsigned char mac[6],
			const unsigned char ip[4], unsigned int port);
int  tcp_client_send(unsigned int pid, const void *buf, unsigned int len);
int  tcp_client_recv(unsigned int pid, void *buf, unsigned int max,
		     unsigned int deadline_ms);
void tcp_client_close(unsigned int pid);
int  tcp_client_peer_mss(unsigned int pid);

/* Feed one frame from net_pump() to the client table.  Returns 1 when it
 * matched a client connection (consumed), 0 otherwise. */
int  tcp_client_input(const unsigned char *frame, unsigned int len);

/* Reaper: close every socket owned by `pid` without waiting. */
void tcp_client_reap(unsigned int pid);
int  tcp_client_count(void);

/* ---- Server side (shared listeners) ----
 *
 * Up to TCP_LISTEN_MAX listening ports, each owned by one process.  A
 * listener never takes the raw NIC lease: it runs off net_pump() like a TCP
 * client, so several servers and clients can transfer at the same time.
 *
 * Every accepted connection is identified by a handle (slot + generation)
 * and owns its own receive queue.  The syscall layer keeps one selected
 * handle per process (struct process.tcp_conn), so the existing send/recv
 * calls need no extra argument while a process may still hold several
 * connections (SYS_TCP_SELECT).
 *
 * Incoming frames are fed to tcp_srv_input() by net_pump(); it answers SYNs
 * for a listening port, RSTs other ports and dispatches to established
 * connections.  tcp_srv_accept() promotes a backlog connection for the
 * given port, tcp_srv_send/recv then use the handle. */
int  tcp_srv_listen(unsigned int pid, unsigned int port);
int  tcp_srv_unlisten(unsigned int pid, unsigned int port);
/* 1 when pid has a listener on port. */
int  tcp_srv_is_listener(unsigned int pid, unsigned int port);
/* 1 when any listener is registered, 1 when that port is taken. */
int  tcp_srv_listening(void);
int  tcp_srv_port_used(unsigned int port);
/* Number of connections the server side is currently serving. */
int  tcp_srv_sessions(void);
/* Promote the oldest pending connection on the caller's listener.  Returns
 * the connection handle, or 0 when nothing is waiting. */
unsigned int tcp_srv_accept(unsigned int pid, unsigned int port);
/* 1 while the handle names a live connection owned by pid. */
int  tcp_srv_alive(unsigned int pid, unsigned int handle);
/* Send len bytes, split to the peer's MSS: 0 / -1 / -2 / -3. */
int  tcp_srv_send(unsigned int pid, unsigned int handle,
		  const void *data, unsigned int len);
/* Read the next in-order payload bytes.  >0 = count, 0 = peer closed (EOF),
 * -1 = deadline passed, -2 = reset/closed conn. */
int  tcp_srv_recv(unsigned int pid, unsigned int handle, unsigned char *out,
		  unsigned int maxlen, unsigned int deadline_ms);
/* FIN the connection and remember the tuple briefly. */
void tcp_srv_close(unsigned int pid, unsigned int handle);
int  tcp_srv_peer(unsigned int pid, unsigned int handle,
		  unsigned char ip[4], unsigned int *port);
/* Handle one frame.  Returns 1 when it was a TCP frame for us (consumed),
 * 0 when it is not TCP / not addressed to us. */
int  tcp_srv_input(const unsigned char *frame, unsigned int len);
/* A packet-level command takes the raw receiver: FIN every accepted
 * connection, drop every listener and remember the owners, whose next
 * SYS_TCP_ACCEPT returns -4 (they re-listen once the lease is released). */
void tcp_srv_kick_all(void);
/* 1 once for a pid whose listeners were kicked. */
int  tcp_srv_was_kicked(unsigned int pid);
/* Drop every listener and connection owned by a dead process. */
void tcp_srv_reap(unsigned int pid);
/* Drop all listeners and connections (kexec / NIC reset). */
void tcp_srv_reset(void);

#endif
