#include "../src/sema.h"
#include "../src/pomarc.h"

/* Expected snapshots own no compiler memory, so each load can reset the tables. */
typedef struct {
	const char *path;
	const char *tests[2];
	const char *flags[4];
	u32 test_count, flag_count;
} RootSnapshot;

static const char *check_root(const RootSnapshot *root) {
	if (pc_load((const u8 *)root->path, (i64)strlen(root->path)) || pc_check())
		return "load or check errors";

	if (test_decls.n != root->test_count) return "test declaration count";
	for (u32 i = 0; i < test_decls.n; i++) {
		u32 decl = test_decls.v[i];
		if (decl >= decls.n || strcmp(str_of(decls.v[decl].name), root->tests[i]))
			return "test declaration names";
	}

	if (build_flags_asked.n != root->flag_count) return "build flag count";
	for (u32 i = 0; i < build_flags_asked.n; i++)
		if (strcmp(str_of(build_flags_asked.v[i]), root->flags[i])) return "build flag names";
	return NULL;
}

i64 recheck_fixture_roots(void) {
	/* The prelude's std/mem asks for the first two flags in both roots. */
	const RootSnapshot a = {
		.path = "test/recheck_roots/a.pmr",
		.tests = {"test_scale_twice", "test_scale_zero"}, .test_count = 2,
		.flags = {"no_memreport", "memreport", "alpha"}, .flag_count = 3,
	};
	const RootSnapshot b = {
		.path = "test/recheck_roots/b.pmr",
		.tests = {"test_clamp_low"}, .test_count = 1,
		.flags = {"no_memreport", "memreport", "beta", "gamma"}, .flag_count = 4,
	};
	const RootSnapshot *roots[] = {&a, &b, &a};
	i64 failed = 0;
	for (size_t i = 0; i < sizeof roots / sizeof roots[0]; i++) {
		const char *what = check_root(roots[i]);
		if (what) {
			printf("FAIL %s in test mode: unexpected %s\n", roots[i]->path, what);
			failed++;
		}
	}
	return failed;
}
