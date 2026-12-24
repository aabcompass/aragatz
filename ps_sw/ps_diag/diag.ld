ENTRY(_start)
MEMORY { DDR (rwx) : ORIGIN = 0x00100000, LENGTH = 1M }
PHDRS { code PT_LOAD FLAGS(5); ram PT_LOAD FLAGS(6); }
SECTIONS {
    .text : { KEEP(*(.text.entry)) *(.text*) *(.rodata*) } > DDR :code
    .data ALIGN(4096) : { *(.data*) } > DDR :ram
    .bss (NOLOAD) : {
        . = ALIGN(32);
        __bss_start = .;
        *(.bss*) *(COMMON)
        . = ALIGN(32);
        . += 0x4000;
        __end = .;
    } > DDR :ram
    /DISCARD/ : { *(.ARM.exidx*) *(.ARM.extab*) *(.comment*) *(.note*) }
}
