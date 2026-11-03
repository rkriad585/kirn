#include <stdint.h>
#include <stdlib.h>

void *make_buffer(int64_t len) {
    return calloc((size_t)len, 1);
}

void fill_buffer(void *buffer, int64_t len, int64_t value) {
    unsigned char *bytes = (unsigned char *)buffer;
    for (int64_t i = 0; i < len; ++i) bytes[i] = (unsigned char)value;
}
