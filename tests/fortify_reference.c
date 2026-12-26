#include <stdint.h>
#include <stdio.h>

extern uint64_t format_record(char*, const char*, size_t, unsigned);

int main(void) {
    for (unsigned i = 0; i < 512; ++i) {
        const unsigned seed = i * 271828183u;
        char input[64], out[64] = {0};
        for (unsigned j = 0; j < 64; ++j)
            input[j] = (char)(seed + 37 * j);
        const uint64_t value = format_record(out, input, i % 64, seed);
        printf("%016llx ", (unsigned long long)value);
        for (unsigned j = 0; j < 64; ++j) printf("%02x", (unsigned char)out[j]);
        printf("\n");
    }
}
