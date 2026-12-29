/* Guest blob layout: position-independent, loaded at guest_base.
 * _start must be at offset 0. No dynamic relocations: code is PIC
 * (-fPIC, adrp/adr only), data is constants. */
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
