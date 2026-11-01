/* Loading a program: a module's files, its imports, the prelude, and what #build reads. Used by the
   driver (main.c) and the library (api.c). */
#ifndef PMR_LOAD_H
#define PMR_LOAD_H
#include "sema.h"

/* The OS a build is for, which picks the files of a module: linux, macos, windows or wasm */
#if defined(_WIN32)
#define HOST_OS "windows"
#elif defined(__APPLE__)
#define HOST_OS "macos"
#else
#define HOST_OS "linux"
#endif

extern char std_dir[4096], vendor_dir[4096];
extern const char *files_os;      /* the OS whose files a module reads: the --target OS, or wasm, or pomar check --os */
extern int test_load;             /* pomar test: the modules being tested read their _test files */
/* what std/build.pmr's #build("key") reads: set before any module is parsed */
extern int build_release, build_wasm;
extern const char *build_arch;    /* x64 or arm64 */
extern const char **build_flags;  /* --flag names, for build::flag */
extern u32 n_build_flags;
int build_value(const char *key, const char **str);

char *read_file(const char *path, u32 *len);   /* an overlay's text, else the file's; NULL when unreadable */
char *dir_of(const char *p);
void norm_path(char *p);
const char *os_suffix(const char *name, size_t len, size_t *base_len);
int is_unix(const char *os);
int os_matches(const char *os);
int ends_with(const char *s, const char *suf);

/* Text that stands for a file, an editor's unsaved buffer: read_file returns it instead of the disk */
void load_overlay(const char *path, const char *text, u32 len);
void load_overlay_drop(const char *path);
const char *load_overlay_text(const char *path, u32 *len);   /* NULL without an overlay */

/* The library: a module that cannot be read is an error and an empty module, not an exit */
extern int load_lenient;

u32 load_module(const char *prefix, const char *exact, StrId import_path, u32 tok);   /* NONE when it cannot be read */
int load_root(const char *file);       /* the main file's module; 0, or 1 after an error */
void load_prelude(void);
void load_imports(const char *root_dir);
int load_order(void);                  /* module_init_order, and an error for an import cycle; 0 or 1 */
void load_fail(const char *fmt, ...);  /* an error with no place in a file */

#endif
