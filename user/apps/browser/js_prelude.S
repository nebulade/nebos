/* Embeds js_prelude.js (the browser's Web API layer) as a NUL-terminated
 * string for js_browser.c.  The build strips its comments and indentation
 * first (tools/jsstrip.c -> build/user/apps/browser/js_prelude.min.js). */
	.section .rodata
	.globl js_prelude_source
js_prelude_source:
	.incbin "js_prelude.min.js"
	.byte 0
	.section .note.GNU-stack,"",@progbits
