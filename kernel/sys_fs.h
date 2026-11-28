/* File-service syscalls (see sys_fs.c); used by syscall.c and the scheduler. */
#ifndef SYS_FS_H
#define SYS_FS_H

#include "syscall.h"

/* Enter/leave the fs non-preemptible section (used by other disk-touching
 * services, e.g. the storage info refresh).  See sys_fs.c. */
void sys_fs_enter(void);
void sys_fs_enter_path(const char *path);
void sys_fs_scan(void);
void sys_fs_exit(void);

int sys_read_file(const char *path, void *buf, unsigned int max);
int sys_write_file(const char *path, const void *buf, unsigned int len);
int sys_unlink(const char *path);
int sys_mkdir(const char *path);
int sys_rmdir(const char *path);
int sys_rename(const char *from, const char *to);
int sys_list_dir(const char *path, unsigned int index, struct sys_dirent *out);
int sys_list_mounts(unsigned int index, struct sys_mount *out);
int sys_stat_path(const char *path, struct sys_stat *out);
int sys_blk_read(unsigned int index, unsigned int lba, void *buf);
int sys_mount_ctl(int op, int a2, int a3);
void sys_mount_load_config(void);

#endif
