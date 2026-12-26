.text
.global sum_plus_one
.type sum_plus_one, %function
sum_plus_one:
    add x0, x0, x1
    add x0, x0, #1
    ret
.size sum_plus_one, .-sum_plus_one
