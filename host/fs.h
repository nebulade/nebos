#ifndef HOST_FS_H
#define HOST_FS_H

#include <stddef.h>

#define HOST_PATH_MAX 1024

int host_fs_init(const char *root);
int host_guest_to_host(const char *guest, char *out, size_t cap);
int host_fs_stat(const char *path, unsigned int *size, unsigned int *is_dir);
int host_fs_read(const char *path, void *buf, unsigned int max);
int host_fs_write(const char *path, const void *buf, unsigned int len);
int host_fs_unlink(const char *path);
int host_fs_mkdir(const char *path);
int host_fs_rmdir(const char *path);
int host_fs_list(const char *path, unsigned int index, void *dirent);

#endif
