#include <stdint.h>

typedef int64_t (*kirn_compare_fn)(int64_t, int64_t);

int64_t kirn_call_compare(kirn_compare_fn cb, int64_t a, int64_t b) {
    return cb(a, b);
}
