// Keep every supported name as a real versioned NDK import even when Clang
// would inline a constant-sized call. AAPCS64 arguments pass through unchanged.
.text
.macro libc name
    .global test_\name
    .type test_\name,%function
test_\name:
    b \name
    .size test_\name,.-test_\name
.endm

libc __memcpy_chk
libc __memmove_chk
libc __memset_chk
libc __memchr_chk
libc __memrchr_chk
libc __strlen_chk
libc __strchr_chk
libc __strrchr_chk
libc __strcpy_chk
libc __stpcpy_chk
libc __strcat_chk
libc __strncat_chk
libc __strncpy_chk
libc __stpncpy_chk
libc __strlcpy_chk
libc __strlcat_chk
libc __strncpy_chk2
libc __stpncpy_chk2
libc mempcpy
libc memrchr
libc strcmp
libc strchr
libc strrchr
libc strchrnul
libc strcpy
libc stpcpy
libc strcat
libc strncat
libc strncpy
libc stpncpy
libc strlcpy
libc strlcat
