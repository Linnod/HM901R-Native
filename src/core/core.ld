ENTRY(native_entry)
SECTIONS {
    .decoder 0x03000000 (NOLOAD) : {
        decoder_base = .;
        KEEP(*(.decoder))
    }
    ASSERT(. == 0x0301dc00, "Decoder must end at retained page")
    .stacks 0x0301e000 (NOLOAD) : {
        fault_stack = .;
        . += 1024;
        fault_top = .;
        guard = .;
        . += 8;
        stack_bottom = .;
        . += 6400;
        stack_top = .;
    }
    ASSERT(stack_top <= 0x03020000, "Stack overlaps Native code")
    .image 0x03020000 : {
        KEEP(*(.vectors))
        *(.text*) *(.volume_steps) *(.early) *(.rodata*)
        . = ALIGN(4);
        native_readonly_end = .;
        *(.data*)
        . = ALIGN(4);
    }
    .state ALIGN(32) (NOLOAD) : {
        *(.bss*) *(COMMON) *(.work)
        . = ALIGN(8);
        native_state_end = .;
    }
    ASSERT(native_state_end <= 0x03090000, "Native exceeds loader RAM")
    .pmu 0x03092000 (NOLOAD) : {
        *(.pmu)
        pmu_end = .;
    }
    ASSERT(pmu_end <= 0x0309ee00, "Journal overlaps retained Preboot page")
    /DISCARD/ : {
        *(.ARM.exidx*) *(.comment)
        /* Zig builds its runtime separately, without the C debug path mappings. */
        *libcompiler_rt.a:*(.debug*)
    }
}
