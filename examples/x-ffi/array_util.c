#include <stdint.h>

void increment_array(int64_t *values, int64_t len) {
    for (int64_t i = 0; i < len; ++i) values[i] += 1;
}
