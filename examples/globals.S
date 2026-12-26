.section .data.rel.ro,"aw",%progbits
.balign 8
counter_pointer:
    .xword counter

.data
.balign 8
increment:
    .xword 7

.bss
.balign 8
counter:
    .zero 8

.text
.global accumulate
.type accumulate, %function
accumulate:
.Ladd:
    adrp x1, counter_pointer
    ldr x1, [x1, :lo12:counter_pointer]
    ldr x2, [x1]
    adr x3, increment
    ldr x3, [x3]
    add x0, x0, x3
    add x0, x0, x2
    str x0, [x1]
    ret
.size accumulate, .-accumulate

.global accumulate_twice
.type accumulate_twice, %function
accumulate_twice:
    stp x19, x30, [sp, #-16]!
    mov x19, x0
    bl .Ladd
    mov x0, x19
    bl .Ladd
    ldp x19, x30, [sp], #16
    ret
.size accumulate_twice, .-accumulate_twice
