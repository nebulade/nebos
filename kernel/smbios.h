/* SMBIOS type 1 system information (vendor/product/version strings).
 *
 * Shared by the ThinkPad H8 EC probe (tpec.c) and the Sony VAIO EC probe
 * (sony.c); both gate their model-specific register maps on the strings the
 * firmware reports here.  The table is usually above lowmem on newer
 * machines, so it is reached through ioremap().
 */
#ifndef SMBIOS_H
#define SMBIOS_H

/* Decode the system-information strings.  Returns 0 when a valid entry
 * point and table are present; missing strings are left empty.  The buffers
 * are 16, 32 and 32 bytes like the rest of the identification ABI. */
int smbios_type1(char vendor[16], char product[32], char version[32]);

/* Copy a firmware string into a fixed buffer, trimming trailing spaces. */
void smbios_copy(char *dst, unsigned int size, const unsigned char *src);

#endif
