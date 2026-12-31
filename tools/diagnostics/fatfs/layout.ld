/* Synthetic Unicorn addresses. No reservation in a firmware overlay. */
ENTRY(f_mount)
EXTERN(f_open f_close f_read f_lseek f_opendir f_readdir f_closedir)
EXTERN(volume files directory info)
SECTIONS {
    .text 0x08000000 : { *(.text*) }
    .rodata : { *(.rodata*) }
    .bss 0x20000000 (NOLOAD) : { *(.bss*) *(COMMON) }
    .data : { *(.data*) }
    /DISCARD/ : { *(.ARM.exidx*) *(.ARM.extab*) *(.comment) }
}
