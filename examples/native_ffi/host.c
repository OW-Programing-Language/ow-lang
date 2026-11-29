#include <stdint.h>
#include <string.h>

int32_t owffi_add(int32_t a, int32_t b) {
    return a + b;
}
int32_t owffi_utf8(const char *label, int32_t expected) {
    return label && strlen(label) == (size_t)expected;
}

double owffi_half(double value) { return value / 2.0; }
