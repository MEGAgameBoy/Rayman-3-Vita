ENTRY(_start)
SECTIONS
{
    . = 0x80003100;
    .text : { *(.text.start) *(.text .text.*) }
    . = ALIGN(32);
    .rodata : { *(.rodata .rodata.*) }
    . = ALIGN(32);
    .data : { *(.data .data.*) *(.sdata .sdata.*) }
    . = ALIGN(32);
    .bss : { *(.bss .bss.*) *(.sbss .sbss.*) *(COMMON) }
    /DISCARD/ : { *(.comment) *(.eh_frame) *(.note*) *(.gnu*) }
}
