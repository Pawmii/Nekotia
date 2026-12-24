// Initialized bytes exercise the file reader and signature check. BSS must
// reserve additional pages without increasing the size of the file.
.section .rodata
.fill 16 * 1024 * 1024, 1, 0x5a
.section .bss
.skip 3 * 1024 * 1024
