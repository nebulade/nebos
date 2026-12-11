/* Automatic link policy: prefer a wired NIC whose cable reports link and fall
 * back to the saved WiFi networks, reacting to plug/unplug events at run time
 * (see netmgr.c and docs/network.html). */
#ifndef NETMGR_H
#define NETMGR_H

/* Start the policy after the boot DHCP attempt and the storage scan, so the
 * saved-network list on /data is mounted.  `dhcp_ran` says the current link
 * already had its address attempt (the boot DHCP or a retained kexec
 * configuration), so no second DHCP runs without a link change. */
void netmgr_start(int dhcp_ran);

/* Called from the kworker's housekeeping; rate-limited to one decision per
 * second and cheap (one link bit, at most one spawned helper). */
void netmgr_poll(void);

/* A user picked a NIC (`netdev`, the Settings Network page) or joined a
 * network by hand: suspend automatic switching until the next Ethernet link
 * change.  A disconnect uses netmgr_note_wifi_off() instead.  Ignored before
 * netmgr_start(). */
void netmgr_note_manual(void);

/* The user ran a manual `wifi disconnect`: stop joining saved networks until
 * a manual join, `netmgr auto on` or reboot, but keep preferring a wired
 * link whose cable is up. */
void netmgr_note_wifi_off(void);

/* 1 when an automatic WiFi join may take the NIC over: auto is on and no
 * manual selection is in effect.  Used by SYS_WIFI_AUTHORIZE. */
int netmgr_auto_allowed(void);

/* `netmgr [auto on|off]` shell command: state and the manual override. */
void program_netmgr_main(const char *arg);

#endif
