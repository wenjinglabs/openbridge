// A complete 64 KiB RX segment to exercise full-range dispatch and budgets.
.text
.globl large_add
.type large_add, %function
large_add:
    .rept 16383
    add x0, x0, #1
    .endr
    ret
.size large_add, .-large_add
#ifdef OVER_LIMIT
    ret
#endif
