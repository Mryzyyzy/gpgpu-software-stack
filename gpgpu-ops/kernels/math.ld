/* 固定位置无关代码和常量的相对位置；不携带运行时链接器。 */
ENTRY(_start)
SECTIONS {
    . = 0;
    .text : { *(.text.entry) *(.text*) }
    .rodata : { *(.rodata*) *(.srodata*) }
    /DISCARD/ : { *(.comment) *(.note*) *(.riscv.attributes) }
}
