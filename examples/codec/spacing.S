// Move the unmodified NDK libz.a code 1.5 MiB away from the JNI entry.
// The island is unreachable. A page translator must not decode it eagerly.
.section .text.spacing,"ax",%progbits
.globl ob_codec_spacing
.hidden ob_codec_spacing
ob_codec_spacing:
    .inst 0xffffffff
    .space 1572860
.size ob_codec_spacing, . - ob_codec_spacing
.section .note.GNU-stack,"",%progbits
