/* CPU feature detection (see cpu.h). */

#include "cpu.h"
#include "serial.h"

static int sse2 = -1;      /* -1 = not probed yet, 0 = no, 1 = yes */

/* CPUID exists only if the ID bit in EFLAGS can be toggled (i586+). */
int cpu_has_cpuid(void)
{
	unsigned int a, b;

	__asm__ volatile ("pushfl; popl %0" : "=r"(a));
	b = a ^ (1u << 21);
	__asm__ volatile ("pushl %0; popfl" :: "r"(b));
	__asm__ volatile ("pushfl; popl %0" : "=r"(b));
	return ((a ^ b) & (1u << 21)) != 0;
}

unsigned int cpu_family_model(void)
{
	unsigned int a, b, c, d, family, model;

	if (!cpu_has_cpuid())
		return 0;
	a = 0;
	__asm__ volatile ("cpuid" : "+a"(a), "=b"(b), "=c"(c), "=d"(d));
	if (a < 1)
		return 0;
	a = 1;
	__asm__ volatile ("cpuid" : "+a"(a), "=b"(b), "=c"(c), "=d"(d));
	family = (a >> 8) & 0xFu;
	model = (a >> 4) & 0xFu;
	if (family == 0xFu)
		family += (a >> 20) & 0xFFu;
	if (family == 0x6u || family == 0xFu)
		model |= ((a >> 16) & 0xFu) << 4;
	return (family << 8) | model;
}

/* An AP leaves INIT with CR0.NE clear and an x87 control word of 0x0040:
 * every exception unmasked and 24-bit precision.  With NE clear an
 * unmasked exception (an inexact result, i.e. most floating-point
 * operations) freezes the CPU at the next FPU instruction until an external
 * interrupt -- the next 1 ms timer tick.  QuickJS computes with doubles, so
 * the browser's scripts ran several hundred times slower whenever it was
 * scheduled on an AP, at 100% CPU, with single-precision results.  QEMU
 * models neither the freeze nor the precision.  Native #MF reporting (NE),
 * MP for WAIT, no emulation or task-switch trap, and FNINIT's 0x037F. */
void cpu_init_fpu(void)
{
	unsigned int cr0;

	__asm__ volatile ("mov %%cr0, %0" : "=r"(cr0));
	cr0 |= (1u << 5) | (1u << 1);           /* NE | MP */
	cr0 &= ~((1u << 2) | (1u << 3));        /* EM | TS */
	__asm__ volatile ("mov %0, %%cr0" :: "r"(cr0) : "memory");
	__asm__ volatile ("fninit");
}

void cpu_enable_sse(void)

{
	unsigned int eax, ebx, ecx, edx, cr4;

	if (!cpu_has_cpuid())
		return;
	eax = 1;
	__asm__ volatile ("cpuid"
			  : "+a"(eax), "=b"(ebx), "=c"(ecx), "=d"(edx));
	if (!(edx & (1u << 24)))        /* FXSR */
		return;
	__asm__ volatile ("mov %%cr4, %0" : "=r"(cr4));
	cr4 |= (1u << 9) | (1u << 10);  /* OSFXSR | OSXMMEXCPT */
	__asm__ volatile ("mov %0, %%cr4" :: "r"(cr4) : "memory");
}

int cpu_has_sse2(void)
{
	unsigned int eax, ebx, ecx, edx;

	if (sse2 >= 0)
		return sse2;
	sse2 = 0;
	if (cpu_has_cpuid()) {
		eax = 1;
		__asm__ volatile ("cpuid"
				  : "+a"(eax), "=b"(ebx), "=c"(ecx), "=d"(edx));
		if (edx & (1u << 26)) {
			/* SSE instructions #UD unless CR4 enables the state
			 * (OSFXSR).  The kernel is built -mno-sse, so the
			 * registers are only used inside a single helper and
			 * need no per-process save. */
			if (edx & (1u << 24)) {          /* FXSR */
				unsigned int cr4;

				__asm__ volatile ("mov %%cr4, %0" : "=r"(cr4));
				cr4 |= (1u << 9) | (1u << 10);  /* OSFXSR | OSXMMEXCPT */
				__asm__ volatile ("mov %0, %%cr4" :: "r"(cr4)
						  : "memory");
			}
			sse2 = 1;
		}
	}
	return sse2;
}

/* VIA PadLock RNG.  The `xstore` instruction is available to ring 3 once the
 * CPU's RNG MSR is enabled.  Linux (via-rng.c) writes MSR 0x110B with
 * RNG_ENABLE and the noise sources; Nehemiah stepping 8 and later also get
 * the secondary noise source.  Nano (model >= 0x0F) has no such MSR and the
 * RNG is always on.
 *
 * Only the Centaur parts we know have the MSR are touched; calling wrmsr on
 * a C3 without it would #GP (the same reason power.c and thermal.c use model
 * allowlists). */
#define MSR_VIA_RNG 0x110Bu

void cpu_padlock_init(void)
{
	unsigned int a, b, c, d, lo, hi, family, model, stepping;
	char vendor[13];
	int i;

	if (!cpu_has_cpuid())
		return;

	a = 0;
	__asm__ volatile ("cpuid" : "+a"(a), "=b"(b), "=c"(c), "=d"(d));
	((unsigned int *)vendor)[0] = b;
	((unsigned int *)vendor)[1] = d;
	((unsigned int *)vendor)[2] = c;
	vendor[12] = '\0';
	{
		static const char via[] = "CentaurHauls";
		for (i = 0; i < 12; i++)
			if (vendor[i] != via[i])
				return;
	}

	a = 1;
	__asm__ volatile ("cpuid" : "+a"(a), "=b"(b), "=c"(c), "=d"(d));
	family = (a >> 8) & 0xFu;
	model = (a >> 4) & 0xFu;
	stepping = a & 0xFu;
	if (family == 0xFu)
		family += (a >> 20) & 0xFFu;
	if (family == 0x6u || family == 0xFu)
		model |= ((a >> 16) & 0xFu) << 4;
	if (family != 6)
		return;
	/* Nehemiah (9) from stepping 8, Esther (10/13) and Nano (15). */
	if (model == 9) {
		if (stepping < 8)
			return;
	} else if (model != 10 && model != 13 && model != 15) {
		return;
	}

	/* Leaf 0xC0000001 EDX bit 2 = XSTORE (PadLock RNG). */
	a = 0xC0000001u;
	__asm__ volatile ("cpuid" : "+a"(a), "=b"(b), "=c"(c), "=d"(d));
	if (!(d & (1u << 2)))
		return;

	if (model >= 0x0F) {
		serial_puts(SERIAL_COM1, "padlock: RNG available (always on)\n");
		return;
	}

	__asm__ volatile ("rdmsr" : "=a"(lo), "=d"(hi) : "c"(MSR_VIA_RNG));
	lo &= ~((0x7Fu << 16) | 0x0Fu | 0x4000u | 0x8000u | 0x2000u);
	lo |= 0x40u | 0x100u;          /* RNG_ENABLE | NOISESRC1 */
	if (model >= 10 || (model == 9 && stepping > 7))
		lo |= 0x200u;          /* NOISESRC2 */
	__asm__ volatile ("wrmsr" :: "a"(lo), "d"(hi), "c"(MSR_VIA_RNG));
	__asm__ volatile ("rdmsr" : "=a"(lo), "=d"(hi) : "c"(MSR_VIA_RNG));
	if (lo & 0x40u)
		serial_puts(SERIAL_COM1, "padlock: RNG enabled\n");
	else
		serial_puts(SERIAL_COM1, "padlock: RNG not enabled\n");
}
