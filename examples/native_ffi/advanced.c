#include <stdint.h>
#include <stdlib.h>
void *owffi_alloc(int32_t value) {
    int32_t *p = malloc(sizeof(*p));
    if (p) *p = value;
    return p;
}
int32_t owffi_read(void *p) { return p ? *(int32_t *)p : 0; }
int32_t owffi_dispose(void *p) { free(p); return 1; }
int32_t owffi_apply(int32_t (*cb)(int32_t),int32_t value) {
    return cb(value);
}
