/* The library on broken code: each file named on the command line, cut short at many byte offsets and
   with a few bytes taken out there, loads as an unsaved buffer and checks, in one process, and must
   not crash. A crash's last line on stderr names the file and the cut.
   usage: fuzz STD_DIR CUTS FILE... */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
typedef int64_t i64;
void pc_set_std_dir(const char *p, i64 n);
void pc_overlay(const char *path, i64 pn, const char *text, i64 tn);
void pc_overlay_drop(const char *path, i64 pn);
i64 pc_load(const char *root, i64 n);
i64 pc_check(void);
i64 pc_node_at(i64 f, i64 off);
i64 pc_decl_at(i64 f, i64 off);
i64 pc_scope(i64 f, i64 off);
i64 pc_file_find(const char *p, i64 n);
i64 pc_file_count(void);
i64 pc_outline(const char *src, i64 n);
i64 pc_tokens(i64 f);

int main(int argc, char **argv) {
	pc_set_std_dir(argv[1], (i64)strlen(argv[1]));
	int cuts = atoi(argv[2]);
	long runs = 0;
	for (int a = 3; a < argc; a++) {
		FILE *f = fopen(argv[a], "rb");
		if (!f) continue;
		fseek(f, 0, SEEK_END); long n = ftell(f); fseek(f, 0, SEEK_SET);
		char *src = malloc((size_t)n + 1);
		if (fread(src, 1, (size_t)n, f) != (size_t)n) { fclose(f); continue; }
		fclose(f);
		i64 pl = (i64)strlen(argv[a]);
		char *buf = malloc((size_t)n + 1);
		for (int k = 1; k <= 2 * cuts; k++) {
			long cut = n * ((k + 1) / 2) / cuts, len = cut;
			if (k % 2 == 0) {   /* the rest of the file stays, without 1 to 23 bytes at the cut */
				long gap = 1 + (k * 7) % 23;
				if (cut + gap > n) gap = n - cut;
				memcpy(buf, src, (size_t)cut); memcpy(buf + cut, src + cut + gap, (size_t)(n - cut - gap));
				len = n - gap;
				fprintf(stderr, "%s without bytes %ld..%ld\n", argv[a], cut, cut + gap);
			} else { memcpy(buf, src, (size_t)cut); fprintf(stderr, "%s cut at byte %ld\n", argv[a], cut); }
			pc_overlay(argv[a], pl, buf, len);
			i64 e1 = pc_load(argv[a], pl);
			i64 e2 = pc_check();
			if (getenv("FUZZ_VERBOSE")) fprintf(stderr, "  %ld load errors, %ld after check, %ld files\n", (long)e1, (long)e2, (long)pc_file_count());
			/* and the queries, around the cut */
			i64 fi = pc_file_find(argv[a], pl);
			for (long o = cut - 40; o <= cut; o += 7) if (o >= 0) { pc_node_at(fi, o); pc_decl_at(fi, o); pc_scope(fi, o); }
			/* the text parsed on the side, then the same queries on the program, which must be as it was */
			pc_outline(buf, len);
			pc_tokens(fi);
			for (long o = cut - 40; o <= cut; o += 7) if (o >= 0) { pc_node_at(fi, o); pc_decl_at(fi, o); pc_scope(fi, o); }
			runs++;
		}
		pc_overlay_drop(argv[a], pl);
		free(src); free(buf);
	}
	printf("%ld runs\n", runs);
	return 0;
}
