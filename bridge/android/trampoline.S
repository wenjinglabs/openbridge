// Each entry uses exactly 16 bytes. Capture the Android x86-64 SysV
// integer, FP and overflow arguments before entering the C++ dispatcher.
.text
.p2align 4
.globl ob_art_stubs
.hidden ob_art_stubs
.type ob_art_stubs,@function
ob_art_stubs:
.set index, 0
.rept 256
    endbr64
    movl $index, %r10d
    jmp .Lcapture
    .balign 16
    .set index, index + 1
.endr
.size ob_art_stubs, .-ob_art_stubs
.hidden ob_art_enter
.Lcapture:
    .cfi_startproc
    subq $120, %rsp
    .cfi_adjust_cfa_offset 120
    movq %rdi, 0(%rsp)
    movq %rsi, 8(%rsp)
    movq %rdx, 16(%rsp)
    movq %rcx, 24(%rsp)
    movq %r8, 32(%rsp)
    movq %r9, 40(%rsp)
    movq %xmm0, 48(%rsp)
    movq %xmm1, 56(%rsp)
    movq %xmm2, 64(%rsp)
    movq %xmm3, 72(%rsp)
    movq %xmm4, 80(%rsp)
    movq %xmm5, 88(%rsp)
    movq %xmm6, 96(%rsp)
    movq %xmm7, 104(%rsp)
    leaq 128(%rsp), %rax
    movq %rax, 112(%rsp)
    movl %r10d, %edi
    movq %rsp, %rsi
    call ob_art_enter
    movq %rax, %xmm0
    addq $120, %rsp
    .cfi_adjust_cfa_offset -120
    ret
    .cfi_endproc
.section .note.GNU-stack,"",@progbits
