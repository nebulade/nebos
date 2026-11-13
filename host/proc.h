#ifndef HOST_PROC_H
#define HOST_PROC_H

int host_tty_create(void);
int host_tty_read(int id, char *buf, unsigned int max);
int host_spawn(const char *path, const char *arg, int tty, const char *cwd);
int host_alive(unsigned int pid);
int host_kill(unsigned int pid);

#endif
