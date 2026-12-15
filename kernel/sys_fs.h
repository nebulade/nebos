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

/* Open file handles (SYS_OPEN/READ/WRITE/SEEK/CLOSE/FSTAT/...). */
struct process;
struct vfs_file;
int sys_open(const char *path, unsigned int flags);
int sys_read(int fd, void *buf, unsigned int len);
int sys_write(int fd, const void *buf, unsigned int len);
int sys_seek(int fd, int off, int whence);
int sys_close(int fd);
int sys_fstat(int fd, struct sys_stat *out);
int sys_ftruncate(int fd, unsigned int size);
int sys_pread(const struct sys_rw *in);
int sys_pwrite(const struct sys_rw *in);
void sys_fs_reap(struct process *p);
/* Read a whole file for SYS_SPAWN in bounded chunks (see sys_fs.c). */
int sys_fs_load_file(const char *path, struct vfs_file *out);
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
