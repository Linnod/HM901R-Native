ENTRY(usb_entry)
SECTIONS {
    .overlay 0x03000000 : {
        KEEP(*(.entry))
        *(.text*) *(.rodata*) *(.data*)
        . = ALIGN(4);
    }
    .bss (NOLOAD) : {
        *(.bss*) *(COMMON)
    }
    ASSERT(SIZEOF(.bss)==0, "USB state must be initialized explicitly")
    ASSERT(. <= 0x03010000, "USB code overlaps read buffer")
    /DISCARD/ : { *(.ARM.exidx*) *(.comment) }
}
