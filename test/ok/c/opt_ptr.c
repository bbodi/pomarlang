#include <stddef.h>
#include <stdint.h>
typedef struct { int32_t *first, *second; } Pair;
/* the first value above the limit, or NULL */
int32_t *c_find_above(int32_t *values, int64_t count, int32_t limit) {
	for (int64_t i = 0; i < count; i++) if (values[i] > limit) return &values[i];
	return NULL;
}
/* what p points at, or the fallback for NULL */
int32_t c_read_or(const int32_t *p, int32_t fallback) { return p ? *p : fallback; }
Pair c_pair(int32_t *first, int32_t *second) { Pair pair = { first, second }; return pair; }
int32_t c_pair_count(Pair pair) { return (pair.first != NULL) + (pair.second != NULL); }
