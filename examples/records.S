.text
.global copy_records
.type copy_records, %function
// Copy count records {uint32_t key, value}, then return the sum of their values.
copy_records:
    mov x3, xzr
    cbz w2, 2f
1:  ldp w4, w5, [x0], #8
    stp w4, w5, [x1], #8
    add x3, x3, x5
    sub w2, w2, #1
    cbnz w2, 1b
2:  mov x0, x3
    ret
.size copy_records, .-copy_records
