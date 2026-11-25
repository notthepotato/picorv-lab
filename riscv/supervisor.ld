/* Link the supervisor as a flat, position-independent blob starting at 0. */
ENTRY(_start)
SECTIONS
{
    . = 0;
    .text : {
        *(.text.start)
        *(.text*)
    }
    /DISCARD/ : { *(.data*) *(.bss*) *(.comment) *(.riscv.attributes) }
}
