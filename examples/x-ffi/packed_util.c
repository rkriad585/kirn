#include <stdint.h>

typedef struct { int64_t a; int64_t b; } Pair;

int64_t sum_pair(Pair p) { return p.a + p.b; }
