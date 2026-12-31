ENTRY(bb_reset)
SECTIONS {
    .image 0 : {
        KEEP(*(.vectors))
        *(.text*) *(.rodata*) *(.data*)
        . = ALIGN(4);
    }
    .bss (NOLOAD) : {
        *(.bss*) *(COMMON)
    }
    ASSERT(SIZEOF(.bss) == 0, "BB image must have zero .bss")
    ASSERT(SIZEOF(.image) <= 96K, "BB image exceeds code SRAM")
    /DISCARD/ : { *(.ARM.exidx*) *(.comment) }
}
