#ifndef LINUX_FS_H
#define LINUX_FS_H

#include <stddef.h>

#define LINUX_PATH_MAX 1024

int linux_fs_init(const char *root);
int guest_to_linux(const char *guest, char *out, size_t cap);
int linux_fs_stat(const char *path, unsigned int *size, unsigned int *is_dir);
int linux_fs_read(const char *path, void *buf, unsigned int max);
int linux_fs_write(const char *path, const void *buf, unsigned int len);

/* Guest file handles (SYS_OPEN/READ/SEEK/CLOSE/FSTAT) over real fds. */
int linux_fs_open(const char *path);
int linux_fs_read_fd(int fd, void *buf, unsigned int len);
int linux_fs_seek_fd(int fd, int off, int whence);
int linux_fs_close_fd(int fd);
int linux_fs_fstat_fd(int fd, unsigned int *size, unsigned int *is_dir);
int linux_fs_unlink(const char *path);
int linux_fs_mkdir(const char *path);
int linux_fs_rmdir(const char *path);
int linux_fs_list(const char *path, unsigned int index, void *dirent);

#endif
