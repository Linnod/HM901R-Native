ENTRY(bb_reset)
SECTIONS {
    .image 0x00000000 : {
        KEEP(*(.vectors))
        *(.text*) *(.rodata*) *(.data*)
        . = ALIGN(4);
    }
    ASSERT(SIZEOF(.image) <= 131072, "BB AAC image exceeds 128 KiB code SRAM")
    .bss 0x01025000 (NOLOAD) : {
        __bss_start = .;
        *(.bss*) *(COMMON)
        . = ALIGN(4);
        __bss_end = .;
    }
    ASSERT(__bss_end <= 0x0105c000, "BB AAC .bss reaches stack")
    /DISCARD/ : { *(.ARM.exidx*) *(.comment) }
}
