/* OribusDM - PS4 download manager
 * prx_loader_entry.S - BinLoader entry + 64-byte payload header.
 *
 * BinLoader jumps to the first byte of the blob. Bytes 0-1 are `jmp +62`,
 * which lands on payload_entry at offset 64. The header carries a magic,
 * version, header/entry offsets and flags for host-side validation and for
 * future loaders that want to parse it.
 */
    .section .payload_header,"ax",@progbits
    .globl _start
_start:
    .byte 0xEB, 0x3E          /* jmp payload_entry (offset 64) */
    .ascii "ORIBLDR1"         /* 8-byte magic at offset 2 */
    .long 1                   /* version */
    .long 64                  /* header size */
    .long 64                  /* entry offset */
    .long 0                   /* flags */
    .zero 38                  /* pad to 64 bytes */

    .section .text,"ax",@progbits
    .globl payload_entry
payload_entry:
    call oribus_payload_main
    ret
