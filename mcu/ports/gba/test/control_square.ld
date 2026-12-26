ENTRY(_start)
MEMORY { ROM : ORIGIN = 0x08000000, LENGTH = 32M }
SECTIONS {
  . = 0x08000000;
  .text : { *(.romhead) *(.text*) *(.rodata*) } > ROM
}
