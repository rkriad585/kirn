#include <stdint.h>

void increment_bytes(uint8_t *data, int64_t len) {
    for (int64_t i = 0; i < len; ++i) data[i] += 1;
}
