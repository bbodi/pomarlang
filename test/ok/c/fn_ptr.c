#include <stdint.h>
#include <stddef.h>

static int32_t c_abs32(int32_t x) { return x < 0 ? -x : x; }

/* a C function pointer handed out at runtime, as dlsym or a GL loader would */
void *c_lookup(const char *name) {
	return name[0] == 'a' ? (void *)c_abs32 : NULL;
}
int32_t (*c_abs_fn(void))(int32_t) { return c_abs32; }

/* calls a callback on each element and sums the results; a NULL callback sums them as they are */
int64_t c_sum_with(const int32_t *xs, int64_t n, int32_t (*f)(int32_t)) {
	int64_t s = 0;
	for (int64_t i = 0; i < n; i++) s += f ? f(xs[i]) : xs[i];
	return s;
}

/* a context pointer passed back to the callback as void* */
void c_each(int64_t n, void (*f)(void *, int64_t), void *ctx) {
	for (int64_t i = 0; i < n; i++) f(ctx, i);
}

/* a callback through a pointer C writes */
void c_store(int32_t (**out)(int32_t)) { *out = c_abs32; }
