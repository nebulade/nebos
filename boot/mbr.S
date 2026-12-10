/*
 * MBR boot code: finds active partition, loads its boot sector, jumps to it.
 * Placed at sector 0 of usb.img. Partition table points to boot sector at sector 63.
 *
 * The boot sector is loaded to 0x7C00, i.e. over this code, so the MBR first
 * relocates its whole sector to 0x0600 and continues from there. Data
 * references (scratch, partition table, messages) are relative to the
 * relocated copy via reloc_shift.
 *
 * This machine may be serial-less, so it says how the firmware handed the
 * stick over and, if the passed drive number did not reach the disk, which
 * one it found:
 *
 *   "MBR hdd"  DL >= 0x80: the firmware booted it as a hard disk
 *   "MBR fdd"  DL <  0x80: floppy/ZIP emulation
 *   "CHS "     the EDD read (AH=42h) was refused, so the read fell back to
 *              AH=02h with the geometry AH=08h reports
 *   "d80"      the passed DL did not reach the disk (some BIOSes boot a
 *              fixed disk with DL=0 or leave DL unset), so the MBR found the
 *              boot sector under drive 0x80.  Only a NebOS boot sector is
 *              accepted, and a DL >= 0x80 is never re-probed, so a working
 *              boot and unrelated disks are unaffected.
 *   "read failed"  no path produced a NebOS boot sector.
 */

.code16
.section .text

	.equ reloc_base,  0x0600
	.set reloc_shift, reloc_base - 0x7C00

.globl _start
_start:
	/* Standard MBR jump to mbr_start at offset 0x44 */
	.byte 0xEB, 0x42, 0x90
	.space 0x44 - 3, 0

	.org 0x44
mbr_start:
	cli
	xorw  %ax, %ax
	movw  %ax, %ds
	movw  %ax, %es
	movw  %ax, %ss
	movw  $0x7c00, %sp
	sti

	/* Relocate this sector to 0x0600 and continue there. */
	movw  $0x7c00, %si
	movw  $reloc_base, %di
	movw  $256, %cx
	cld
	rep movsw
	ljmp  $0x0000, $relocated+reloc_shift

relocated:
	/* Save boot drive and say how the firmware booted us. */
	movb  %dl, boot_drive+reloc_shift
	movw  $hdd_msg+reloc_shift, %si
	cmpb  $0x80, %dl
	jae   1f
	movw  $fdd_msg+reloc_shift, %si
1:	call  print_string

	/* Find active partition */
	movw  $part_table+reloc_shift, %si
	movb  $4, %cl

find_active:
	cmpb  $0x80, (%si)
	je    found_active
	addw  $16, %si
	decb  %cl
	jnz   find_active

	/* No active partition found */
	movw  $no_boot_msg+reloc_shift, %si
	call  print_string
	jmp   halt

found_active:
	/* Load boot sector from partition start LBA */
	movl  8(%si), %eax        /* LBA start of partition */
	movl  %eax, dap+8+reloc_shift

	/* First the drive number the firmware passed. */
	movb  boot_drive+reloc_shift, %al
	movb  %al, cur_drive+reloc_shift
	call  read_boot
	jnc   boot_ok

	/* Some BIOSes boot a fixed disk with DL=0 (or leave DL unset), so the
	 * passed number does not address the disk.  Probe the hard-disk number
	 * then; a DL >= 0x80 is never re-probed and only a NebOS boot sector is
	 * accepted, so no working boot or unrelated disk is affected. */
	cmpb  $0x80, boot_drive+reloc_shift
	jae   read_error
	movb  $0x80, cur_drive+reloc_shift
	call  read_boot
	jc    read_error
	movw  $d80_msg+reloc_shift, %si
	call  print_string

boot_ok:
	/* Jump to the boot sector with the drive number that actually worked. */
	movb  cur_drive+reloc_shift, %al
	movb  %al, boot_drive+reloc_shift
	movb  %al, %dl
	ljmp  $0x0000, $0x7C00

read_error:
	movw  $read_err_msg+reloc_shift, %si
	call  print_string
	jmp   halt

/* Read the boot sector from dap's LBA on cur_drive to 0x7C00 and check that
 * it is a NebOS boot sector.  CF set on failure.  Tries EDD (AH=42h) first,
 * then CHS (AH=02h) with the geometry AH=08h reports, for the same drive. */
read_boot:
	call  read_lba
	jnc   rb_check
	movw  $chs_msg+reloc_shift, %si
	call  print_string
	movb  cur_drive+reloc_shift, %dl
	xorw  %ax, %ax
	int   $0x13                /* reset the drive first */
	call  read_chs
	jc    rb_fail
rb_check:
	/* 55AA, and the NEBOS OEM name at 3..7 (see boot.S), so a random
	 * partition boot sector is never executed. */
	cmpw  $0xAA55, 0x7DFE
	jne   rb_fail
	cmpl  $0x4F42454E, 0x7C03     /* "NEBO" */
	jne   rb_fail
	cmpb  $0x53, 0x7C07           /* "S" */
	jne   rb_fail
	clc
	ret
rb_fail:
	stc
	ret

/* Read one sector from the LBA in the packet using INT 0x13 AH=0x42 (DS=0) */
read_lba:
	movw  $dap+reloc_shift, %si
	movb  cur_drive+reloc_shift, %dl
	movb  $0x42, %ah
	int   $0x13
	ret

/* Read the sector with INT 0x13 AH=0x02, using the geometry INT 0x13 AH=0x08
 * reports for this drive.  CF set on failure. */
read_chs:
	movb  cur_drive+reloc_shift, %dl
	movb  $0x08, %ah
	int   $0x13
	jc    chs_fail
	movb  %cl, %al
	andb  $0x3F, %al
	movb  %al, spt_b+reloc_shift
	incb  %dh
	movb  %dh, heads_b+reloc_shift
	cmpb  $0, %al
	je    chs_fail

	movl  dap+8+reloc_shift, %eax
	xorw  %dx, %dx
	divw  spt_b+reloc_shift  /* ax = track, dx = sector - 1 */
	incw  %dx
	movw  %dx, %cx           /* cl = sector number (1-based) */
	xorw  %dx, %dx
	divw  heads_b+reloc_shift /* ax = cylinder, dx = head */
	movb  %dl, %dh           /* DH = head */
	movb  %al, %bl           /* cyl low, saved before BX is reused */
	movb  %ah, %al
	andb  $3, %al
	shlb  $6, %al
	orb   %al, %cl           /* CL = sector | cylinder bits 8..9 */
	movb  %bl, %ch           /* CH = cylinder bits 0..7 */
	movb  $1, %al
	movw  $0x7C00, %bx
	pushw %ds                 /* ES = DS = 0: the read buffer */
	popw  %es
	movb  cur_drive+reloc_shift, %dl
	movb  $0x02, %ah
	int   $0x13
	ret
chs_fail:
	stc
	ret

/* Print null-terminated string at %si */
print_string:
	pushw %ax
	pushw %bx
	movb  $0x0E, %ah
	movb  $0x00, %bh
1:	lodsb
	testb %al, %al
	jz    2f
	int   $0x10
	jmp   1b
2:	popw  %bx
	popw  %ax
	ret

halt:
	cli
1:	hlt
	jmp   1b

	/* Disk address packet for the EDD read: one sector to 0000:7C00; the
	 * LBA is filled in when the active partition is found. */
dap:
	.byte 0x10, 0            /* packet size, reserved */
	.word 1                  /* sector count */
	.word 0x7C00             /* buffer offset */
	.word 0x0000             /* buffer segment */
	.long 0                  /* LBA */
	.long 0                  /* LBA high */

boot_drive:
	.byte 0
cur_drive:
	.byte 0
spt_b:
	.word 0
heads_b:
	.word 0

hdd_msg:
	.asciz "MBR hdd\r\n"      /* DL >= 0x80: hard disk / USB HDD */
fdd_msg:
	.asciz "MBR fdd\r\n"      /* floppy/ZIP emulation */
d80_msg:
	.asciz "d80\r\n"
no_boot_msg:
	.asciz "noact"
chs_msg:
	.asciz "CHS "
read_err_msg:
	.asciz "read failed"

	/* Pad to partition table at offset 0x1BE (446) */
	.space 0x1BE - (. - _start), 0

part_table:
	/* Partition 1: active, starts at LBA 63 (CHS 0/1/1, the classic DOS
	 * start) and holds the boot sector (LBA 63) and kernel (LBA 64+).
	 * The CHS values match the LBA values for the usual 255 heads /
	 * 63 sectors geometry; BIOSes are known to validate that.
	 * 1024 sectors leave room for a kernel of up to ~512 KB. */
	.byte 0x80              /* bootable */
	.byte 0x01, 0x01, 0x00  /* CHS start: C=0 H=1 S=1 (LBA 63) */
	.byte 0x06              /* type: FAT16 */
	.byte 0x11, 0x10, 0x00  /* CHS end: C=0 H=17 S=16 (LBA 1086) */
	.long 63                /* LBA start (boot sector) */
	.long 1024              /* boot sector + kernel sectors */

	/* Partition 2: dummy in the bare MBR.  usb.img replaces this entry
	 * with the rootfs partition at LBA 1088; keeping a second valid entry
	 * makes the stick look like a USB hard disk to old AMI BIOSes (e.g.
	 * the ASUS AT3IONT-I), which classify a single-partition MBR as a
	 * USB-ZIP disk and never offer it.  Only partition 1 is active. */
	.byte 0x00              /* not bootable */
	.byte 0x11, 0x12, 0x00  /* CHS start: C=0 H=17 S=18 (LBA 1088) */
	.byte 0x21              /* type: dummy */
	.byte 0x16, 0x15, 0x01  /* CHS end: C=1 H=22 S=21 (LBA 17471) */
	.long 1088
	.long 16384
	.space 32, 0            /* 2 empty entries */

	/* Boot signature at offset 510 */
	.space 510 - (. - _start), 0
	.word 0xAA55
