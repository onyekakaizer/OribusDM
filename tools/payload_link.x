/* OribusDM-Loader.bin layout: 64-byte header at offset 0, entry code at 64. */
ENTRY(payload_entry)
SECTIONS
{
    . = 0;
    .payload_header : ALIGN(4) {
        KEEP(*(.payload_header))
    }
    .text : ALIGN(16) {
        *(.text .text.*)
    }
    .rodata : ALIGN(16) {
        *(.rodata .rodata.*)
    }
    .data : ALIGN(16) {
        *(.data .data.*)
    }
    .bss : ALIGN(16) {
        *(.bss .bss.*)
        *(COMMON)
    }
    /DISCARD/ : {
        *(.comment)
        *(.note*)
        *(.eh_frame*)
        *(.rela*)
        *(.dynsym)
        *(.dynstr)
        *(.dynamic)
        *(.got*)
        *(.plt*)
    }
}
