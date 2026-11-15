/* I/O APIC masking (see ioapic.c). */
#ifndef IOAPIC_H
#define IOAPIC_H

/* Mask every normal IOAPIC redirection entry so the kernel's 8259/PIC path
 * (delivered through LAPIC LINT0 as ExtINT) is the only interrupt source.
 * ExtINT entries are left alone in case the firmware routes the 8259
 * through an IOAPIC pin instead.  A machine without an IOAPIC is a no-op. */
void ioapic_mask_all(void);

#endif
