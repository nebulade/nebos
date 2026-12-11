/* SMBIOS type 1 (system information) decoding; see smbios.h. */
#include "smbios.h"
#include "paging.h"

static unsigned int rd32(const unsigned char *p)
{
	return (unsigned int)p[0] | ((unsigned int)p[1] << 8) |
	       ((unsigned int)p[2] << 16) | ((unsigned int)p[3] << 24);
}

void smbios_copy(char *dst, unsigned int size, const unsigned char *src)
{
	unsigned int i = 0;

	while (i + 1 < size && src && src[i]) {
		dst[i] = (char)src[i];
		i++;
	}
	while (i && dst[i - 1] == ' ')
		i--;
	dst[i] = '\0';
}

/* The n-th (1-based) string that follows a formatted SMBIOS structure. */
static const unsigned char *smbios_string(const unsigned char *p,
					  const unsigned char *end,
					  unsigned int index)
{
	unsigned int n = 1;

	if (!index)
		return 0;
	while (p < end && *p) {
		const unsigned char *s = p;

		if (n == index)
			return s;
		while (p < end && *p)
			p++;
		p++;
		n++;
	}
	return 0;
}

int smbios_type1(char vendor[16], char product[32], char version[32])
{
	const unsigned char *ep = 0;
	const unsigned char *table, *end, *p;
	unsigned int addr, table_addr, table_len, i;

	vendor[0] = '\0';
	product[0] = '\0';
	version[0] = '\0';

	for (addr = 0xF0000; addr < 0x100000; addr += 16) {
		const unsigned char *q = (const unsigned char *)addr;
		unsigned char sum = 0;
		unsigned int len;

		if (q[0] != '_' || q[1] != 'S' || q[2] != 'M' || q[3] != '_')
			continue;
		len = q[5];
		if (len < 0x1F || len > 0x40)
			continue;
		for (i = 0; i < len; i++)
			sum = (unsigned char)(sum + q[i]);
		if (sum)
			continue;
		if (q[0x10] != '_' || q[0x11] != 'D' || q[0x12] != 'M' ||
		    q[0x13] != 'I' || q[0x14] != '_')
			continue;
		ep = q;
		break;
	}
	if (!ep)
		return -1;

	table_len = (unsigned int)ep[0x16] | ((unsigned int)ep[0x17] << 8);
	table_addr = rd32(ep + 0x18);
	if (table_addr < 0x1000 || table_addr >= 0xFF000000u ||
	    table_len < 4 || table_len > 0x10000u ||
	    table_addr + table_len < table_addr)
		return -1;

	/* SMBIOS tables can sit above lowmem on larger machines. */
	table = ioremap(table_addr, table_len, IOREMAP_RAM);
	if (!table)
		return -1;
	end = table + table_len;

	for (p = table; p + 4 <= end; ) {
		unsigned char type = p[0];
		unsigned int len = p[1];
		const unsigned char *strs, *next;

		if (len < 4)
			break;
		if (type == 127)          /* end-of-table */
			break;
		strs = p + len;
		if (strs > end)
			break;
		if (type == 1) {
			if (len >= 8) {
				smbios_copy(vendor, 16,
					    smbios_string(strs, end, p[4]));
				smbios_copy(product, 32,
					    smbios_string(strs, end, p[5]));
				smbios_copy(version, 32,
					    smbios_string(strs, end, p[6]));
				return 0;
			}
			break;
		}
		next = strs;
		while (next + 1 < end && !(next[0] == 0 && next[1] == 0))
			next++;
		next += 2;
		if (next > end)
			break;
		p = next;
	}
	return -1;
}
