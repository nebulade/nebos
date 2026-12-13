/* Guest path mapping and the small file service behind SYS_*_FILE. */
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>

#include "runtime.h"
#include "fs.h"
#include "syscall.h"

static int mkdir_p(const char *path)
{
	char tmp[LINUX_PATH_MAX];
	size_t n;
	size_t i;

	n = strlen(path);
	if (n == 0 || n >= sizeof(tmp))
		return -1;
	memcpy(tmp, path, n + 1);
	if (tmp[n - 1] == '/')
		tmp[n - 1] = '\0';
	for (i = 1; tmp[i]; i++) {
		if (tmp[i] != '/')
			continue;
		tmp[i] = '\0';
		if (mkdir(tmp, 0755) != 0 && errno != EEXIST)
			return -1;
		tmp[i] = '/';
	}
	if (mkdir(tmp, 0755) != 0 && errno != EEXIST)
		return -1;
	return 0;
}

static int prefix(const char *path, const char *p)
{
	size_t n = strlen(p);

	return strncmp(path, p, n) == 0 &&
	       (path[n] == '\0' || path[n] == '/');
}

int guest_to_linux(const char *guest, char *out, size_t cap)
{
	if (!guest || !guest[0])
		return -1;
	if (guest[0] != '/') {
		/* Relative paths resolve against the harness cwd, like a
		 * normal Linux program. */
		snprintf(out, cap, "%s", guest);
		return 0;
	}
	if (prefix(guest, "/ramfs") || prefix(guest, "/share") ||
	    prefix(guest, "/data")) {
		int n = snprintf(out, cap, "%s%s", linux_root, guest);

		return (n > 0 && (size_t)n < cap) ? 0 : -1;
	}
	/* Any other absolute path is a real Linux path (testdata pages,
	 * /tmp files) and is passed through unchanged. */
	snprintf(out, cap, "%s", guest);
	return 0;
}

/* Expose <repo>/<dir> (or <cwd>/<dir>) as <root>/ramfs/<dir>, the way the
 * pack mounts the UI fonts and icons on the target. */
static void link_repo_dir(const char *root, const char *dir)
{
	char src[LINUX_PATH_MAX];
	char link[LINUX_PATH_MAX];
	struct stat st;

	snprintf(src, sizeof(src), "%s/%s", linux_repo, dir);
	if (access(src, R_OK) != 0) {
		char cwd[LINUX_PATH_MAX];

		if (getcwd(cwd, sizeof(cwd)))
			snprintf(src, sizeof(src), "%s/%s", cwd, dir);
	}
	snprintf(link, sizeof(link), "%s/ramfs/%s", root, dir);
	if (access(src, R_OK) == 0 && lstat(link, &st) != 0)
		symlink(src, link);
}

int linux_fs_init(const char *root)
{
	char path[LINUX_PATH_MAX];

	if (mkdir_p(root) != 0)
		return -1;
	snprintf(path, sizeof(path), "%s/share", root);
	if (mkdir_p(path) != 0)
		return -1;
	snprintf(path, sizeof(path), "%s/data", root);
	if (mkdir_p(path) != 0)
		return -1;
	snprintf(path, sizeof(path), "%s/ramfs", root);
	if (mkdir_p(path) != 0)
		return -1;

	link_repo_dir(root, "fonts");
	link_repo_dir(root, "icons");   /* built by `make icons/adwaita16.icn` */
	return 0;
}

int linux_fs_stat(const char *path, unsigned int *size, unsigned int *is_dir)
{
	char real[LINUX_PATH_MAX];
	struct stat st;

	if (guest_to_linux(path, real, sizeof(real)) != 0)
		return -1;
	if (stat(real, &st) != 0)
		return -1;
	if (size)
		*size = (unsigned int)st.st_size;
	if (is_dir)
		*is_dir = S_ISDIR(st.st_mode) ? 1u : 0u;
	return 0;
}

int linux_fs_read(const char *path, void *buf, unsigned int max)
{
	char real[LINUX_PATH_MAX];
	unsigned char *p = (unsigned char *)buf;
	unsigned int done = 0;
	int fd;

	if (guest_to_linux(path, real, sizeof(real)) != 0)
		return -1;
	fd = open(real, O_RDONLY);
	if (fd < 0)
		return -1;
	while (done < max) {
		ssize_t n = read(fd, p + done, max - done);

		if (n < 0) {
			if (errno == EINTR)
				continue;
			close(fd);
			return -1;
		}
		if (n == 0)
			break;
		done += (unsigned int)n;
	}
	close(fd);
	return (int)done;
}

/* ---- guest file handles ---- */

#define LINUX_FD_MAX 16

static int lfd[LINUX_FD_MAX] = { -1, -1, -1, -1, -1, -1, -1, -1,
				 -1, -1, -1, -1, -1, -1, -1, -1 };

static int lfd_valid(int fd)
{
	return fd >= 0 && fd < LINUX_FD_MAX && lfd[fd] >= 0;
}

int linux_fs_open(const char *path)
{
	char real[LINUX_PATH_MAX];
	int host, i;

	if (guest_to_linux(path, real, sizeof(real)) != 0)
		return SYS_ENOENT;
	host = open(real, O_RDONLY);
	if (host < 0)
		return SYS_ENOENT;
	for (i = 0; i < LINUX_FD_MAX; i++) {
		if (lfd[i] < 0) {
			lfd[i] = host;
			return i;
		}
	}
	close(host);
	return SYS_EINVAL;
}

int linux_fs_read_fd(int fd, void *buf, unsigned int len)
{
	unsigned char *p = (unsigned char *)buf;
	unsigned int done = 0;

	if (!lfd_valid(fd))
		return SYS_EBADF;
	while (done < len) {
		ssize_t n = read(lfd[fd], p + done, len - done);

		if (n < 0) {
			if (errno == EINTR)
				continue;
			return SYS_EIO;
		}
		if (n == 0)
			break;
		done += (unsigned int)n;
	}
	return (int)done;
}

int linux_fs_seek_fd(int fd, int off, int whence)
{
	int w = SEEK_SET;
	off_t r;

	if (!lfd_valid(fd))
		return SYS_EBADF;
	if (whence == SYS_SEEK_CUR)
		w = SEEK_CUR;
	else if (whence == SYS_SEEK_END)
		w = SEEK_END;
	else if (whence != SYS_SEEK_SET)
		return SYS_EINVAL;
	r = lseek(lfd[fd], (off_t)off, w);
	if (r < 0)
		return SYS_EINVAL;
	return (int)r;
}

int linux_fs_close_fd(int fd)
{
	if (!lfd_valid(fd))
		return SYS_EBADF;
	close(lfd[fd]);
	lfd[fd] = -1;
	return 0;
}

int linux_fs_fstat_fd(int fd, unsigned int *size, unsigned int *is_dir)
{
	struct stat st;

	if (!lfd_valid(fd))
		return SYS_EBADF;
	if (fstat(lfd[fd], &st) != 0)
		return SYS_EIO;
	if (size)
		*size = (unsigned int)st.st_size;
	if (is_dir)
		*is_dir = S_ISDIR(st.st_mode) ? 1u : 0u;
	return 0;
}

int linux_fs_write(const char *path, const void *buf, unsigned int len){
	char real[LINUX_PATH_MAX];
	const unsigned char *p = (const unsigned char *)buf;
	unsigned int done = 0;
	int fd;

	if (guest_to_linux(path, real, sizeof(real)) != 0)
		return -1;
	fd = open(real, O_WRONLY | O_CREAT | O_TRUNC, 0644);
	if (fd < 0)
		return -1;
	while (done < len) {
		ssize_t n = write(fd, p + done, len - done);

		if (n < 0) {
			if (errno == EINTR)
				continue;
			close(fd);
			return -1;
		}
		if (n == 0)
			break;
		done += (unsigned int)n;
	}
	close(fd);
	return done == len ? 0 : -1;
}

int linux_fs_unlink(const char *path)
{
	char real[LINUX_PATH_MAX];

	if (guest_to_linux(path, real, sizeof(real)) != 0)
		return -1;
	return unlink(real) == 0 ? 0 : -1;
}

int linux_fs_mkdir(const char *path)
{
	char real[LINUX_PATH_MAX];

	if (guest_to_linux(path, real, sizeof(real)) != 0)
		return -1;
	return mkdir(real, 0755) == 0 ? 0 : -1;
}

int linux_fs_rmdir(const char *path)
{
	char real[LINUX_PATH_MAX];

	if (guest_to_linux(path, real, sizeof(real)) != 0)
		return -1;
	return rmdir(real) == 0 ? 0 : -1;
}

int linux_fs_list(const char *path, unsigned int index, void *out)
{
	char real[LINUX_PATH_MAX];
	struct sys_dirent *de = (struct sys_dirent *)out;
	struct dirent *d;
	DIR *dir;
	unsigned int n = 0;

	if (guest_to_linux(path, real, sizeof(real)) != 0)
		return -1;
	dir = opendir(real);
	if (!dir)
		return -1;
	while ((d = readdir(dir)) != 0) {
		char full[LINUX_PATH_MAX];
		struct stat st;

		if (!strcmp(d->d_name, ".") || !strcmp(d->d_name, ".."))
			continue;
		if (n++ != index)
			continue;
		memset(de, 0, sizeof(*de));
		snprintf(de->name, sizeof(de->name), "%s", d->d_name);
		snprintf(full, sizeof(full), "%s/%s", real, d->d_name);
		if (stat(full, &st) == 0) {
			de->size = (unsigned int)st.st_size;
			de->is_dir = S_ISDIR(st.st_mode) ? 1u : 0u;
		}
		closedir(dir);
		return 1;
	}
	closedir(dir);
	return 0;
}
