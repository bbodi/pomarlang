#include "scale.h"
long long c_scaled(long long x) { return x * SCALE_BY + OFFSET; }
long long c_sum(const long long *xs, long long n) { long long s = 0; for (long long i = 0; i < n; i++) s += xs[i]; return s; }
