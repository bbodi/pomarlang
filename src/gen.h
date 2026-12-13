/* The code generator's interface: the switches the driver sets from the command line, and the one
 * call that turns the checked program into objects (gen.c). */
#ifndef PMR_GEN_H
#define PMR_GEN_H
#include "common.h"

extern int gen_release;       /* --release: no pointer-store records or poisoning */
extern int gen_unchecked;     /* --unchecked: + - * wrap and u8(x) truncates */
extern int gen_arch, gen_os;  /* --target: a tyg_arch and tyg_os, -1 for the host */
extern int gen_dwarf;         /* DWARF debug info on Windows */
extern int gen_trace;         /* build with stack traces */
extern int gen_shadow;        /* ... and keep them in a shadow stack: wasm only */
extern int gen_trace_slots;   /* rt.c's SS_MAX on wasm */
extern int gen_memtrace;      /* build with the allocation recorder (--memtrace) */
extern int gen_shared;        /* --shared or --archive: hide the program's internal symbols */
extern int gen_free_modules;  /* release the codegen tables before a release link or running the program */
extern const char **gen_paths; /* per module: the path panics, traces and debug info name; NULL: mods' own */

#define GEN_MAX_FILES 64
int gen_program(const char *base, int emit_c, int threads, int one_file, StrList *objs);
extern int gen_threads;       /* the threads the last gen_program ran */

#endif
