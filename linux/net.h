#ifndef LINUX_NET_H
#define LINUX_NET_H

#include "syscall.h"

int linux_net_dns(const char *name, unsigned char ip[4]);
int linux_net_connect(const unsigned char mac[6], const unsigned char ip[4],
		     unsigned int port);
int linux_net_send(const void *buf, unsigned int len);
int linux_net_recv(void *buf, unsigned int max, unsigned int timeout_ms);
void linux_net_close(void);
int linux_net_peer_mss(void);
void linux_net_info(struct sys_netinfo *out);

#endif
