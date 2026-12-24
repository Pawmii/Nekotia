OUTPUT_FORMAT(elf64-x86-64)
ENTRY(driver_load)
SECTIONS {
    . = DRIVER_BASE;
    .text : { *(.text .text.*) }
    . = ALIGN(4096);
    __rx_end = .;
    .rodata : { *(.rodata .rodata.*) }
    . = ALIGN(4096);
    __ro_end = .;
    .data : { *(.data .data.*) }
    .bss (NOLOAD) : { *(.bss .bss.*) *(COMMON) }
    . = ALIGN(4096);
    __image_end = .;
    .init_array : { *(.init_array*) *(.fini_array*) *(.ctors*) *(.dtors*) }
    ASSERT(SIZEOF(.init_array) == 0, "modules must initialize explicitly in driver_load")
    ASSERT(__image_end - DRIVER_BASE <= 0x200000, "driver exceeds slot")
    /DISCARD/ : { *(.eh_frame*) *(.note*) *(.comment) }
}
