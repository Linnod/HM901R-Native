"""Compile the one production preboot and recovery image."""
from tools.build import build, compiler

START = 0x54034
RAM = 0x0308487C


def compile_sys(root=None):
    source = (root or build.ROOT)/'src/sys/recovery.c'
    script = source.with_name('native_preboot.ld')
    args = ['-cc1', '-triple', 'thumbv7m-none-unknown-eabi', '-target-cpu', 'cortex-m3',
            '-Oz', '-std=gnu11', '-ffreestanding', '-fno-builtin', '-Wall', '-Werror',
            '-mrelocation-model', 'static', '-emit-obj', '-ffunction-sections', source]
    return compiler.read_elf(compiler.compile_elf('recovery', args,
                                                 linker_script=script))
