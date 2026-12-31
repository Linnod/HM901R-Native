SECTIONS {
    .overlay 0x03014000 : {
        KEEP(*(.entry))
        *(.text*) *(.rodata*) *(.data*)
        . = ALIGN(4);
    }
    .bss (NOLOAD) : {
        *(.bss*) *(COMMON)
    }
    ASSERT(SIZEOF(.bss) == 0, "Decoder host overlay must have zero ARM .bss")
    ASSERT(ADDR(.overlay) + SIZEOF(.overlay) <= 0x03017000, "Decoder host overlay exceeds slot")
    /* One active decoder. The file loader copies only .overlay.
       Each open must initialize its own state before first use. */
    .host_state 0x03017000 (NOLOAD) : { *(.host_state) }
    ASSERT(. <= 0x0301bc00, "Decoder state exceeds shared host slot")
    /DISCARD/ : { *(.ARM.exidx*) *(.comment) }
}
