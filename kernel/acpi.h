/* Minimal ACPI table discovery: RSDP -> RSDT/XSDT -> MADT.
 *
 * Only the CPU/LAPIC information needed to start APs is parsed.  Absence of
 * ACPI or of a usable MADT is not an error: the kernel then stays UP.
 */
#ifndef ACPI_H
#define ACPI_H

#define ACPI_MAX_CPUS 8
#define ACPI_MAX_IOAPICS 4

/* Returns 1 when a usable MADT with at least one local APIC entry was found.
 * acpi_cpu_count() then includes the BSP as entry 0. */
int acpi_init(void);

unsigned int acpi_cpu_count(void);
unsigned int acpi_cpu_apic_id(unsigned int index);
unsigned int acpi_bsp_apic_id(void);
unsigned int acpi_lapic_base(void);
unsigned int acpi_ioapic_count(void);
unsigned int acpi_ioapic_base(unsigned int index);

/* CMOS register holding the RTC century byte from the FADT, or 0 when the
 * firmware does not provide one (old non-ACPI hardware). */
unsigned int acpi_rtc_century_reg(void);

/* Put the machine into ACPI S5 (soft off).  Returns 0 when the S5 write was
 * issued, -1 when the firmware provides no usable S5 path. */
int acpi_poweroff(void);

/* Reset through the FADT RESET_REG/RESET_VALUE.  Returns 0 when the register
 * write was issued, -1 when the firmware provides no usable reset register. */
int acpi_reset(void);

/* Enter ACPI mode (SMI_CMD = ACPI_ENABLE) when SCI_EN is clear.  Returns 1
 * when SCI_EN reads set afterwards. */
int acpi_enable(void);

/* ACPI fixed power-button event (PM1_STS.PWRBTN_STS): enable it once, then
 * poll from the kworker (the SCI stays masked at the PIC).  poll returns 1
 * and clears the status when the button was pressed. */
void acpi_powerbtn_init(void);
int acpi_powerbtn_poll(void);

/* Write the DSDT, FADT and every SSDT into dir (default /share), for
 * offline analysis with a host AML disassembler.  Returns the number of
 * tables written, 0 when none could be saved. */
int acpi_dump_tables(const char *dir);

/* ---- firmware helpers for parts with no ACPI interpreter ----
 *
 * Both VAIOs expose the Sony SNC mailbox as an AML OperationRegion and the
 * embedded controller's SCI as a GPE named in the DSDT; neither value can be
 * a constant (the mailbox sits at the top of RAM, so it moves with the
 * installed memory).  These helpers read them out of the tables. */

/* Find the AML OperationRegion `name` (the four characters, e.g. "SMI0").
 * On success fills the region space (0 = SystemMemory, 1 = SystemIO), the
 * offset and the length, both taken from the Byte/Word/DWord constant terms
 * the BIOSes use.  Returns 0 when found, -1 otherwise. */
int acpi_dsdt_region(const char name[4], int *space, unsigned int *base,
		     unsigned int *len);

/* GPE number the embedded controller (PNP0C09) raises its SCI on, or -1. */
int acpi_ec_gpe(void);

/* FADT general-purpose event block 0: base I/O port and total length (the
 * status register first, then the enable register of the same size).  0 when
 * the firmware publishes none. */
unsigned int acpi_gpe0_base(void);
unsigned int acpi_gpe0_len(void);

void acpi_dump(void);

#endif
