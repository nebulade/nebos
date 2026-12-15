/* Minimal freestanding string/memory functions for ring-3 commands. */

#include <stddef.h>
#include <string.h>

void *memcpy(void *dst, const void *src, size_t n)
{
	unsigned char *d = (unsigned char *)dst;
	const unsigned char *s = (const unsigned char *)src;

#if defined(__i386__)
	if ((n & 3u) == 0 && (((unsigned long)d | (unsigned long)s) & 3u) == 0) {
		unsigned int words = (unsigned int)(n >> 2);

		__asm__ volatile ("cld; rep movsl"
				  : "+D"(d), "+c"(words), "+S"(s)
				  :
				  : "memory");
		return dst;
	}
	if ((n & 1u) == 0 && (((unsigned long)d | (unsigned long)s) & 1u) == 0 &&
	    n >= 4) {
		unsigned int words = (unsigned int)(n >> 1);

		__asm__ volatile ("cld; rep movsw"
				  : "+D"(d), "+c"(words), "+S"(s)
				  :
				  : "memory");
		return dst;
	}
	if (n >= 8) {
		unsigned int bytes = (unsigned int)n;

		__asm__ volatile ("cld; rep movsb"
				  : "+D"(d), "+c"(bytes), "+S"(s)
				  :
				  : "memory");
		return dst;
	}
#endif
	while (n--)
		*d++ = *s++;
	return dst;
}

void *memmove(void *dst, const void *src, size_t n)
{
	unsigned char *d = (unsigned char *)dst;
	const unsigned char *s = (const unsigned char *)src;

	if (d == s || n == 0)
		return dst;
	if (d < s) {
		return memcpy(dst, src, n);
	}
	d += n;
	s += n;
#if defined(__i386__)
	if ((n & 1u) == 0 && (((unsigned long)d | (unsigned long)s) & 1u) == 0 &&
	    n >= 4) {
		unsigned int words = (unsigned int)(n >> 1);

		__asm__ volatile ("std; rep movsw; cld"
				  : "+D"(d), "+c"(words), "+S"(s)
				  :
				  : "memory");
		return dst;
	}
#endif
	while (n--)
		*--d = *--s;
	return dst;
}

void *memset(void *dst, int c, size_t n)
{
	unsigned char *d = (unsigned char *)dst;

#if defined(__i386__)
	unsigned char b = (unsigned char)c;

	if (n >= 8) {
		while (((unsigned long)d & 3u) != 0 && n) {
			*d++ = b;
			n--;
		}
		if (n >= 4) {
			unsigned int v = (unsigned int)b;
			unsigned int words = (unsigned int)(n >> 2);

			v |= v << 8;
			v |= v << 16;
			__asm__ volatile ("cld; rep stosl"
					  : "+D"(d), "+c"(words)
					  : "a"(v)
					  : "memory");
			n &= 3u;
		}
	}
#endif
	while (n--)
		*d++ = (unsigned char)c;
	return dst;
}

void *memchr(const void *s, int c, size_t n)
{
	const unsigned char *p = (const unsigned char *)s;

	while (n--) {
		if (*p == (unsigned char)c)
			return (void *)p;
		p++;
	}
	return 0;
}

int memcmp(const void *a, const void *b, size_t n)
{
	const unsigned char *pa = (const unsigned char *)a;
	const unsigned char *pb = (const unsigned char *)b;

	while (n--) {
		if (*pa != *pb)
			return (int)*pa - (int)*pb;
		pa++;
		pb++;
	}
	return 0;
}

size_t strlen(const char *s)
{
	const char *p = s;

	while (*p)
		p++;
	return (size_t)(p - s);
}

char *strcpy(char *dst, const char *src)
{
	char *d = dst;

	while ((*d++ = *src++) != '\0')
		;
	return dst;
}

char *strncpy(char *dst, const char *src, size_t n)
{
	char *d = dst;

	while (n && *src) {
		*d++ = *src++;
		n--;
	}
	while (n--)
		*d++ = '\0';
	return dst;
}

char *strcat(char *dst, const char *src)
{
	char *d = dst;

	while (*d)
		d++;
	while ((*d++ = *src++) != '\0')
		;
	return dst;
}

int strcmp(const char *a, const char *b)
{
	while (*a && *a == *b) {
		a++;
		b++;
	}
	return (int)(unsigned char)*a - (int)(unsigned char)*b;
}

int strncmp(const char *a, const char *b, size_t n)
{
	while (n && *a && *a == *b) {
		a++;
		b++;
		n--;
	}
	if (n == 0)
		return 0;
	return (int)(unsigned char)*a - (int)(unsigned char)*b;
}

char *strchr(const char *s, int c)
{
	char ch = (char)c;

	for (;; s++) {
		if (*s == ch)
			return (char *)s;
		if (*s == '\0')
			return 0;
	}
}

char *strrchr(const char *s, int c)
{
	char ch = (char)c;
	const char *last = 0;

	for (;; s++) {
		if (*s == ch)
			last = s;
		if (*s == '\0')
			return (char *)last;
	}
}

char *strstr(const char *haystack, const char *needle)
{
	const char *h;
	const char *n;

	if (!*needle)
		return (char *)haystack;

	for (; *haystack; haystack++) {
		h = haystack;
		n = needle;
		while (*h && *n && *h == *n) {
			h++;
			n++;
		}
		if (!*n)
			return (char *)haystack;
	}
	return 0;
}

size_t strnlen(const char *s, size_t max)
{
	size_t n = 0;

	while (n < max && s[n])
		n++;
	return n;
}

/* Copy `src` into `dst`, always NUL-terminating when size > 0.  Returns
 * strlen(src), so a caller can detect truncation (ret >= size). */
size_t strlcpy(char *dst, const char *src, size_t size)
{
	size_t n = strlen(src);

	if (size) {
		size_t c = (n < size - 1) ? n : size - 1;

		memcpy(dst, src, c);
		dst[c] = '\0';
	}
	return n;
}

/* Append `src` to the NUL-terminated `dst` within `size`.  Returns the length
 * the result would have had, so truncation is visible (ret >= size).  A dst
 * with no terminator inside `size` is left untouched. */
size_t strlcat(char *dst, const char *src, size_t size)
{
	size_t dl = strnlen(dst, size);
	size_t sl = strlen(src);

	if (dl == size)
		return size + sl;
	if (sl < size - dl) {
		memcpy(dst + dl, src, sl + 1);
	} else {
		memcpy(dst + dl, src, size - dl - 1);
		dst[size - 1] = '\0';
	}
	return dl + sl;
}
