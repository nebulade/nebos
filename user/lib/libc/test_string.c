/* Host test for the ring-3 string helpers (bounded copy/append/length). */
#include <stdio.h>
#include <string.h>

size_t libc_strlcpy(char *dst, const char *src, size_t size);
size_t libc_strlcat(char *dst, const char *src, size_t size);
size_t libc_strnlen(const char *s, size_t max);

static int failures;

static void ck_size(const char *name, size_t got, size_t want)
{
	if (got != want) {
		printf("string mismatch %s: got %lu want %lu\n", name,
		       (unsigned long)got, (unsigned long)want);
		failures++;
	}
}

static void ck_str(const char *name, const char *got, const char *want)
{
	if (strcmp(got, want) != 0) {
		printf("string mismatch %s: got '%s' want '%s'\n",
		       name, got, want);
		failures++;
	}
}

static void ck_mem(const char *name, const void *got, const char *want,
		   size_t n)
{
	if (memcmp(got, want, n) != 0) {
		printf("string mismatch %s: first %lu bytes differ\n", name,
		       (unsigned long)n);
		failures++;
	}
}

int main(void)
{
	char b[16];
	char small[8];

	/* strlcpy: exact fit, truncation, size 0 and 1. */
	ck_size("lcpy-fit", libc_strlcpy(b, "abc", sizeof(b)), 3);
	ck_str("lcpy-fit-s", b, "abc");
	ck_size("lcpy-trunc", libc_strlcpy(b, "abcdef", 4), 6);
	ck_str("lcpy-trunc-s", b, "abc");
	ck_size("lcpy-zero", libc_strlcpy(b, "abc", 0), 3);
	ck_size("lcpy-one", libc_strlcpy(b, "abc", 1), 3);
	ck_str("lcpy-one-s", b, "");

	/* strlcat: append, truncate, and a dst with no terminator. */
	libc_strlcpy(b, "ab", sizeof(b));
	ck_size("lcat", libc_strlcat(b, "cd", sizeof(b)), 4);
	ck_str("lcat-s", b, "abcd");
	ck_size("lcat-trunc", libc_strlcat(b, "efgh", 6), 8);
	ck_str("lcat-trunc-s", b, "abcde");
	memset(small, 'x', sizeof(small));
	ck_size("lcat-nonul", libc_strlcat(small, "z", 4), 5);
	ck_mem("lcat-nonul-s", small, "xxxx", 4);
	libc_strlcpy(b, "ab", sizeof(b));
	ck_size("lcat-zero", libc_strlcat(b, "cd", 0), 2);
	ck_str("lcat-zero-s", b, "ab");

	/* strnlen: bounded, unterminated buffer, empty. */
	ck_size("nlen", libc_strnlen("hello", 16), 5);
	ck_size("nlen-max", libc_strnlen("hello", 3), 3);
	ck_size("nlen-zero", libc_strnlen("hello", 0), 0);
	memset(small, 'y', sizeof(small));
	ck_size("nlen-nonul", libc_strnlen(small, 4), 4);

	if (failures)
		printf("string test: %d failure(s)\n", failures);
	else
		printf("string test: OK\n");
	return failures != 0;
}
