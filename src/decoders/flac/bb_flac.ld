ENTRY(bb_reset)
SECTIONS {
    .image 0x00000000 : {
        KEEP(*(.vectors))
        *(.text*) *(.rodata*) *(.data*)
        . = ALIGN(4);
    }
    .bss (NOLOAD) : {
        *(.bss*) *(COMMON)
    }
    ASSERT(SIZEOF(.bss) == 0, "BB FLAC image must have zero .bss")
    ASSERT(SIZEOF(.image) <= 16384, "BB FLAC image exceeds 16 KiB code SRAM")
    /DISCARD/ : { *(.ARM.exidx*) *(.comment) }
}
