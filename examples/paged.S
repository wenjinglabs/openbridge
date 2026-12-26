// Isolated RX areas with branches across the 16 KiB translation boundaries.
// There are no host dependencies and no absolute addresses in .text.
.text
.macro begin name
    .globl \name
    .type \name, %function
\name:
.endm
.macro finish name
    .size \name, .-\name
.endm
.set step, 16384
.Lstart:
begin paged_add
    stp x29, x30, [sp, #-16]!
    bl .Lfar
.Lback:
    ldp x29, x30, [sp], #16
    add x0, x0, #1
    ret
finish paged_add

begin paged_branch
    cbz x0, .Lzero
    cmp x0, #10
    b.hi .Lhigh
    tbnz w0, #0, .Lodd
    add x0, x0, #100
    ret
finish paged_branch

begin paged_loop
    mov x1, #0
.Lloop:
    cbz x0, .Ldone
    b .Lagain
.Ldone:
    mov x0, x1
    ret
finish paged_loop

begin paged_indirect
    adr x1, .Ltarget
    br x1
finish paged_indirect

begin paged_bad
    .inst 0xffffffff
    ret
finish paged_bad

// A call in the last word of a window returns to the next window.
.space step - 8 - (. - .Lstart)
begin paged_edge_call
    stp x29, x30, [sp, #-16]!
    bl .Lfar
    ldp x29, x30, [sp], #16
    ret
finish paged_edge_call
.Lodd:
    add x0, x0, #77
    ret
.space 2 * step - 8 - (. - .Lstart)
begin paged_fall
    add x0, x0, #2
    add x0, x0, #4
    add x0, x0, #8
    ret
finish paged_fall
.space 3 * step - 4 - (. - .Lstart)
begin paged_cond
    cbnz x0, .Lodd
    add x0, x0, #11
    ret
finish paged_cond

.space 8 * step + 24 - (. - .Lstart)
.Lagain:
    add x1, x1, x0
    sub x0, x0, #1
    b .Lloop
.Ltarget:
    add x0, x0, #13
    ret
.Lzero:
    mov x0, #99
    ret

.space 50 * step + 12 - (. - .Lstart)
.Lhigh:
    sub x0, x0, #3
    ret

.space 108 * step - (. - .Lstart)
.Lfar:
    add x0, x0, #41
    ret
begin paged_last
    add x0, x0, #19
    ret
finish paged_last
