/* Sony Notebook Control (SNC) SMI mailbox; see snc.h.
 *
 * The PCG-7D1M DSDT declares
 *
 *   OperationRegion (SMI0, SystemMemory, 0x7FEFAB38, 0x415)
 *   Field (SMI0) { BCMD, 8, DID, 32, INFO, 4096 }
 *   Field (SMI0) { Offset (0x05), INFB, 8 }       // 16-bit at 0x05
 *   Field (SMI0) { Offset (0x05), INFD, 32 }
 *   OperationRegion (SMI1, SystemIO, 0xFE00, 2)
 *   Field (SMI1) { SMIC, 8 }
 *
 * and its SNY5001 SNC device implements the brightness methods on top of it:
 *
 *   GBRT()      -> v = PHS(0xC3);        return PHSB(0xCF, v)
 *   SBRT(level) -> x = PHSB(0xCD, level); PHSB(0xC4, x)
 *
 * with
 *
 *   PHS0(cmd)  { BCMD = cmd; SMIC = 0; while (BCMD == cmd); BCMD = 0; }
 *   PHS(cmd)   { DID = 0; PHS0(cmd); return INFD; }
 *   PHSB(c,v)  { DID = 0; INFB = v; PHS0(c); return INFB; }
 *
 * i.e. the command byte, its 32-bit argument and the 16-bit argument/result
 * live in a RAM block the Sony SMM handler owns; a write to port 0xFE00
 * rings it and it clears BCMD when the command is done.  That is all this
 * file does, with the mailbox mapped uncached so the CPU and SMM see the
 * same bytes, and with bounded waits so a firmware that never answers is
 * reported as "no SNC" instead of hanging the machine.
 *
 * Brightness levels are 1-based (Linux's legacy SNY5001 path uses
 * SBRT(brightness + 1) and GBRT() - 1 with max_brightness 7, i.e. 1..8).
 */
#include "snc.h"
#include "acpi.h"
#include "io.h"
#include "paging.h"
#include "pci.h"
#include "serial.h"

/* Fallback for a DSDT we cannot read; the real values are the AML
 * OperationRegions SMI0 (SystemMemory, the mailbox) and SMI1 (SystemIO, the
 * SMI ring port).  The mailbox sits at the top of installed RAM, so it moves
 * with the memory size (0x7FEFAB38 on the 1 GB-era VGN-FS, 0x7FE9AB38 on this
 * 2 GB VGN-FE): hardcoding one machine's value does not work on the other. */
#define SNC_MB_PHYS  0x7FEFAB38u
#define SNC_MB_LEN   0x415u
#define SNC_SMI_PORT 0xFE00

static unsigned int snc_mb_phys = SNC_MB_PHYS;
static unsigned int snc_mb_len = SNC_MB_LEN;
static unsigned int snc_smi_port = SNC_SMI_PORT;

#define SNC_CMD_PBR  0xC2
#define SNC_CMD_GET  0xC3
#define SNC_CMD_GET2 0xCF
#define SNC_CMD_SET  0xCD
#define SNC_CMD_SET2 0xC4

#define SNC_LEVEL_MIN 1
#define SNC_LEVEL_MAX 8

static volatile unsigned char *snc_mb;
static int snc_state = -1;      /* -1 unprobed, 0 absent, 1 present */

static void snc_clear_did(void)
{
	unsigned int i;

	for (i = 1; i <= 4; i++)
		snc_mb[i] = 0;
}

/* PHS0: hand the command to the SMM handler and wait for it to clear BCMD. */
static int snc_cmd(unsigned char cmd)
{
	unsigned int i;

	/* The firmware also uses this mailbox, and it can leave a non-zero
	 * BCMD behind (0x30 was observed), so do not wait for an idle byte:
	 * the DSDT's PHS0 simply overwrites it. */
	snc_mb[0] = cmd;
	port_outb((unsigned short)snc_smi_port, 0);
	for (i = 0; i < 200000; i++) {
		if (snc_mb[0] != cmd)
			return 0;
		__asm__ volatile ("pause");
	}
	/* Leave the mailbox idle rather than looking busy for the next call. */
	snc_mb[0] = 0;
	return -1;
}

/* PHSB: 16-bit argument at 0x05, 16-bit result back there. */
static int snc_phsb(unsigned char cmd, unsigned int val, unsigned int *out)
{
	snc_clear_did();
	snc_mb[5] = (unsigned char)val;
	snc_mb[6] = (unsigned char)(val >> 8);
	if (snc_cmd(cmd) != 0)
		return -1;
	*out = (unsigned int)snc_mb[5] | ((unsigned int)snc_mb[6] << 8);
	return 0;
}

/* PHS: 32-bit result at 0x05 (INFD). */
static int snc_phs(unsigned char cmd, unsigned int *out)
{
	snc_clear_did();
	if (snc_cmd(cmd) != 0)
		return -1;
	*out = (unsigned int)snc_mb[5] | ((unsigned int)snc_mb[6] << 8) |
	       ((unsigned int)snc_mb[7] << 16) | ((unsigned int)snc_mb[8] << 24);
	return 0;
}

static int snc_get_internal(void)
{
	unsigned int v;

	if (snc_phs(SNC_CMD_GET, &v) != 0)
		return -1;
	if (snc_phsb(SNC_CMD_GET2, v, &v) != 0)
		return -1;
	v &= 0xFFFFu;
	/* 1..8 on a VAIO; anything outside that is not a brightness answer. */
	if (v < SNC_LEVEL_MIN || v > SNC_LEVEL_MAX)
		return -1;
	return (int)v;
}

/* Read the mailbox and SMI port out of the DSDT's SMI0/SMI1 regions. */
static void snc_locate(void)
{
	unsigned int base = 0, len = 0;
	int space = -1;

	if (acpi_dsdt_region("SMI0", &space, &base, &len) == 0 && space == 0 &&
	    base && len >= 0x40 && len <= 0x1000) {
		snc_mb_phys = base;
		snc_mb_len = len;
	}
	if (acpi_dsdt_region("SMI1", &space, &base, &len) == 0 && space == 1 &&
	    base && base <= 0xFFFFu)
		snc_smi_port = base;
}

int snc_present(void)
{
	if (snc_state < 0) {
		unsigned char *mb;

		snc_locate();
		mb = (unsigned char *)ioremap(snc_mb_phys, snc_mb_len,
					      IOREMAP_MMIO);

		snc_state = 0;
		if (mb) {
			snc_mb = mb;
			/* An address that is not backed by RAM reads as 0xFF:
			 * the machine has no SMI mailbox there (or too little
			 * RAM for the BIOS's fixed layout). */
			if (!(snc_mb[0] == 0xFF && snc_mb[1] == 0xFF) &&
			    snc_get_internal() > 0) {
				snc_state = 1;
				serial_puts(SERIAL_COM1, "snc: mb ");
				serial_puthex(SERIAL_COM1, snc_mb_phys);
				serial_puts(SERIAL_COM1, " port ");
				serial_puthex(SERIAL_COM1, snc_smi_port);
				serial_puts(SERIAL_COM1, ", brightness ");
				serial_putdec(SERIAL_COM1,
					      (unsigned int)snc_get_internal());
				serial_puts(SERIAL_COM1, "/8\n");
			}
		}
	}
	return snc_state > 0;
}

int snc_brightness_get(void)
{
	if (!snc_present())
		return -1;
	return snc_get_internal();
}

int snc_brightness_set(int level)
{
	unsigned int v;

	if (!snc_present())
		return -1;
	if (level < SNC_LEVEL_MIN)
		level = SNC_LEVEL_MIN;
	if (level > SNC_LEVEL_MAX)
		level = SNC_LEVEL_MAX;
	/* SBRT(level) in the DSDT: SPBR first, then the two-step set. */
	if (snc_phsb(SNC_CMD_PBR, (unsigned int)level, &v) != 0)
		return -1;
	if (snc_phsb(SNC_CMD_SET, (unsigned int)level, &v) != 0)
		return -1;
	if (snc_phsb(SNC_CMD_SET2, v, &v) != 0)
		return -1;
	return 0;
}

int snc_raw(unsigned int cmd, int has_val, unsigned int val, unsigned int *out)
{
	unsigned int v = 0;

	if (cmd > 0xFFu || !snc_present())
		return -1;
	if (has_val) {
		if (snc_phsb((unsigned char)cmd, val, &v) != 0)
			return -1;
	} else {
		if (snc_phs((unsigned char)cmd, &v) != 0)
			return -1;
	}
	if (out)
		*out = v;
	return 0;
}

/* Diagnostic dump for `backlight probe` when the mailbox is missing or the
 * SMM handler does not answer (the boot log is not visible on this laptop). */
void snc_debug(void)
{
	unsigned int a, b = 0, rc = 0;

	if (!snc_mb) {
		snc_locate();
		io_putstr("  snc: mailbox 0x");
		io_puthex(snc_mb_phys);
		io_putstr(" not mapped\n");
		return;
	}
	io_putstr("  snc: mailbox 0x");
	io_puthex(snc_mb_phys);
	io_putstr(" port 0x");
	io_puthex(snc_smi_port);
	io_putstr("\n");
	io_putstr("  snc: mb bcmd=");
	io_puthex(snc_mb[0]);
	io_putstr(" did=");
	io_puthex((unsigned int)snc_mb[1] | ((unsigned int)snc_mb[2] << 8) |
		  ((unsigned int)snc_mb[3] << 16) |
		  ((unsigned int)snc_mb[4] << 24));
	io_putstr(" infb=");
	io_puthex((unsigned int)snc_mb[5] | ((unsigned int)snc_mb[6] << 8));
	io_putstr("\n");
	if (snc_state > 0)
		return;
	a = snc_phs(SNC_CMD_GET, &b);
	io_putstr("  snc: get rc=");
	io_puthex((unsigned int)a);
	io_putstr(" phs=");
	io_puthex(b);
	if (a == 0)
		rc = snc_phsb(SNC_CMD_GET2, b, &b);
	io_putstr(" get2 rc=");
	io_puthex(rc);
	io_putstr(" level=");
	io_puthex(b & 0xFFFFu);
	io_putstr("\n");
}
