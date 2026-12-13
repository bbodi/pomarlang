#include <assert.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

typedef struct { float x, y; } Vec2;
int64_t add_base(int64_t);
Vec2 vec_add(Vec2, Vec2);
int64_t fill_buf(uint8_t *, int64_t);
int64_t call_internal(int64_t);

#ifdef COUNT_INIT
static int init_calls;
void __real_pmr_init(void);
void __wrap_pmr_init(void) {
	__atomic_add_fetch(&init_calls, 1, __ATOMIC_RELAXED);
	__real_pmr_init();
	assert(add_base(0) == 100);   /* a callback on the initializing thread can reenter */
}
#endif

static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t ready = PTHREAD_COND_INITIALIZER;
static int waiting;

static void *first_call(void *arg) {
	pthread_mutex_lock(&lock);
	waiting++;
	pthread_cond_broadcast(&ready);
	while (waiting < 2) pthread_cond_wait(&ready, &lock);
	pthread_mutex_unlock(&lock);

	int64_t x = *(int64_t *)arg;
	assert(add_base(x) == 100 + x);
	assert(call_internal(x) == 100 + x);
	Vec2 sum = vec_add((Vec2){1.5f, -2}, (Vec2){2.5f, 5});
	assert(sum.x == 4 && sum.y == 3);
	return NULL;
}

int main(void) {
	pthread_t threads[2];
	int64_t inputs[] = {23, -7};
	for (int i = 0; i < 2; i++) assert(!pthread_create(&threads[i], NULL, first_call, &inputs[i]));
	for (int i = 0; i < 2; i++) assert(!pthread_join(threads[i], NULL));
#ifdef COUNT_INIT
	assert(init_calls == 1);
#endif
	uint8_t buf[5] = {0};
	assert(fill_buf(buf, 4) == 4);
	assert(!memcmp(buf, (uint8_t[]){1, 2, 3, 4, 0}, sizeof buf));
	puts("host verified exports");
	return 0;
}
