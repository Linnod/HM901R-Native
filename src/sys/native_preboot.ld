/* Keep the factory preload destinations. Only the reset stub runs high. */
ENTRY(Reset_Handler)
SECTIONS {
    .text 0x0308487C : {
        KEEP(*(.identity))
        KEEP(*(.text.Reset_Handler))
        KEEP(*(.text.early_fault))
        . = ALIGN(4);
    }
    ASSERT(. <= 0x03086D20, "reset stub overlaps next Stock module")
    .resident 0x03009000 : AT(0x03060100) {
        resident_start = .;
        *(.early) *(.text*) *(.rodata*)
        . = ALIGN(4);
        resident_end = .;
    }
    resident_src = LOADADDR(.resident);
    .work (NOLOAD) : { *(.work) }
    ASSERT(. <= 0x03010000, "preboot overlaps transfer buffers")
    .scratch 0x03010000 (NOLOAD) : { *(.scratch*) }
    ASSERT(SIZEOF(.scratch) == 16384, "unexpected staging buffers")
    .bss 0x03005800 (NOLOAD) : { bss_start = .; *(.bss*) bss_end = .; }
    ASSERT(bss_end <= 0x03008000, "preboot overlaps application header")
    /DISCARD/ : { *(.ARM.exidx*) *(.ARM.extab*) *(.comment) }
}
