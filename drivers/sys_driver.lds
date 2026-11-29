OUTPUT_FORMAT(elf64-x86-64)
ENTRY(_start)

PHDRS
{
    text    PT_LOAD    FLAGS(5); /* R | X */
    data    PT_LOAD    FLAGS(6); /* R | W */
    dynamic PT_DYNAMIC FLAGS(6);
}

SECTIONS
{
    . = 0x0;

    .text : ALIGN(0x1000) {
        *(.text.entry)
        *(.text .text.*)
        *(.rodata .rodata.*)
    } :text

    .dynsym  : { *(.dynsym) } :text
    .dynstr  : { *(.dynstr) } :text
    .gnu.hash : { *(.gnu.hash) } :text
    .hash    : { *(.hash) } :text
    .rela.dyn : { *(.rela.dyn .rela.*) } :text

    .data : ALIGN(0x1000) {
        *(.got .got.*)
        *(.data .data.*)
        *(.bss .bss.*)
        *(COMMON)
        BYTE(0);
    } :data

    .dynamic : {
        *(.dynamic)
    } :data :dynamic

    /DISCARD/ : {
        *(.eh_frame*)
        *(.note*)
        *(.comment*)
        *(.interp)
    }
}
