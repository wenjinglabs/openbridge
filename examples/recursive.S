.text
.global recursive_sum
.type recursive_sum, %function
recursive_sum:
    cbz x0, 1f
    stp x19, x30, [sp, #-16]!
    mov x19, x0
    sub x0, x0, #1
    bl recursive_sum_local
    add x0, x0, x19
    ldp x19, x30, [sp], #16
1:  ret
.set recursive_sum_local, recursive_sum
.size recursive_sum, .-recursive_sum
