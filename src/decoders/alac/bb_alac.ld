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
    ASSERT(SIZEOF(.bss) == 0, "BB ALAC image must have zero .bss")
    ASSERT(SIZEOF(.image) <= 65536, "BB ALAC image exceeds 64 KiB code SRAM")
    /DISCARD/ : { *(.ARM.exidx*) *(.comment) }
}
