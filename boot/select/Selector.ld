/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Origin: Project-SunUEFI e195e1c7f11a2beb89648abf5c74b72d9071a66d, uefi/handoff/bootselect/BootSelect.ld. */
ENTRY(_start)
SECTIONS {
    . = 0;
    .text : { KEEP(*(.text.entry)) *(.text*) }
    .rodata : ALIGN(16) { *(.rodata*) }
    .data : ALIGN(16) { *(.data*) }
    .got : ALIGN(16) { *(.got*) }
    .rela.dyn : ALIGN(16) { *(.rela*) }
    .bss (NOLOAD) : ALIGN(16) { *(.bss*) *(COMMON) }
    .stack (NOLOAD) : ALIGN(16) { . += 16384; __stack_end = .; }
    __mac_entry = ALIGN(SELECTOR_IMAGE_OFFSET + ., 0x200000) - SELECTOR_IMAGE_OFFSET;
    /DISCARD/ : { *(.comment) *(.note*) *(.eh_frame*) }
}
ASSERT(SIZEOF(.data) == 0, "selector must not contain writable .data")
ASSERT(SIZEOF(.bss) == 0, "selector must not contain uninitialized .bss")
ASSERT(SIZEOF(.got) == 0, "selector must not require a GOT")
ASSERT(SIZEOF(.rela.dyn) == 0, "selector must not contain runtime relocations")
