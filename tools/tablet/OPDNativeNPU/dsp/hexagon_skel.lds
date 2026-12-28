/* SPDX-License-Identifier: MIT */
/* Adapted from sqlsec/Snapdragon-Hackintosh eaa3489, tools/cdsp-npu/hexagon_skel.lds.
 * Copyright (c) 2026 sqlsec and the Snapdragon Hackintosh contributors. */
PHDRS {
  text PT_LOAD FILEHDR PHDRS FLAGS(5);
  data PT_LOAD FLAGS(6);
  dynamic PT_DYNAMIC FLAGS(6);
}
SECTIONS {
  . = SIZEOF_HEADERS;
  .dynsym : { *(.dynsym) } :text
  .dynstr : { *(.dynstr) } :text
  .hash : { *(.hash) } :text
  .rela.dyn : { *(.rela.dyn) } :text
  .rela.plt : { *(.rela.plt) } :text
  .plt : { *(.plt) } :text
  .text : { *(.text .text.*) } :text
  .rodata : { *(.rodata .rodata.*) } :text

  . = ALIGN(0x1000);
  .dynamic : { *(.dynamic) } :data :dynamic
  .data : { *(.data .data.* .sdata .sdata.*) } :data
  .got : { *(.got) } :data
  .got.plt : { *(.got.plt) } :data
  .bss : { *(.bss .bss.* .sbss .sbss.* COMMON) } :data

  /DISCARD/ : { *(.note.gnu.build-id) *(.eh_frame*) *(.gnu.hash) }
}
