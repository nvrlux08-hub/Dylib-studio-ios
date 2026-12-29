/* Guest blob layout: position-independent, loaded at guest_base.
 * _start at offset 0. Same layout as bench/guest/guest.ld. */
ENTRY(_start)
SECTIONS {
  . = 0;
  .text : {
    KEEP(*(.text.start))
    *(.text*)
  }
  .rodata : { *(.rodata*) }
  .data : { *(.data*) }
  .bss : { *(.bss*) *(COMMON) }
  /DISCARD/ : { *(.note*) *(.eh_frame*) *(.comment) }
}
