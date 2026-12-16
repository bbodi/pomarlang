/* LD_PRELOAD shim for test/thread_faults.sh: FAULT_CREATE=n fails the compiler's nth pthread_create,
   FAULT_JOIN=n its nth pthread_join (that thread is never joined). Children (cc, the linker) are left alone. */
#define _GNU_SOURCE
#include <dlfcn.h>
#include <errno.h>
#include <pthread.h>
#include <stdlib.h>
#include <string.h>

extern char *program_invocation_short_name;
static int creates, joins;
static int fault_at(const char *name) {
	const char *s = getenv(name);
	return s && !strncmp(program_invocation_short_name, "pomar", 5) ? atoi(s) : 0;
}
int pthread_create(pthread_t *t, const pthread_attr_t *attr, void *(*fn)(void *), void *arg) {
	int (*real)(pthread_t *, const pthread_attr_t *, void *(*)(void *), void *);
	*(void **)&real = dlsym(RTLD_NEXT, "pthread_create");
	if (__atomic_add_fetch(&creates, 1, __ATOMIC_SEQ_CST) == fault_at("FAULT_CREATE")) return EAGAIN;
	return real(t, attr, fn, arg);
}
int pthread_join(pthread_t t, void **result) {
	int (*real)(pthread_t, void **);
	*(void **)&real = dlsym(RTLD_NEXT, "pthread_join");
	if (__atomic_add_fetch(&joins, 1, __ATOMIC_SEQ_CST) == fault_at("FAULT_JOIN")) return EDEADLK;
	return real(t, result);
}
