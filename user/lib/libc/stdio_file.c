/* Ring-3 FILE layer on top of the kernel fd API.
 *
 * fopen() opens a real file descriptor and fread/fwrite/fgetc/fseek/ftell
 * use read/write/lseek/close directly (unbuffered, so every successful write
 * is already in the filesystem).  stdout/stderr remain console streams and
 * stdin is still EOF. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <limits.h>
#include <fcntl.h>
#include <unistd.h>
#include <ucmd_lib.h>

struct __libc_file {
	int kind;       /* 0 = empty/stdin, 1 = console, 2 = kernel file descriptor */
	int fd;
	int owned;
	int eof;
	int error;
};

static struct __libc_file console_out = { 1, 1, 0, 0, 0 };
static struct __libc_file console_err = { 1, 2, 0, 0, 0 };
static struct __libc_file stdin_file = { 0, 0, 0, 0, 0 };

FILE *stdin = &stdin_file;
FILE *stdout = &console_out;
FILE *stderr = &console_err;

static int parse_mode(const char *mode, int *flags)
{
	int plus = 0;
	int f;

	if (!mode || !mode[0])
		return -1;
	if ((mode[1] == '+' && (mode[2] == '\0' || mode[2] == 'b')) ||
	    (mode[1] == 'b' && mode[2] == '+' && mode[3] == '\0'))
		plus = 1;
	else if (!(mode[1] == '\0' || (mode[1] == 'b' && mode[2] == '\0')))
		return -1;
	if (mode[0] == 'r') {
		f = plus ? O_RDWR : O_RDONLY;
	} else if (mode[0] == 'w') {
		f = (plus ? O_RDWR : O_WRONLY) | O_CREAT | O_TRUNC;
	} else if (mode[0] == 'a') {
		f = (plus ? O_RDWR : O_WRONLY) | O_CREAT | O_APPEND;
	} else {
		return -1;
	}
	*flags = f;
	return 0;
}

FILE *fopen(const char *path, const char *mode)
{
	struct __libc_file *f;
	int flags, fd;

	if (!path || !mode || parse_mode(mode, &flags) != 0) {
		errno = EINVAL;
		return 0;
	}
	fd = open(path, flags, 0644);
	if (fd < 0)
		return 0;
	f = (struct __libc_file *)malloc(sizeof(*f));
	if (!f) {
		close(fd);
		errno = ENOMEM;
		return 0;
	}
	memset(f, 0, sizeof(*f));
	f->kind = 2;
	f->fd = fd;
	f->owned = 1;
	return f;
}

int fclose(FILE *stream)
{
	struct __libc_file *f = (struct __libc_file *)stream;
	int r = 0;

	if (!f)
		return EOF;
	if (f->owned) {
		if (f->kind == 2 && close(f->fd) < 0)
			r = EOF;
		free(f);
	}
	return r;
}

size_t fread(void *ptr, size_t size, size_t nmemb, FILE *stream)
{
	struct __libc_file *f = (struct __libc_file *)stream;
	size_t total, done = 0;

	if (!f || !ptr || size == 0 || nmemb == 0)
		return 0;
	if (nmemb > (size_t)-1 / size) {
		errno = EOVERFLOW;
		return 0;
	}
	if (f->kind == 0) {
		f->eof = 1;
		return 0;
	}
	if (f->kind != 2) {
		errno = EBADF;
		return 0;
	}
	total = size * nmemb;
	while (done < total) {
		size_t chunk = total - done;
		ssize_t r;

		if (chunk > (size_t)INT_MAX)
			chunk = (size_t)INT_MAX;
		r = read(f->fd, (unsigned char *)ptr + done, chunk);
		if (r < 0) {
			f->error = 1;
			break;
		}
		if (r == 0) {
			f->eof = 1;
			break;
		}
		done += (size_t)r;
	}
	if (done < total)
		f->eof = 1;
	return done / size;
}

static void console_write(const void *ptr, size_t len)
{
	const unsigned char *p = (const unsigned char *)ptr;
	size_t i;

	for (i = 0; i < len; i++)
		u_putc((char)p[i]);
}

size_t fwrite(const void *ptr, size_t size, size_t nmemb, FILE *stream)
{
	struct __libc_file *f = (struct __libc_file *)stream;
	size_t total, done = 0;

	if (!f || !ptr || size == 0 || nmemb == 0)
		return 0;
	if (nmemb > (size_t)-1 / size) {
		errno = EOVERFLOW;
		return 0;
	}
	total = size * nmemb;
	if (f->kind == 1) {
		console_write(ptr, total);
		return nmemb;
	}
	if (f->kind != 2) {
		errno = EBADF;
		return 0;
	}
	while (done < total) {
		size_t chunk = total - done;
		ssize_t r;

		if (chunk > (size_t)INT_MAX)
			chunk = (size_t)INT_MAX;
		r = write(f->fd, (const unsigned char *)ptr + done, chunk);
		if (r < 0) {
			f->error = 1;
			break;
		}
		if (r == 0) {
			f->error = 1;
			break;
		}
		done += (size_t)r;
	}
	return done / size;
}

int fputc(int c, FILE *stream)
{
	unsigned char ch = (unsigned char)c;

	if (fwrite(&ch, 1, 1, stream) != 1)
		return EOF;
	return ch;
}

int fgetc(FILE *stream)
{
	struct __libc_file *f = (struct __libc_file *)stream;
	unsigned char ch;
	ssize_t r;

	if (!f || f->kind == 0) {
		if (f)
			f->eof = 1;
		return EOF;
	}
	if (f->kind != 2) {
		errno = EBADF;
		return EOF;
	}
	r = read(f->fd, &ch, 1);
	if (r < 0) {
		f->error = 1;
		return EOF;
	}
	if (r == 0) {
		f->eof = 1;
		return EOF;
	}
	return ch;
}

int getchar(void)
{
	return fgetc(stdin);
}

char *fgets(char *s, int size, FILE *stream)
{
	int n = 0;

	if (!s || size <= 0)
		return 0;
	while (n + 1 < size) {
		int c = fgetc(stream);
		if (c == EOF) {
			if (n == 0)
				return 0;
			break;
		}
		s[n++] = (char)c;
		if (c == '\n')
			break;
	}
	s[n] = '\0';
	return s;
}

int fputs(const char *s, FILE *stream)
{
	size_t n;

	if (!s)
		return EOF;
	n = strlen(s);
	if (fwrite(s, 1, n, stream) != n)
		return EOF;
	return 0;
}

int fseek(FILE *stream, long offset, int whence)
{
	struct __libc_file *f = (struct __libc_file *)stream;

	if (!f || f->kind != 2) {
		errno = ESPIPE;
		return -1;
	}
	if (lseek(f->fd, (off_t)offset, whence) < 0)
		return -1;
	f->eof = 0;
	return 0;
}

long ftell(FILE *stream)
{
	struct __libc_file *f = (struct __libc_file *)stream;
	off_t r;

	if (!f || f->kind != 2) {
		errno = ESPIPE;
		return -1;
	}
	r = lseek(f->fd, 0, SEEK_CUR);
	if (r < 0)
		return -1;
	return (long)r;
}

void rewind(FILE *stream)
{
	(void)fseek(stream, 0, SEEK_SET);
	clearerr(stream);
}

int fflush(FILE *stream)
{
	(void)stream;
	return 0;
}

int feof(FILE *stream)
{
	struct __libc_file *f = (struct __libc_file *)stream;

	return f ? f->eof : 0;
}

int ferror(FILE *stream)
{
	struct __libc_file *f = (struct __libc_file *)stream;

	return f ? f->error : 0;
}

void clearerr(FILE *stream)
{
	struct __libc_file *f = (struct __libc_file *)stream;

	if (f) {
		f->eof = 0;
		f->error = 0;
	}
}

int fileno(FILE *stream)
{
	struct __libc_file *f = (struct __libc_file *)stream;

	if (!f) {
		errno = EBADF;
		return -1;
	}
	return f->fd;
}
