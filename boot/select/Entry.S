/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Origin: slwyts <slwyts@foxmail.com>, Project-SunUEFI e195e1c7f11a2beb89648abf5c74b72d9071a66d,
 * uefi/handoff/bootselect/Entry.S. Adapted for the Erhai retained-memory request and two direct branches. */
.section .text.entry,"ax",%progbits
.global _start
.type _start,%function
_start:
    mov x22, x0
    mov x23, x1
    mov x24, x2
    mov x25, x3
    mov x26, sp
    mrs x27, daif
    msr daifset, #15
    adr x9, __stack_end
    mov sp, x9
    mov x0, x22
    bl selector_entry
    cbnz w0, .Lmac
    adr x19, _start
    ldr x9, =SELECTOR_OFFSET
    sub x19, x19, x9
    ldr w8, .Llinux_code1
    sbfx x8, x8, #0, #26
    add x4, x19, #4
    add x4, x4, x8, lsl #2
    b .Lrestore
.Lmac:
    adrp x4, __mac_entry
    add x4, x4, :lo12:__mac_entry
.Lrestore:
    mov sp, x26
    mov x0, x22
    mov x1, x23
    mov x2, x24
    mov x3, x25
    msr daif, x27
    isb
    br x4
.Llinux_code1:
    .word LINUX_CODE1
.size _start, .-_start

/* Require EL1 with MMU disabled before touching physical MMIO or framebuffer RAM. */
.global selector_cpu_ok
.type selector_cpu_ok,%function
selector_cpu_ok:
    mrs x9, CurrentEL
    lsr x9, x9, #2
    cmp x9, #1
    b.ne 1f
    mrs x10, sctlr_el1
    tst x10, #1
    cset w0, eq
    ret
1:  mov w0, #0
    ret
.size selector_cpu_ok, .-selector_cpu_ok

.global selector_counter
.type selector_counter,%function
selector_counter:
    isb
    mrs x0, cntvct_el0
    ret
.size selector_counter, .-selector_counter

.global selector_frequency
.type selector_frequency,%function
selector_frequency:
    mrs x0, cntfrq_el0
    ret
.size selector_frequency, .-selector_frequency

/* Clean and invalidate the range before verifying consumed pmsg or scanning out pixels. */
.global selector_flush
.type selector_flush,%function
selector_flush:
    cbz x1, 2f
    mrs x9, ctr_el0
    ubfx x10, x9, #16, #4
    mov x11, #4
    lsl x11, x11, x10
    sub x10, x11, #1
    bic x10, x0, x10
    add x12, x0, x1
1:  dc civac, x10
    add x10, x10, x11
    cmp x10, x12
    b.lo 1b
    dsb sy
2:  ret
.size selector_flush, .-selector_flush
.section .note.GNU-stack,"",%progbits
