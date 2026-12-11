/* IRQ_RETURN_DS <cs_offset>
 *
 * Load DS/ES/FS/GS for the context we are about to IRET to, in a stub that
 * switched them to the kernel selectors to run C code.
 *
 * Why: an IRET to a less privileged level nulls DS/ES/FS/GS whose DPL is
 * lower than the new CPL.  Coming back to ring 3 with 0x10 (DPL 0) therefore
 * leaves the process with a *null* DS, and user code #GPs on its first data
 * access (even a simple stack-buffer store through a pointer).  QEMU does not
 * model this nulling, so it only shows up on real hardware.
 *
 * Ring-3 contexts get the user data selector (0x23).  Ring-0 contexts get
 * 0x10 for DS/ES/FS and 0x28 for GS: GS is the per-CPU data selector whose
 * base points at this CPU's struct cpu, and this_cpu()/current_proc() read
 * through it.  <cs_offset> is the byte offset of the saved CS in the current
 * frame (pusha is 32 bytes, then the CPU's EIP/CS/EFLAGS: offset 36).
 * Clobbers %cx, which the caller restores via popa.
 */
.macro IRQ_RETURN_DS cs_offset
	/* Keep interrupts out until the IRET: a handler may have enabled them
	 * (SYS_WM_PRESENT does, around the damage flush), and a timer tick
	 * between the selector load below and the IRET would enter with a
	 * ring-0 frame and restore DS=0x10.  The IRET to ring 3 then nulls DS
	 * (DPL 0 < CPL 3) and the process #GPs on its next data access. */
	cli
	movw  \cs_offset(%esp), %cx
	andw  $3, %cx
	cmpw  $3, %cx
	jne   1f
	movw  $0x23, %cx
	movw  %cx, %ds
	movw  %cx, %es
	movw  %cx, %fs
	movw  %cx, %gs
	jmp   2f
1:
	movw  $0x10, %cx
	movw  %cx, %ds
	movw  %cx, %es
	movw  %cx, %fs
	movw  $0x28, %cx
	movw  %cx, %gs
2:
.endm
