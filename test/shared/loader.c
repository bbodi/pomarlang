/* loads the library named first and calls its pomar_main with the rest of the arguments.
   The library must leave the process's SIGSEGV handler and alternate signal stack as it found them. */
#define _GNU_SOURCE
#include <dlfcn.h>
#include <signal.h>
#include <stdio.h>
static int same_action(const struct sigaction *a, const struct sigaction *b) {
	return a->sa_sigaction == b->sa_sigaction && a->sa_handler == b->sa_handler && a->sa_flags == b->sa_flags;
}
static int same_stack(const stack_t *a, const stack_t *b) {
	return a->ss_sp == b->ss_sp && a->ss_size == b->ss_size && a->ss_flags == b->ss_flags;
}
int main(int argc, char **argv) {
	struct sigaction segv_before, segv_after;
	stack_t stack_before, stack_after;
	sigaction(SIGSEGV, NULL, &segv_before);
	sigaltstack(NULL, &stack_before);
	void *lib = dlopen(argv[1], RTLD_NOW);
	if (!lib) { printf("dlopen: %s\n", dlerror()); return 1; }
	int (*pomar_main)(int, char **) = (int (*)(int, char **))dlsym(lib, "pomar_main");
	if (!pomar_main) { printf("no pomar_main\n"); return 1; }
	int result = pomar_main(argc - 1, argv + 1);
	sigaction(SIGSEGV, NULL, &segv_after);
	sigaltstack(NULL, &stack_after);
	if (!same_action(&segv_before, &segv_after)) { printf("loader: the library changed the SIGSEGV handler\n"); return 1; }
	if (!same_stack(&stack_before, &stack_after)) { printf("loader: the library changed the alternate signal stack\n"); return 1; }
	printf("loader: pomar_main returned %d\n", result);
	return 0;
}
