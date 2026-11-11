/* Embeds js_prelude.js (the browser's Web API layer) as a NUL-terminated
 * string for js_browser.c. */
	.section .rodata
	.globl js_prelude_source
js_prelude_source:
	.incbin "js_prelude.js"
	.byte 0
	.section .note.GNU-stack,"",@progbits
