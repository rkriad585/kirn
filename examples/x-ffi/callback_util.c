#include <stdint.h>

typedef int64_t (*kirn_compare_fn)(int64_t, int64_t);

int64_t kirn_call_compare(kirn_compare_fn cb, int64_t a, int64_t b) {
    return cb(a, b);
}

void kirn_qsort_i64(int64_t *values, int64_t count, kirn_compare_fn cb) {
    for (int64_t i = 0; i < count; ++i) {
        for (int64_t j = i + 1; j < count; ++j) {
            if (cb(values[i], values[j]) > 0) {
                int64_t tmp = values[i];
                values[i] = values[j];
                values[j] = tmp;
            }
        }
    }
}
