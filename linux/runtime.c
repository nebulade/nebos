/* Shared runtime setup for browser-linux and curl-linux. */
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "runtime.h"
#include "fs.h"

struct linux_options linux_opts;
char linux_root[1024];
char linux_repo[1024];
char linux_curl_bin[1024];

static void dirname_in_place(char *p)
{
	char *slash = strrchr(p, '/');

	if (!slash) {
		strcpy(p, ".");
		return;
	}
	if (slash == p)
		slash[1] = '\0';
	else
		*slash = '\0';
}

static void exe_dir(char *out, size_t cap, const char *argv0)
{
	ssize_t n = readlink("/proc/self/exe", out, cap - 1);

	if (n > 0) {
		out[n] = '\0';
		dirname_in_place(out);
		return;
	}
	if (argv0 && argv0[0]) {
		snprintf(out, cap, "%s", argv0);
		dirname_in_place(out);
		return;
	}
	out[0] = '\0';
}

int linux_runtime_init(const char *argv0, const char *root)
{
	const char *env_root = getenv("NEBOS_LINUX_ROOT");
	const char *env_curl = getenv("NEBOS_LINUX_CURL");
	char exe[1024];

	if (!root || !root[0])
		root = env_root && env_root[0] ? env_root :
			"/tmp/opencode/nebos-browser-root";
	snprintf(linux_root, sizeof(linux_root), "%s", root);
	/* Drop a trailing slash except for "/". */
	if (strlen(linux_root) > 1 && linux_root[strlen(linux_root) - 1] == '/')
		linux_root[strlen(linux_root) - 1] = '\0';

	exe_dir(exe, sizeof(exe), argv0);
	snprintf(linux_repo, sizeof(linux_repo), "%s", exe);

	if (env_curl && env_curl[0])
		snprintf(linux_curl_bin, sizeof(linux_curl_bin), "%s", env_curl);
	else
		snprintf(linux_curl_bin, sizeof(linux_curl_bin), "%s/curl-linux",
			 exe);

	setenv("NEBOS_LINUX_ROOT", linux_root, 1);
	setenv("NEBOS_LINUX_CURL", linux_curl_bin, 1);

	if (linux_fs_init(linux_root) != 0) {
		fprintf(stderr, "browser-linux: cannot create profile root %s\n",
			linux_root);
		return -1;
	}
	return 0;
}
