/* Ring-3 POSIX-style file-descriptor wrappers.
 *
 * The kernel fd layer is per process and not inherited by children; these
 * wrappers translate the SYS_E* return values to errno and expose the basic
 * open/read/write/lseek/pread/pwrite/ftruncate/close set to applications. */
#include <fcntl.h>
#include <unistd.h>
#include <errno.h>
#include <limits.h>
#include <ucmd_lib.h>

static int map_err(int r)
{
	switch (r) {
	case SYS_ENOENT: return ENOENT;
	case SYS_ENODEV: return ENODEV;
	case SYS_ENOFS:  return ENODEV;
	case SYS_EINVAL: return EINVAL;
	case SYS_EROFS:  return EROFS;
	case SYS_ENOSPC: return ENOSPC;
	case SYS_EWRITE: return EIO;
	case SYS_EIO:    return EIO;
	case SYS_EXDEV:  return EXDEV;
	case SYS_EBADF:  return EBADF;
	case SYS_ESTALE: return ESTALE;
	case SYS_EEXIST: return EEXIST;
	case SYS_EISDIR: return EISDIR;
	case SYS_ENOTDIR: return ENOTDIR;
	case SYS_EFBIG:  return EFBIG;
	default:         return EIO;
	}
}

int open(const char *path, int flags, ...)
{
	int r = u_open(path, (unsigned int)flags);

	if (r < 0) {
		errno = map_err(r);
		return -1;
	}
	return r;
}

ssize_t read(int fd, void *buf, size_t count)
{
	int r;

	if (count > (size_t)INT_MAX)
		count = (size_t)INT_MAX;
	r = u_read(fd, buf, (unsigned int)count);
	if (r < 0) {
		errno = map_err(r);
		return -1;
	}
	return (ssize_t)r;
}

ssize_t write(int fd, const void *buf, size_t count)
{
	int r;

	if (count > (size_t)INT_MAX)
		count = (size_t)INT_MAX;
	r = u_write(fd, buf, (unsigned int)count);
	if (r < 0) {
		errno = map_err(r);
		return -1;
	}
	return (ssize_t)r;
}

off_t lseek(int fd, off_t offset, int whence)
{
	int r = u_seek(fd, (int)offset, whence);

	if (r < 0) {
		errno = map_err(r);
		return (off_t)-1;
	}
	return (off_t)r;
}

int close(int fd)
{
	int r = u_close(fd);

	if (r < 0) {
		errno = map_err(r);
		return -1;
	}
	return 0;
}

ssize_t pread(int fd, void *buf, size_t count, off_t offset)
{
	int r;

	if (count > (size_t)INT_MAX)
		count = (size_t)INT_MAX;
	if (offset < 0) {
		errno = EINVAL;
		return -1;
	}
	r = u_pread(fd, (unsigned int)offset, buf, (unsigned int)count);
	if (r < 0) {
		errno = map_err(r);
		return -1;
	}
	return (ssize_t)r;
}

ssize_t pwrite(int fd, const void *buf, size_t count, off_t offset)
{
	int r;

	if (count > (size_t)INT_MAX)
		count = (size_t)INT_MAX;
	if (offset < 0) {
		errno = EINVAL;
		return -1;
	}
	r = u_pwrite(fd, (unsigned int)offset, buf, (unsigned int)count);
	if (r < 0) {
		errno = map_err(r);
		return -1;
	}
	return (ssize_t)r;
}

int ftruncate(int fd, off_t length)
{
	int r;

	if (length < 0) {
		errno = EINVAL;
		return -1;
	}
	r = u_ftruncate(fd, (unsigned int)length);
	if (r < 0) {
		errno = map_err(r);
		return -1;
	}
	return 0;
}
