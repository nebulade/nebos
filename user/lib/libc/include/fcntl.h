/* POSIX-style open() flags for the ring-3 libc fd layer. */
#ifndef LIBC_FCNTL_H
#define LIBC_FCNTL_H

#define O_RDONLY  0x000
#define O_WRONLY  0x001
#define O_RDWR    0x002
#define O_ACCMODE 0x003
#define O_CREAT   0x040
#define O_EXCL    0x080
#define O_TRUNC   0x100
#define O_APPEND  0x200
#define O_BINARY  0

int open(const char *path, int flags, ...);

#endif
