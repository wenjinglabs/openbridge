#include <stdint.h>
#include <stdio.h>

extern uint64_t workload(unsigned);

int main(void) {
    for (unsigned i = 0; i < 128; ++i)
        printf("%016llx\n", (unsigned long long)workload(i * 271828183u));
    return 0;
}
