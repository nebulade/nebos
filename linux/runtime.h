/* Shared state for the Linux browser harness. */
#ifndef LINUX_RUNTIME_H
#define LINUX_RUNTIME_H

#include <stddef.h>

struct linux_options {
	const char *root;
	const char *shot;
	unsigned int wait_ms;
	int headless;
	const char *keys;       /* --keys: scripted headless keystrokes */
	int width;
	int height;
};

extern struct linux_options linux_opts;
extern char linux_root[1024];
extern char linux_repo[1024];
extern char linux_curl_bin[1024];

/* Resolve the repo directory from /proc/self/exe, publish the profile root
 * and create its /share, /data and /ramfs/fonts layout. */
int linux_runtime_init(const char *argv0, const char *root);

#endif
