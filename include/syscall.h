/* Syscall interface (int 0x80), shared by the kernel and ring-3 commands. */
#ifndef SYSCALL_H
#define SYSCALL_H

#define SYS_PUTSTR       1
#define SYS_GET_TICKS_MS 2
#define SYS_SLEEP_MS     3
#define SYS_EXIT         4

/* File service (see sys_fs.c).  Paths are absolute VFS paths; buffers live in
 * the calling process's address space (the kernel runs on its CR3, so no copy
 * in/out is needed). */
#define SYS_READ_FILE    5   /* (const char *path, void *buf, unsigned int max)
				-> bytes read, or <0 (SYS_E*) */
#define SYS_WRITE_FILE   6   /* (const char *path, const void *buf, unsigned int len)
				-> 0, or <0 */
#define SYS_LIST_DIR     7   /* (const char *path, unsigned int index,
				struct sys_dirent *out) -> 1 entry, 0 end, <0 */
#define SYS_UNLINK       8   /* (const char *path) -> 0, or <0 */
#define SYS_MKDIR        9   /* (const char *path) -> 0, or <0 */
#define SYS_RMDIR       10   /* (const char *path) -> 0, or <0 */
#define SYS_RENAME     131   /* (const char *from, const char *to) -> 0, or <0
				(same filesystem only; SYS_EXDEV otherwise) */
#define SYS_LIST_MOUNTS 11   /* (unsigned int index, struct sys_mount *out)
				-> 1 mount, 0 end */

/* Kernel-state info for the info commands (see sys_info.c). */
#define SYS_MEMINFO      12  /* (struct sys_meminfo *out) -> 0 */
#define SYS_E820         13  /* (unsigned int index, struct sys_e820 *out)-> 1, 0 */
#define SYS_MOUSEINFO    14  /* (struct sys_mouseinfo *out) -> 1 when present */
#define SYS_STORAGE_INFO 15  /* (struct sys_storage_info *out) -> 0;
				refreshes the mount cache like `storage` did */
#define SYS_BLKDEV       16  /* (unsigned int index, struct sys_blkdev *out) */

/* Network service (see sys_net.c): the stack and NIC drivers stay in the
 * kernel; user commands get the configuration, the DNS/DHCP clients and the
 * raw frame paths (so the packet-level commands port unchanged). */
#define SYS_NET_INFO      17  /* (struct sys_netinfo *out) -> 1 = NIC present */
#define SYS_NET_PRINT_INFO 18 /* the driver's status lines */
#define SYS_NET_ACQUIRE   19  /* take the receiver for this process (0/-1) */
#define SYS_NET_RELEASE   20
#define SYS_NET_MAC       21  /* (unsigned char mac[6]) -> 0/-1 */
#define SYS_NET_GET_IP    22  /* (unsigned char ip[4]) */
#define SYS_NET_SET_IP    23  /* (const unsigned char ip[4]) */
#define SYS_NET_GET_MASK  24
#define SYS_NET_GET_GW    25
#define SYS_NET_GET_DNS   26
#define SYS_NET_SET_DNS   27
#define SYS_NET_TX        28  /* (const void *buf, unsigned len) -> 0/-1 */
#define SYS_NET_RX        29  /* (void *buf, unsigned max) -> len/-1 */
#define SYS_NET_DECODE    30  /* (const void *buf, unsigned len): one line */
#define SYS_NET_REPLY     31  /* (in, len, out, max) -> reply length / 0 */
#define SYS_NET_LOOPBACK  32  /* (int on) -> 0/-1 */
#define SYS_NET_REGS      33  /* the driver's register dump */
#define SYS_NET_RESET     34  /* driver re-init */
#define SYS_DHCP_RUN      35  /* (timeout_ms) -> dhcp_run() result */
#define SYS_DHCP_INFO     36  /* (unsigned char ip[4], unsigned *lease) -> 1 */
#define SYS_DNS_RESOLVE   37  /* (name, unsigned char ip[4]) -> 0; caller owns */
#define SYS_NETLOG        38  /* (const char *text) -> 0/-1 */
#define SYS_NETLOG_CONF   39  /* (int enabled_or_-1, const ip[4] or NULL) */

/* TCP client (see sys_net.c/tcp.c): one connection at a time; the caller
 * must own the NIC (SYS_NET_ACQUIRE). */
#define SYS_TCP_CONNECT   40  /* (mac[6], ip[4], port) -> 0/-1/-2/-3 */
#define SYS_TCP_PEER_MSS  41  /* () -> the peer's MSS of the current conn */
#define SYS_TCP_SEND      42  /* (buf, len) -> 0/-1/-2/-3 */
#define SYS_TCP_RECV      43  /* (buf, max, timeout_ms) -> >0/0/-1/-2 */
#define SYS_TCP_CLOSE     44  /* () */
#define SYS_NET_NEXT_HOP  45  /* (dst[4], hop[4]) */
#define SYS_NET_ARP       46  /* (ip[4], mac[6]) -> 0/-1/-2 (net_arp_resolve) */
#define SYS_NET_CONFIGURED 47 /* () -> 1 when an IP address is set */
#define SYS_GETCWD       48  /* (char *buf, unsigned max) -> 0; the caller's cwd */

/* Process snapshot for the `top` command (see process.c). */
#define SYS_PROCINFO     49  /* (unsigned int index, struct sys_procinfo *out)
				-> 1 when found, 0 at the end of the table */
#define SYS_KEY_POLL     55  /* () -> 0 none, ASCII, or IO_KEY_* for the caller's window */
#define SYS_RTC_HMS      56  /* (struct sys_time *out): local wall clock, 0/-1 */
#define SYS_RTC_GET     104  /* (struct sys_datetime *out) -> 0/-1 */
#define SYS_RTC_SET     105  /* (const struct sys_datetime *in) -> 0/-1 */
#define SYS_NTP_SYNC    106  /* (const char *server, unsigned timeout_ms,
				struct sys_datetime *out) -> SYS_NTP_*;
				the service owns the NIC for the duration */

/* SYS_NTP_SYNC results. */
#define SYS_NTP_OK       0
#define SYS_NTP_ENONIC  (-1)  /* no NIC */
#define SYS_NTP_ENAME   (-2)  /* server name could not be resolved */
#define SYS_NTP_EARP    (-3)  /* no ARP reply for the next hop */
#define SYS_NTP_ETX     (-4)  /* NIC transmit failed */
#define SYS_NTP_ETIMEOUT (-5) /* no NTP reply */
#define SYS_NTP_EREPLY  (-6)  /* malformed, unsynchronised or KoD reply */
#define SYS_NTP_EBUSY   (-7)  /* another process owns the receiver */

/* Window-manager service (see wm_abi.h).  Only init's child named "wm" may
 * attach and call the WM_* entries; ordinary commands get -1. */
#define SYS_WM_ATTACH      57  /* (struct wm_screen_info *out) -> 0/-1 */
#define SYS_WM_INFO        58  /* (index, struct wm_window_info *out) -> 1/0/-1 */
#define SYS_WM_MAP         59  /* (index, struct wm_map_info *out) -> 0/-1 */
#define SYS_WM_ACK         60  /* (index, dirty_seq) -> 0/-1 */
#define SYS_WM_FOCUS       61  /* (index) -> 0/-1 */
#define SYS_WM_SET_GEOM    62  /* (index, struct wm_geom *in) -> 0/-1 */
#define SYS_WM_CREATE_TERM 63  /* () -> index / -1 */
#define SYS_WM_CLOSE       64  /* (index) -> 0/-1 */
#define SYS_WM_POLL        65  /* (struct wm_status *out) -> 0/-1 */
#define SYS_WM_BEGIN       66  /* () -> 0/-1; erase cursor, frame active */
#define SYS_WM_PRESENT     67  /* (struct wm_present_info *in) -> 0/-1 */
#define SYS_WM_SYNC        68  /* () -> 0/-1; run deferred gfx cleanup */
#define SYS_RTC_DATETIME   69  /* (char *buf, unsigned max): local wall clock
				  "YYYY-MM-DD HH:MM:SS" -> 0/-1 */
#define SYS_WIN_CREATE     70  /* (struct win_create *in, struct win_info *out) */
#define SYS_WIN_PRESENT    71  /* (const struct wm_win_present *in) -> 0/-1;
				  NULL or w/h 0 publishes the whole canvas */
#define SYS_WIN_CLOSE      72  /* () -> 0/-1; close the caller's window */
#define SYS_WM_RESIZE      83  /* (index, struct wm_size *content) -> 0/-1 */
#define SYS_WIN_INFO       84  /* (struct win_info *out) -> 0/-1 */
#define SYS_WIN_ACK_RESIZE 85  /* () -> 0/-1; swap in the pending canvas */
#define SYS_WIN_POINTER    86  /* (struct win_pointer *out) -> 0/-1 */
#define SYS_WIN_EVENT      87  /* (struct win_event *out) -> 1 event, 0 none */
#define SYS_WIN_SCROLL     109 /* (struct win_scroll *out) -> 1 delta, 0 none, -1 */
#define SYS_WIN_RESIZE_SELF 115 /* (int w, int h) -> 0/-1; resize the caller's canvas */
#define SYS_SCREEN_INFO   116 /* (struct sys_screen *out) -> 0/-1 */
#define SYS_WIN_SET_CURSOR 117 /* (int shape) -> 0/-1; the caller's content
				  cursor (enum cursor_shape, cursor_abi.h) */
#define SYS_WM_SET_CURSOR 118 /* (int shape | CURSOR_NO_OVERRIDE) -> 0/-1;
				  WM only: cursor for its chrome/drags */
#define SYS_WM_MOUSE_CAPTURE 121 /* (int on) -> 0/-1; WM only: own the pointer
				    while it drags or resizes a window */
#define SYS_WM_WALLPAPER  123 /* (int op) -> 0/<0; op 1 = a client installed a
				 new wallpaper, bump wm_status.wallpaper_seq */

/* Storage management (see sys_fs.c, the `disks` app).  SYS_BLK_READ reads one
 * raw 512-byte sector of block device `index` (SYS_BLKDEV order) so ring 3
 * can show the partition table; it waits for a format/rescan like a file
 * operation.  SYS_MOUNT_CTL sets the per-volume mount policy (mount point
 * name, read-only, not mounted) and remounts the device at once.  Policies
 * live in RAM; the boot scan loads SYS_MOUNT_CFG_PATH from /data. */
#define SYS_BLK_READ      119 /* (index, lba, void *buf512) -> 0/<0 */
#define SYS_MOUNT_CTL     120 /* (op, a2, a3) */

/* Kernel boot logs (the `bootscan` window's tabs).  a1 is
 * SYS_BOOTLOG_OP(source, kind):
 *   STAT fills struct sys_bootlog, READ copies from absolute byte offset a2
 *   into the caller's SYS_BOOTLOG_CHUNK buffer at a3 and returns the number
 *   of bytes (0 at the end, <0 when the range fell out of the source).
 * Sources: the direct-LFB boot console text, the always-on COM1 capture
 * (newest bytes kept) and the boot storage-scan kernel thread's own trail.
 * `start` is the absolute offset of the oldest byte still available; a
 * source drops old bytes when its buffer fills. */
#define SYS_BOOTLOG           122
#define SYS_BOOTLOG_BOOT      0
#define SYS_BOOTLOG_SERIAL    1
#define SYS_BOOTLOG_SCAN      2
#define SYS_BOOTLOG_SRC_COUNT 3
#define SYS_BOOTLOG_STAT      0
#define SYS_BOOTLOG_READ      1
#define SYS_BOOTLOG_OP(src, kind) ((src) * 2 + (kind))
#define SYS_BOOTLOG_CHUNK     1024

struct sys_bootlog {
	unsigned int total;      /* bytes ever written */
	unsigned int start;      /* absolute offset of the oldest available byte */
	unsigned int capacity;   /* buffer size in bytes (0: no log) */
	unsigned int active;     /* the producer can still append */
};
#define SYS_MOUNT_POLICY_SET 0 /* (const struct sys_mount_policy *) -> 0/<0 */
#define SYS_MOUNT_POLICY_GET 1 /* (index, struct sys_mount_policy *out) -> 1/0 */
#define SYS_BACKLIGHT     113 /* (int op, int value) -> percent / -1.
				  op 0 = get, 1 = set (5..100), 2 = step */
#define SYS_BACKLIGHT_GET  0
#define SYS_BACKLIGHT_SET  1
#define SYS_BACKLIGHT_STEP 2
#define SYS_CPUFREQ       114 /* (int mode) -> mode / -1.
				  -1 = get; AUTO/MIN/MAX/OFF set the
				  race-to-idle P-state governor. */
#define SYS_CPUFREQ_GET  (-1)
#define SYS_CPUFREQ_AUTO  0
#define SYS_CPUFREQ_MIN   1
#define SYS_CPUFREQ_MAX   2
#define SYS_CPUFREQ_FIXED 3
#define SYS_CPUFREQ_OFF   4

/* Per-process anonymous heap (see sys_mem.c).  One growable arena at
 * USER_HEAP_BASE (0x60000000), at most USER_HEAP_MAX (128 MB), freed when the
 * process exits.  SYS_MEM_ALLOC returns the base address, or <0.  Ring-3
 * commands use malloc/free (libc/malloc.c); these syscalls are the libc
 * backend (libc/ucmd_mem.c) and are not called by application code. */
#define SYS_MEM_ALLOC      88  /* (unsigned bytes) -> VA or <0 */
#define SYS_MEM_GROW       89  /* (unsigned total_bytes) -> 0/-1; new pages not zeroed */
#define SYS_MEM_FREE       90  /* () -> 0/-1 */

/* CPU temperature (see thermal.c): the hottest core's DTS reading. */
#define SYS_CPU_TEMP       91  /* (struct sys_cputemp *out) -> 0/-1 */

/* IT87xx Super I/O hardware monitor (see it87.c); read-only. */
#define SYS_SENSORS        92  /* (struct sys_sensors *out) -> 0/-1 */

/* TCP server (WebDAV, telnetd and user servers).
 *
 * Listeners are always shared: they run off the kernel receive pump (like a
 * TCP client), so several processes can listen on different ports while the
 * browser, DHCP and the netkexec watcher keep running.  Up to TCP_LISTEN_MAX
 * (8) ports are registered; a port belongs to one process.  A packet-level
 * command still takes the raw receiver, which closes every listener and
 * accepted connection: SYS_TCP_ACCEPT then returns -4 and the command sleeps
 * and calls SYS_TCP_LISTEN again after the raw command finished.
 *
 * SYS_TCP_ACCEPT promotes a handshake-complete connection and returns its
 * handle (> 0); it also selects that connection for the implicit
 * SEND/RECV/CLOSE/PEER calls.  A process may hold several connections
 * (accept more, then SYS_TCP_SELECT the one to work on). */
#define SYS_TCP_LISTEN     93  /* (port) -> 0/-1 */
#define SYS_TCP_ACCEPT     94  /* (port) -> conn > 0 / 0 none / -2 no
				  listener / -4 kicked by a raw command */
#define SYS_TCP_SRV_RECV   95  /* (buf, max, timeout_ms) -> >0/0/-1/-2/-4 */
#define SYS_TCP_SRV_SEND   96  /* (buf, len) -> 0/-1/-2/-3/-4 */
#define SYS_TCP_SRV_CLOSE  97
#define SYS_TCP_PEER       99  /* (ip[4], unsigned *port) -> 0/-1 (debug log) */
#define SYS_NET_SPEED     100  /* (mbps) -> 0; 0 = auto, 100 = force 100M */
#define SYS_NET_MAC_SET   101  /* (const mac[6]) -> 0/-1/-2 */
#define SYS_TCP_LISTEN_CLOSE 132 /* (port) -> 0/-1 */
#define SYS_TCP_SELECT    133  /* (conn handle) -> 0/-1; the implicit
				  server SEND/RECV/CLOSE/PEER target */

/* ThinkPad embedded-controller sensors (see tpec.c); read-only. */
#define SYS_TPEC_SENSORS  102  /* (struct sys_tpec_sensors *out) -> 0/-1 */

/* AC/battery snapshot from the board EC (see power_src.c, tpec.c and
 * cros_ec.c).  SYS_POWER_F_DETAIL also reads design capacity, the capacity
 * unit and the manufacturer/model/serial strings. */
#define SYS_POWER_INFO     103  /* (struct sys_powerinfo *out, flags) -> 0/-1 */
#define SYS_POWER_F_DETAIL 0x1

#define SYS_POWER_SRC_NONE 0
#define SYS_POWER_SRC_TPEC 1   /* ThinkPad H8 EC */
#define SYS_POWER_SRC_CROS 2   /* Chrome OS EC */
#define SYS_POWER_SRC_IDEAPAD 3  /* IdeaPad/Yoga ACPI EC (BAT1/ACAD) */
#define SYS_POWER_SRC_SONY 4    /* Sony VAIO DSDT EC (BAT0/THRM) */

/* Chrome OS EC temperature/fan/switch snapshot (see cros_ec.c). */
#define SYS_CROS_EC_SENSORS 107  /* (struct sys_cros_sensors *out) -> 0/-1 */

/* Current process id (used for per-process temporary paths). */
#define SYS_GETPID        108  /* () -> pid */

/* Intel 7265D/3165 and 6200/6300 WiFi (wifi.c).  One multiplexed call: (op, a2, a3). */
#define SYS_WIFI          110
#define SYS_WIFI_UP          0  /* () -> 0 / -1: load firmware, read NVM */
#define SYS_WIFI_STATUS      1  /* (struct sys_wifi_status *out) -> 0/-1 */
#define SYS_WIFI_SCAN        2  /* () -> 0 / -1: start a scan */
#define SYS_WIFI_RESULTS     3  /* (struct sys_wifi_bss *out, max) -> n,
				   -2 while the scan is still running */
#define SYS_WIFI_CONNECT     4  /* (const struct sys_wifi_connect *) ->
				   0 associated, -1 failed (auth/assoc) */
#define SYS_WIFI_DISCONNECT  5  /* (a3: 1 = user-initiated) -> 0; a user
				   disconnect also stops the automatic WiFi
				   fallback (a wired link stays preferred) */
#define SYS_WIFI_EAPOL_RX    6  /* (buf, max) -> len, 0 none, -1 */
#define SYS_WIFI_EAPOL_TX    7  /* (buf, len) -> 0/-1 (EAPOL PDU) */
#define SYS_WIFI_SET_KEY     8  /* (const struct sys_wifi_key *) -> 0/-1 */
#define SYS_WIFI_AUTHORIZE   9  /* (a3: 1 = automatic helper) -> 0/-1: open the
				   data port and make the WiFi card the active
				   netdev.  An automatic join is refused while a
				   wired link is up or a manual NIC choice holds;
				   a manual one pauses the link policy (netmgr). */
#define SYS_WIFI_SET_PTK    10  /* (const struct sys_wifi_ptk *) -> 0/-1 */
#define SYS_WIFI_GET_PTK    11  /* (struct sys_wifi_ptk *out, conn_id) ->
				   0/-1: the background rekey helper */

#define SYS_WIFI_SEC_OPEN    0
#define SYS_WIFI_SEC_PSK     1  /* RSN, PSK AKM, CCMP pairwise + group */
#define SYS_WIFI_SEC_OTHER   2  /* WEP/WPA1/TKIP/802.1X/SAE: unsupported */

/* NIC list and selection for the ring-3 network menu.  The list probes every
 * registered driver, so only devices that are actually present are returned;
 * `kind` picks the menu icon (wired, WiFi, USB tethering). */
#define SYS_NET_DEVLIST  111  /* (struct sys_netdev *out, max) -> count */
#define SYS_NET_SELECT   112  /* (const char *name) -> 0/-1 */

#define SYS_NETDEV_WIRED 0
#define SYS_NETDEV_WIFI  1
#define SYS_NETDEV_USB   2

#define SYS_WIFI_ST_DOWN     0
#define SYS_WIFI_ST_IDLE     1  /* firmware up, not associated */
#define SYS_WIFI_ST_ASSOC    2  /* associated, port closed */
#define SYS_WIFI_ST_LINK     3  /* associated, data port open */

/* Stat one path (the file service has no open handle). */
#define SYS_FS_STAT        98  /* (path, struct sys_stat *out) -> 0/<0 */

/* Terminal / process services used by the ring-3 shell. */
#define SYS_TTY_CREATE     73  /* () -> tty id 1..TTY_MAX / -1; binds the caller */
#define SYS_TTY_READ       74  /* (id, buf, max) -> bytes / 0 / -1 */
#define SYS_SPAWN          75  /* (const struct sys_spawn *in) -> pid / <0 */
#define SYS_SPAWN_KCMD     76  /* (name, arg, tty) -> pid / <0 */
#define SYS_ALIVE          77  /* (pid) -> 1/0 */
#define SYS_KILL           78  /* (pid) -> 0 / -1 / -2 (init protected);
				  kills the whole subtree */
#define SYS_CHDIR          79  /* (path) -> 0/-1 */
#define SYS_WIN_KEY_WAIT   80  /* (timeout_ms) -> key / 0 timeout / -1 */
#define SYS_SCHEDINFO      81  /* (struct sys_schedinfo *out) -> 0/-1 */

/* Spawn flags.  The default parent is the caller; DETACH attaches the child
 * to the caller's parent (the terminal/WM session) instead, or to 0 when that
 * parent is absent/dead. */
#define SYS_SPAWN_DETACH   0x1

struct sys_spawn {
	const char *path;
	const char *arg;
	const char *cwd;
	unsigned int tty;
	unsigned int flags;      /* SYS_SPAWN_* */
};

/* Init control-channel support.  SYS_TTY_ALLOC creates a tty owned by the
 * caller without rebinding its own stdout; SYS_TTY_WRITE is a non-blocking
 * write to any valid tty (init's control channel and client response rings);
 * SYS_TTY_CLOSE frees a tty the caller owns.  TTY_MAX is 16. */
#define SYS_TTY_ALLOC     124 /* () -> tty id 1..TTY_MAX / -1 */
#define SYS_TTY_WRITE     125 /* (id, buf, len) -> 0/-1 (no partial writes) */
#define SYS_TTY_CLOSE     126 /* (id) -> 0/-1; owner only */
#define SYS_IS_INIT       127 /* () -> 1 when the caller is the kernel's init */

/* Window-manager preferences (SYS_WM_PREFS: op 0 = struct wm_prefs *out,
 * op 1 = const struct wm_prefs *in) and the Settings launcher request. */
#define SYS_WM_PREFS       128
#define SYS_WM_PREFS_GET   0
#define SYS_WM_PREFS_SET   1
#define SYS_WM_OPEN_SETTINGS 129 /* (int WM_SETTINGS_* section) -> 0/-1 */
/* Select which of the caller's windows the implicit-window calls
 * (SYS_WIN_PRESENT/INFO/POINTER/EVENT/SCROLL/CLOSE/ACK_RESIZE/RESIZE_SELF/
 * SET_CURSOR/KEY_WAIT, SYS_KEY_POLL) act on: a window id from
 * struct win_info.id, or -1 for the primary (first non-dialog) window. */
#define SYS_WIN_SELECT    130 /* (int id) -> 0/-1 */

/* Time zone (kernel/tzconf.c).  The CMOS RTC, time_t and NTP stay UTC; the
 * zone is applied wherever civil time is shown or edited.  One multiplexed
 * call: (op, a2, a3).  SYS_TZ_LOCAL reads the RTC and returns the local
 * wall clock with the offset/abbreviation in effect. */
#define SYS_TZ            134
#define SYS_TZ_GET           0 /* (struct sys_tz *out) -> 0/-1 */
#define SYS_TZ_SET           1 /* (const struct sys_tz *in) -> 0/-1; only
				  name/posix are used, the spec is validated */
#define SYS_TZ_LOCAL         2 /* (struct sys_local_time *out) -> 0/-1 */
#define SYS_RTC_SET_LOCAL 135  /* (const struct sys_datetime *local) -> 0/-1:
				  interpret the fields as local time and write
				  the UTC RTC */
#define SYS_TZ_CFG_DATA   "/data/TZ.CFG"
#define SYS_TZ_CFG_SHARE  "/share/tz.cfg"
#define SYS_TZ_CFG_MAGIC  "NBTZ1\n"

struct sys_netinfo {
	unsigned int present;
	unsigned char mac[6];
	unsigned char ip[4];
	unsigned char mask[4];
	unsigned char gw[4];
	unsigned char dns[4];
	unsigned int mirror_on;
	unsigned char mirror_host[4];
	char name[8];
	char chip[16];
	unsigned int link;       /* active netdev reports a usable link */
	unsigned int rx_bytes;   /* frame bytes received since boot (wraps) */
	unsigned int tx_bytes;   /* frame bytes sent since boot (wraps) */
};

/* One selectable NIC (see SYS_NET_DEVLIST). */
struct sys_netdev {
	char name[8];
	char chip[24];
	unsigned int kind;       /* SYS_NETDEV_* */
	unsigned int active;
	unsigned int link;
};

/* Framebuffer dimensions for popover sizing (see SYS_SCREEN_INFO). */
struct sys_screen {
	unsigned int width;
	unsigned int height;
};

/* Error codes returned by the file syscalls. */
#define SYS_EIO     (-1)     /* disk I/O error */
#define SYS_ENODEV  (-2)     /* no such device / unusable path prefix */
#define SYS_ENOFS   (-3)     /* device exists but has no mounted filesystem */
#define SYS_ENOENT  (-4)     /* file/directory not found */
#define SYS_EINVAL  (-5)     /* path is not valid for this operation */
#define SYS_EWRITE  (-6)     /* write refused (full, or FAT rejected it) */
#define SYS_EROFS   (-7)     /* read-only filesystem (ramfs) */
#define SYS_ENOSPC  (-8)     /* no space left on the filesystem */
#define SYS_EXDEV   (-9)     /* rename/move across different filesystems */
#define SYS_EBADF   (-10)    /* no such open file handle */
#define SYS_ESTALE  (-11)    /* the mount changed under the handle (remount,
			      * format, unlink/rename): reopen the path */
#define SYS_EEXIST  (-12)    /* O_CREAT|O_EXCL and the path already exists */
#define SYS_EISDIR  (-13)    /* file I/O on a directory */
#define SYS_ENOTDIR (-14)    /* a path component is not a directory */
#define SYS_EFBIG   (-15)    /* offset/file size beyond the 32-bit VFS limit */

/* ---- open file handles (SYS_OPEN/READ/WRITE/SEEK/CLOSE/FSTAT/...) ----
 * SYS_OPEN flags select read/write access and creation/truncation; the fd
 * is 0..SYS_FD_MAX-1 and negative values are SYS_E*.  Handles are per
 * process, not inherited by children, and closed by the kernel when the
 * process dies.  Reads and writes are ordinary short syscalls: a caller that
 * wants to keep the system responsive and show progress uses bounded chunks.
 * SYS_SEEK may move past EOF; a later write zero-fills the gap.  Positions
 * and file sizes are 32-bit (SYS_SEEK's signed offset gives a 2 GiB practical
 * seek ceiling).  SYS_PREAD/SYS_PWRITE act at an explicit offset without
 * moving the handle position. */
#define SYS_OPEN   138  /* (const char *path, unsigned int flags) -> fd/<0 */
#define SYS_READ   139  /* (int fd, void *buf, unsigned int len) -> bytes/0/<0 */
#define SYS_SEEK   140  /* (int fd, int off, int whence) -> new position/<0 */
#define SYS_CLOSE  141  /* (int fd) -> 0/<0 */
#define SYS_FSTAT  142  /* (int fd, struct sys_stat *out) -> 0/<0 */
#define SYS_WRITE  147  /* (int fd, const void *buf, unsigned int len) -> bytes/<0 */
#define SYS_FTRUNCATE 148 /* (int fd, unsigned int size) -> 0/<0 */
#define SYS_PREAD  149  /* (const struct sys_rw *in) -> bytes/<0 */
#define SYS_PWRITE 150  /* (const struct sys_rw *in) -> bytes/<0 */

/* SYS_PREAD/SYS_PWRITE request: offset-capable I/O with the 3-argument
 * syscall ABI. */
struct sys_rw {
	int fd;
	void *buf;
	unsigned int len;
	unsigned int off;
};

#define SYS_O_RDONLY   0x0
#define SYS_O_WRONLY   0x1
#define SYS_O_RDWR     0x2
#define SYS_O_ACCMODE  0x3
#define SYS_O_CREAT    0x40
#define SYS_O_EXCL     0x80
#define SYS_O_TRUNC    0x100
#define SYS_O_APPEND   0x200
#define SYS_SEEK_SET   0
#define SYS_SEEK_CUR   1
#define SYS_SEEK_END   2
#define SYS_FD_MAX     16

/* One directory entry.  `name` is a display name: raw 8.3 for short-only FAT
 * entries (space padded, `raw_83` set) or the plain name for VFAT long-name
 * entries and name-string filesystems such as ramfs and /share. */
struct sys_dirent {
	char name[256];
	unsigned int size;
	unsigned int is_dir;
	unsigned int raw_83;
};

/* One mounted filesystem (for `ls /`). */
struct sys_mount {
	char name[16];
	char type[8];           /* "FAT12", "FAT16", "FAT32", "ext4", "ramfs" */
	unsigned int total_sectors;
	char label[17];
	unsigned int ro;
	char dev[16];           /* source block device ("" for ramfs/share) */
	char key[16];           /* default name of the volume ("ide0p1"); the
				   mount-policy key */
};

/* Mount policy of one volume, keyed by its default mount name: "ide0p1" for
 * MBR partition 1 of ide0, "floppy0"/"usb0" for a whole-device volume.  A
 * policy with no name and no flags is removed. */
#define SYS_MOUNT_NOAUTO 0x1    /* do not mount this volume */
#define SYS_MOUNT_RO     0x2    /* mount read-only */
#define SYS_MOUNT_POLICY_MAX 16
struct sys_mount_policy {
	char key[16];
	char name[16];          /* mount point override; "" = default */
	unsigned int flags;     /* SYS_MOUNT_* */
};

/* Saved policies: an 8-byte "NBMNT1\n\0" header and up to
 * SYS_MOUNT_POLICY_MAX struct sys_mount_policy records. */
#define SYS_MOUNT_CFG_PATH  "/data/MOUNTS.CFG"
#define SYS_MOUNT_CFG_MAGIC "NBMNT1\n"

/* Result of SYS_FS_STAT. */
struct sys_stat {
	unsigned int size;
	unsigned int is_dir;
	unsigned int ro;
};

struct sys_meminfo {
	unsigned int total_kb;
	unsigned int free_pages;
	unsigned int page_size;
	unsigned int e820_count;
	unsigned int high_free_pages;   /* free frames above 1 GB */
	unsigned int uncached_high_mb;  /* highmem the MTRRs leave non-WB
					 * (withheld from the allocator) */
	unsigned int uncached_low_mb;   /* lowmem RAM the MTRRs leave non-WB */
};

/* One live process, for `top`/`process` (PROC_NAME_LEN = 12).
 * cpu_ticks/life_ticks are PIT ticks (1 kHz), so lifecycle percentages can be
 * derived. */
struct sys_procinfo {
	unsigned int pid;
	unsigned int parent_pid;  /* 0 = root/detached */
	unsigned int state;       /* PROC_*: 1 ready, 2 running, 4 sleep, 5 block */
	unsigned int cpu_ticks;   /* ticks spent as the running process */
	unsigned int life_ticks;  /* ticks since creation, >= 1 */
	unsigned int pages;       /* resident 4 KB pages (stack + dir + user) */
	unsigned int weight;      /* CFS weight, 1..SCHED_WEIGHT_MAX */
	unsigned int cpu;         /* CPU id, or 0xFFFFFFFF when not running */
	char name[12];
	unsigned int kernel_thread; /* 1 = kernel thread (not a ring-3 program) */
};

/* Scheduler counters for `top` and the `sched` command. */
struct sys_schedinfo {
	unsigned int ncpus;
	unsigned int runnable;
	unsigned int sleeping;
	unsigned int blocked;
	unsigned int zombies;
	unsigned int switches;
	unsigned int wakeups;
	unsigned int idle_ticks;
	unsigned int slice_ticks;
};

/* CPU temperature snapshot (see thermal.c).  temp_c is the hottest core's
 * last DTS sample; a negative value means no Intel DTS is available.  delta_c
 * and status are from the CPU that serviced the syscall (for diagnostics).
 * cpu_temp_c[] holds the per-logical-CPU cached samples. */
#define SYS_CPU_MAX 8
struct sys_cputemp {
	int temp_c;
	int tjmax_c;
	int delta_c;
	unsigned int status;
	int cpu_temp_c[SYS_CPU_MAX];
	unsigned int ncpus;
};

/* IT87xx hardware monitor snapshot (temps are signed; -128 = unconnected). */
struct sys_sensors {
	unsigned int present;
	unsigned int chip_id;
	unsigned int base;
	unsigned int temp_enable;
	unsigned int temp_extra;
	int temp_c[3];
	unsigned int fan_rpm[3];
};

/* ThinkPad embedded-controller snapshot (see tpec.c).  temp_c[] follows
 * thinkpad_acpi's temp1..temp16 (EC 0x78..0x7F, then 0xC0..0xC7); -128 means
 * the sensor is not present.  fan_level is the raw EC 0x2F value. */
#define SYS_TPEC_TEMP_MAX 16
struct sys_tpec_sensors {
	unsigned int present;
	char vendor[16];
	char product[32];
	char version[32];
	int temp_c[SYS_TPEC_TEMP_MAX];
	unsigned int fan_rpm;
	unsigned int fan_level;
};

/* AC/battery snapshot.  rate is the signed present rate in the same unit as
 * the capacities; unit_mwh (when unit_known) selects mWh/mW vs mAh/mA.
 * percent is valid only when percent_valid is set.  cycle_count/serial are
 * zero/empty when the backend does not provide them. */
#define SYS_POWER_BATT_MAX 2
struct sys_battery {
	unsigned int present;
	unsigned int error;
	unsigned int status;      /* raw EC status/flags byte */
	unsigned int charging;
	unsigned int discharging;
	unsigned int percent;
	unsigned int percent_valid;
	unsigned int remaining;
	unsigned int full;
	unsigned int design;
	unsigned int voltage_mv;
	int rate;
	unsigned int unit_known;
	unsigned int unit_mwh;
	char manufacturer[16];
	char model[16];
	unsigned int cycle_count;
	char serial[16];
};

struct sys_powerinfo {
	unsigned int present;     /* a supported EC was found */
	unsigned int source;      /* SYS_POWER_SRC_* */
	int ac_online;            /* -1 unknown, 0 offline, 1 online */
	unsigned int ec_rev;
	char vendor[16];
	char product[32];
	char version[32];
	unsigned int battery_count;
	struct sys_battery battery[SYS_POWER_BATT_MAX];
};

/* Chrome OS EC board sensors (see cros_ec.c).  temp_c[] is -128 when the
 * sensor is absent/unavailable; fan_present is a bitmask over fan_rpm[].
 * switches follows EC_MEMMAP_SWITCHES (bit 0 lid open, bit 1 power button). */
#define SYS_CROS_TEMP_MAX 24
#define SYS_CROS_FAN_MAX 4
struct sys_cros_sensors {
	unsigned int present;
	unsigned int acpi_version;
	unsigned int battery_version;
	unsigned int thermal_version;
	int temp_c[SYS_CROS_TEMP_MAX];
	unsigned int fan_rpm[SYS_CROS_FAN_MAX];
	unsigned int fan_present;
	unsigned int fan_duty;     /* 0xff = automatic */
	unsigned int switches;
};

/* Wall clock for the ring-3 clock (see rtc.c). */
struct sys_time {
	unsigned int hour;     /* 0-23 */
	unsigned int minute;   /* 0-59 */
	unsigned int second;   /* 0-59 */
};

/* Full RTC wall clock for `date` and the Date & Time app.  SYS_RTC_GET/SET
 * are UTC (the CMOS clock); the local civil time is SYS_TZ_LOCAL.  The CMOS
 * RTC stores a two-digit year; the kernel expands it with a 1970-2069 window
 * (70-99 -> 1900s, 00-69 -> 2000s), so a dead-battery default such as 1980
 * or 1990 reads correctly.  SYS_RTC_SET accepts the same range. */
struct sys_datetime {
	unsigned int year;     /* 1970-2069 */
	unsigned int month;    /* 1-12 */
	unsigned int day;      /* 1-31 */
	unsigned int hour;     /* 0-23 */
	unsigned int minute;   /* 0-59 */
	unsigned int second;   /* 0-59 */
	unsigned int wday;     /* 0 = Sunday */
};

/* Time zone (SYS_TZ).  The RTC, time_t and NTP stay UTC; this is the civil
 * time applied on top.  The field sizes mirror TZ_NAME_MAX/TZ_SPEC_MAX/
 * TZ_ABBR_MAX in common/tz.h; the kernel statically asserts they agree. */
struct sys_tz {
	char name[24];       /* "Europe/Berlin" (a label, not a tzdata key) */
	char posix[48];      /* "CET-1CEST,M3.5.0,M10.5.0/3" */
	int offset_min;      /* in effect now, minutes east of UTC */
	int isdst;           /* DST is in effect now */
	char abbrev[8];      /* "CEST" */
	unsigned int seq;    /* bumped by every successful SYS_TZ_SET */
};

/* The RTC read through the zone (SYS_TZ_LOCAL): the civil fields are local. */
struct sys_local_time {
	struct sys_datetime dt;
	int offset_min;
	int isdst;
	char abbrev[8];
	unsigned int seq;
};

/* /data/TZ.CFG: SYS_TZ_CFG_MAGIC followed by this record.  Written by the
 * Settings app and the `tz` command, loaded by the kernel after the mounts. */
struct sys_tz_file {
	char magic[8];
	char name[24];
	char posix[48];
};

struct sys_e820 {
	unsigned int base;      /* low 32 bits, as meminfo always printed */
	unsigned int length;
	unsigned int type;
};

struct sys_mouseinfo {
	unsigned int present;
	unsigned int ps2;
	unsigned int ps2_id;
	unsigned int ps2_packet_size;
	unsigned int ps2_streaming;
	unsigned int usb;
	unsigned int usb_ctrl;
	unsigned int usb_addr;
	unsigned int usb_ep;
	unsigned int usb_mps;
	unsigned int usb_low;
	unsigned int usb_keyboard;
	unsigned int usb_report;   /* 0 boot, 1 report, 2 Logitech DJ */
	unsigned int usb_wheel;    /* the active USB mouse has a wheel */
	unsigned int cursor_visible;
	char hcd[8];
	char backend[16];
	unsigned int touchpad;
	unsigned int tp_vendor;
	unsigned int tp_product;
};

struct sys_storage_info {
	unsigned int ahci_present;
	unsigned int blkdev_count;
};

struct sys_blkdev {
	char name[8];
	char model[41];
	unsigned int kind;       /* 0 = floppy, 1 = IDE, 2 = SATA, 3 = MMC, 4 = USB */
	unsigned int present;
	unsigned int total_sectors;
};

struct sys_wifi_bss {
	unsigned char bssid[6];
	unsigned char channel;
	signed char rssi;              /* dBm */
	unsigned short beacon_int;     /* TU */
	unsigned short capab;
	unsigned char dtim;
	unsigned char security;        /* SYS_WIFI_SEC_* */
	unsigned char ssid_len;
	unsigned char rsn_len;         /* AP's RSN IE (id/len included) */
	unsigned char ssid[32];
	unsigned char rsn[64];
};

struct sys_wifi_status {
	int state;                     /* SYS_WIFI_ST_* */
	unsigned char mac[6];
	unsigned char bssid[6];
	unsigned char channel;
	signed char rssi;
	unsigned char ssid_len;
	unsigned char present;         /* card found on PCI */
	unsigned char ssid[32];
	char chip[24];
	char fw[24];
	char detail[24];               /* firmware state / last error */
	unsigned int rx_frames, tx_frames, rx_dropped;
	unsigned int conn_id;          /* bumped by every SYS_WIFI_CONNECT */
};

struct sys_wifi_connect {
	unsigned char bssid[6];
	unsigned char channel;
	unsigned char ssid_len;
	unsigned short beacon_int;
	unsigned char dtim;
	unsigned char ie_len;          /* our RSN IE for the assoc request */
	unsigned char ssid[32];
	unsigned char ie[64];
};

struct sys_wifi_key {
	int pairwise;                  /* 1 = TK, 0 = GTK */
	int keyidx;                    /* GTK key id 1..3 */
	unsigned char key[16];
	unsigned char rsc[8];          /* GTK receive sequence counter */
};

/* The PTK and EAPOL replay counter kept for the `wifi __keep` helper. */
struct sys_wifi_ptk {
	unsigned int conn_id;
	unsigned char ptk[48];
	unsigned char replay[8];
};

/* Sound (see kernel/audio.h and kernel/pcm.c).  One process owns the stream
 * between OPEN and CLOSE; playback is 16-bit signed little-endian stereo at
 * the rate OPEN reports, queued with SYS_AUDIO_WRITE (which blocks while the
 * ring is full).  SYS_AUDIO_CTL multiplexes the control ops. */
#define SYS_GFX_FILL      143 /* (const struct wm_gfx_fill *in) -> 0/-1 */
#define SYS_GFX_COPY      144 /* (const struct wm_gfx_copy *in) -> 0/-1 */
#define SYS_GFX_CANVAS    145 /* (const struct wm_gfx_canvas *in) -> 0/-1 */

#define SYS_AUDIO_CTL     136
#define SYS_AUDIO_WRITE   137

#define SYS_AUDIO_INFO      0   /* (struct sys_audio_info *) -> 1 / 0 */
#define SYS_AUDIO_OPEN      1   /* (rate) -> achieved rate / SYS_AUDIO_EBUSY */
#define SYS_AUDIO_SET_RATE  2   /* (rate) -> achieved rate */
#define SYS_AUDIO_VOLUME    3   /* (0..100) -> applied volume */
#define SYS_AUDIO_STOP      4   /* () -> 0 */
#define SYS_AUDIO_TONE      5   /* (struct sys_audio_tone *) -> 0 */
#define SYS_AUDIO_CLOSE     6   /* () -> 0 */
#define SYS_AUDIO_EBUSY    (-10) /* another process owns the stream */
#define SYS_AUDIO_CAP_PCM16 0x1
#define SYS_AUDIO_CAP_TONE  0x2

struct sys_audio_info {
	unsigned int caps;      /* SYS_AUDIO_CAP_* */
	unsigned int rate;      /* current sample rate */
	unsigned int channels;  /* always 2 */
	unsigned int volume;    /* 0..100 */
	unsigned int ring;      /* ring bytes */
	unsigned int period;    /* bytes per period */
	unsigned int played;    /* bytes played since OPEN (low 32 bits) */
	unsigned int queued;    /* bytes still buffered (not played yet) */
	unsigned int underruns;
	char name[16];          /* backend, e.g. "via8233" */
};

struct sys_audio_tone {
	unsigned int hz;        /* 0 = silence */
	unsigned int ms;
};

/* PC gameport / analog joystick snapshot (see kernel/gameport.c).  The
 * SideWinder Standard's axes are X (bit 0), Y (bit 1) and throttle (bit 3);
 * buttons bit 0 is the trigger and bit 1 the thumb button. */
#define SYS_JOYSTICK      146 /* (struct sys_joystick *out) -> 1 present / 0 */
/* WM only: tell kernel_main to skip its bounded wait for the first terminal
 * frame (the WM is holding startup drawing until the /data wallpaper load
 * has had a chance to run in the background storage scan). */
#define SYS_WM_BOOT_DEFER 151 /* (int on) -> 0/-1 */
struct sys_joystick {
	unsigned int present;   /* gameport present and read succeeded */
	unsigned int axes;      /* present axis pulse bits (0x0b on SideWinder) */
	unsigned int x_us;
	unsigned int y_us;
	unsigned int throttle_us;
	unsigned int buttons;   /* active-high, bit0 = trigger, bit1 = thumb */
};

/* Generic ring-3 USB client (see kernel/sys_usb.c).  A session claims one
 * interface that no kernel driver owns; transfers use a lowmem bounce buffer
 * and are serialized through the USB core's bus claim.  `open` and `info`
 * describe the interface as enumerated, including its alternate setting and
 * bulk endpoints.  Control and bulk transfers are bounded to 2048 bytes per
 * call; callers split larger streams. */
#define SYS_USB            152
#define SYS_USB_OP_COUNT   0   /* -> number of interface records */
#define SYS_USB_OP_INFO    1   /* index -> struct sys_usb_iface in buf */
#define SYS_USB_OP_OPEN    2   /* index -> session handle in result */
#define SYS_USB_OP_CLOSE   3   /* handle -> 0 */
#define SYS_USB_OP_CTRL    4   /* control transfer, flags bit0 = IN */
#define SYS_USB_OP_BULK_OUT 5
#define SYS_USB_OP_BULK_IN  6
#define SYS_USB_OP_RESET   7   /* clear halt + reset endpoint, flags bit0 = IN */

#define SYS_USB_REQ_CTRL_IN    0x1
#define SYS_USB_REQ_ZERO_PACKET 0x2
#define SYS_USB_REQ_RESET_IN   0x1

#define SYS_USB_IF_KERNEL  0x1

#define SYS_USB_EBUSY      (-16)
#define SYS_USB_ETIMEDOUT  (-17)
#define SYS_USB_EACCESS    (-18)

struct sys_usb_iface {
	unsigned int ctrl;
	unsigned int addr;
	unsigned int mps;
	unsigned int low_speed;
	unsigned int port;
	unsigned int vendor;
	unsigned int product;
	unsigned int config;
	unsigned int iface;
	unsigned int alt;
	unsigned int cls;
	unsigned int subcls;
	unsigned int proto;
	unsigned int ep_in;       /* bulk IN endpoint number 1..15, 0 = none */
	unsigned int ep_in_mps;
	unsigned int ep_out;      /* bulk OUT endpoint number 1..15, 0 = none */
	unsigned int ep_out_mps;
	unsigned int flags;       /* SYS_USB_IF_* */
};

struct sys_usb_req {
	unsigned int op;
	unsigned int index;       /* interface index or session handle */
	unsigned int buf;         /* user buffer address */
	unsigned int len;
	unsigned int rt;
	unsigned int request;
	unsigned int value;
	unsigned int w_index;
	unsigned int ep;
	unsigned int mps;
	unsigned int timeout_ms;
	unsigned int flags;
	unsigned int result;      /* count, handle, bytes or negative error */
};

int syscall_dispatch(int num, int a1, int a2, int a3);

#endif
