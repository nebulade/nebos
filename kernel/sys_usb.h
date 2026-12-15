/* Generic ring-3 USB client service (SYS_USB).
 *
 * A user process opens one enumerated interface that no kernel driver owns
 * and then uses bounded control/bulk transfers on it.  The service keeps the
 * session table and one lowmem bounce buffer page out of BSS, claims the USB
 * bus for each transfer (allowing HID interrupt polling through it), and
 * releases sessions when their process dies. */
#ifndef SYS_USB_H
#define SYS_USB_H

int sys_usb(void *ureq);
void sys_usb_reap(unsigned int pid);

#endif
