/* Software DRBG: see tls_rng.h. */

#include "tls_rng.h"
#include "tls_sha256.h"
#include "ucmd_lib.h"

static unsigned char state[32];
static unsigned char ctr[32];
static int seeded;

static void mix(const void *data, unsigned int len)
{
	struct sha256_ctx c;

	sha256_init(&c);
	sha256_update(&c, state, 32);
	if (len)
		sha256_update(&c, data, len);
	sha256_final(&c, state);
}

static void seed(void)
{
	struct sys_netinfo ni;
	unsigned char sample[64];
	unsigned int i;
	unsigned int t;

	for (i = 0; i < 32; i++)
		state[i] = (unsigned char)(0xA5 ^ i);

	/* RDTSC jitter: pairs of closely-spaced reads. */
	for (i = 0; i < 64; i += 4) {
		unsigned int lo1, lo2, hi;

		__asm__ volatile ("rdtsc" : "=a"(lo1), "=d"(hi));
		__asm__ volatile ("rdtsc" : "=a"(lo2), "=d"(hi));
		sample[i] = (unsigned char)lo1;
		sample[i + 1] = (unsigned char)(lo2 >> 5);
		sample[i + 2] = (unsigned char)(lo1 >> 13);
		sample[i + 3] = (unsigned char)(lo2 >> 21);
	}
	mix(sample, 64);

	t = (unsigned int)u_syscall0(SYS_GET_TICKS_MS);
	mix(&t, sizeof(t));

	if (u_syscall1(SYS_NET_INFO, (int)&ni) == 1)
		mix(ni.mac, 6);

	seeded = 1;
}

static int cpu_has_cpuid_local(void)
{
	unsigned int a, b;

	__asm__ volatile ("pushfl; popl %0" : "=r"(a));
	b = a ^ (1u << 21);
	__asm__ volatile ("pushl %0; popfl" :: "r"(b));
	__asm__ volatile ("pushfl; popl %0" : "=r"(b));
	return ((a ^ b) & (1u << 21)) != 0;
}

static int padlock_ok(void)
{
	static int cached = -1;
	unsigned int a, b, c, d;
	static const char want[] = "CentaurHauls";
	char v[13];
	int i;

	if (cached >= 0)
		return cached;
	cached = 0;
	if (!cpu_has_cpuid_local())
		return 0;
	a = 0;
	__asm__ volatile ("cpuid" : "+a"(a), "=b"(b), "=c"(c), "=d"(d));
	((unsigned int *)v)[0] = b;
	((unsigned int *)v)[1] = d;
	((unsigned int *)v)[2] = c;
	v[12] = '\0';
	for (i = 0; i < 12; i++)
		if (v[i] != want[i])
			return 0;
	a = 0xC0000001u;
	__asm__ volatile ("cpuid" : "+a"(a), "=b"(b), "=c"(c), "=d"(d));
	if (d & (1u << 2))
		cached = 1;
	return cached;
}

static int padlock_byte(unsigned char *out)
{
	unsigned int v = 0, eax;
	unsigned int edx = 3;          /* VIA_RNG_CHUNK_1: one byte */
	unsigned int addr = (unsigned int)&v;

	__asm__ volatile (".byte 0x0f,0xa7,0xc0"   /* xstore %edi */
			  : "=m"(v), "=a"(eax), "+d"(edx), "+D"(addr)
			  :
			  : "memory");
	if (!(eax & 0x0Fu))
		return 0;
	*out = (unsigned char)v;
	return 1;
}

void tls_random(unsigned char *out, unsigned int len)
{
	struct sha256_ctx c;
	unsigned char block[32];
	unsigned int i, n;
	int j;

	/* The VIA PadLock RNG, when the kernel enabled MSR 0x110B, produces
	 * true random bytes via `xstore`; it is much better than the jitter
	 * DRBG below.  A CPU without it (or with the MSR left off) returns
	 * zero bytes and falls through to the software DRBG. */
	if (padlock_ok()) {
		while (len) {
			unsigned char b;

			if (!padlock_byte(&b))
				break;
			*out++ = b;
			len--;
		}
		if (!len)
			return;
	}

	if (!seeded)
		seed();

	while (len) {
		sha256_init(&c);
		sha256_update(&c, state, 32);
		sha256_update(&c, ctr, 32);
		sha256_final(&c, block);

		mix(block, 32);
		for (j = 31; j >= 0; j--) {      /* ctr++ (big endian) */
			if (++ctr[j] != 0)
				break;
		}

		n = len < 32 ? len : 32;
		for (i = 0; i < n; i++)
			out[i] = block[i];
		out += n;
		len -= n;
	}
}
