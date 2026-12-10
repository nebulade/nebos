/*
 * MBR boot code: finds active partition, loads its boot sector, jumps to it.
 * Placed at sector 0 of usb.img. Partition table points to boot sector at sector 63.
 *
 * The boot sector is loaded to 0x7C00, i.e. over this code, so the MBR first
 * relocates its whole sector to 0x0600 and continues from there. Data
 * references (scratch, partition table, messages) are relative to the
 * relocated copy via reloc_shift.
 *
 * This machine may be serial-less, so it says two things before it jumps:
 * how the firmware handed the stick over ("MBR hdd" = the BIOS booted it as a
 * hard disk with DL=0x80, "MBR fdd" = floppy/ZIP emulation with DL<0x80, where
 * the partition table is not reachable and the floppy image must be flashed
 * instead), and, if the EDD read is refused, that it fell back to CHS.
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
	cmpb  $0x80, %dl
	jb    say_fdd
	movw  $hdd_msg+reloc_shift, %si
	jmp   say_drive
say_fdd:
	movw  $fdd_msg+reloc_shift, %si
say_drive:
	call  print_string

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
	movl  %eax, part_lba+reloc_shift

	/* Read boot sector to 0x7C00 */
	pushw %ds
	popw  %es
	movw  $0x7C00, %bx

read_boot_sector:
	movl  part_lba+reloc_shift, %eax
	call  read_sector_lba
	jnc   check_signature

	/* No EDD on this firmware/drive (some BIOSes have no LBA path for
	 * USB): retry with CHS, converting the LBA with the geometry the
	 * BIOS reports. */
	movw  $chs_msg+reloc_shift, %si
	call  print_string
	movb  boot_drive+reloc_shift, %dl
	xorw  %ax, %ax
	int   $0x13                /* reset the drive first */
	movw  $0x7C00, %bx
	call  read_sector_chs
	jc    read_error

check_signature:
	/* Check boot signature */
	movw  $0x7DFE, %si
	cmpw  $0xAA55, (%si)
	jne   read_error

	/* Jump to boot sector */
	movb  boot_drive+reloc_shift, %dl
	ljmp  $0x0000, $0x7C00

read_error:
	movw  $read_err_msg+reloc_shift, %si
	call  print_string
	jmp   halt

/* Read one sector from LBA using INT 0x13 AH=0x42 (DS = 0) */
read_sector_lba:
	/* %eax = LBA, %es:%bx = buffer */
	movw  $0x500, %di
	movb  $0x10, (%di)        /* packet size */
	movb  $0, 1(%di)          /* reserved */
	movw  $1, 2(%di)          /* count = 1 */
	movw  %bx, 4(%di)         /* buffer offset */
	movw  %es, 6(%di)         /* buffer segment */
	movl  %eax, 8(%di)        /* LBA */
	movl  $0, 12(%di)         /* LBA high = 0 */

	movw  $0x500, %si         /* DS:SI -> disk address packet */
	movb  $0x42, %ah
	movb  boot_drive+reloc_shift, %dl
	int   $0x13
	ret

/* Read the sector at part_lba with INT 0x13 AH=0x02, using the geometry
 * INT 0x13 AH=0x08 reports for this drive.  CF set on failure. */
read_sector_chs:
	movb  boot_drive+reloc_shift, %dl
	movb  $0x08, %ah
	int   $0x13
	jc    chs_fail
	movb  %cl, %al
	andb  $0x3F, %al
	movb  %al, spt_w+reloc_shift
	movb  $0, spt_w+1+reloc_shift
	incb  %dh
	movb  %dh, heads_w+reloc_shift
	movb  $0, heads_w+1+reloc_shift
	cmpw  $0, spt_w+reloc_shift
	je    chs_fail

	movl  part_lba+reloc_shift, %eax
	xorw  %dx, %dx
	divw  spt_w+reloc_shift  /* ax = track, dx = sector - 1 */
	incw  %dx
	movw  %dx, %cx           /* cl = sector number (1-based) */
	xorw  %dx, %dx
	divw  heads_w+reloc_shift /* ax = cylinder, dx = head */
	movb  %dl, %dh           /* DH = head */
	movb  %al, %bl           /* cyl low, saved before BX is reused */
	movb  %ah, %al
	andb  $3, %al
	shlb  $6, %al
	orb   %al, %cl           /* CL = sector | cylinder bits 8..9 */
	movb  %bl, %ch           /* CH = cylinder bits 0..7 */
	movw  $0x0201, %ax       /* read one sector */
	movw  $0x7C00, %bx
	movb  boot_drive+reloc_shift, %dl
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

boot_drive:
	.byte 0
part_lba:
	.long 0
spt_w:
	.word 0
heads_w:
	.word 0

hdd_msg:
	.asciz "MBR hdd\r\n"      /* DL >= 0x80: USB hard disk */
fdd_msg:
	.asciz "MBR fdd\r\n"      /* floppy/ZIP emulation: no partition table */
no_boot_msg:
	.asciz "no active part"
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
