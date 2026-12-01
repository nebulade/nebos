/* Linux copy of the ring-3 heap extension header.  The real one lives in
 * libc/include/; the Linux build uses the system headers, so this keeps the
 * single declaration available without shadowing libc. */
#ifndef LIBC_UCMD_HEAP_H
#define LIBC_UCMD_HEAP_H

void heap_reset(void);

#endif
