#ifndef LINUX_PROC_H
#define LINUX_PROC_H

int linux_tty_create(void);
int linux_tty_read(int id, char *buf, unsigned int max);
int linux_spawn(const char *path, const char *arg, int tty, const char *cwd);
int linux_alive(unsigned int pid);
int linux_kill(unsigned int pid);

#endif
