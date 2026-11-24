/* Link script of both phases: from __mx_base to __mx_top (the Makefile), the
   stack just below __mx_top. */
OUTPUT_ARCH(mips)
ENTRY(__start)
MEMORY { ram : ORIGIN = __mx_base, LENGTH = __mx_top - __mx_base }
PHDRS { text PT_LOAD; }
SECTIONS {
  .text __mx_base : { KEEP(*(.text.start)) *(.text .text.*) } >ram :text
  .rodata : ALIGN(16) { *(.rodata .rodata.*) } >ram
  .data : ALIGN(64) { *(.data .data.*) *(.sdata .sdata.*) } >ram
  _gp = ALIGN(128) + 0x7ff0;
  .bss (NOLOAD) : ALIGN(64) {
    __bss_start = .;
    *(.bss.lines)
    . = ALIGN(64);
    *(.sbss .sbss.*) *(.bss .bss.*) *(COMMON)
    . = ALIGN(16);
    __bss_end = .;
  } >ram
  _end = .;
  /DISCARD/ : { *(.MIPS.abiflags) *(.reginfo) *(.gnu.attributes) *(.comment) *(.pdr) }
  __stack_size = __mx_stack_size;
  __stack = __mx_top - __mx_stack_size;
}
ASSERT(_end <= __stack, "the program and its stack do not fit")
