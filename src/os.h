/* What the compiler needs beyond C99 and the C library: a mutex, threads, directory listing and a
   few names, which POSIX has and MSVC spells differently. util.c holds the Windows versions. */
#ifndef PMR_OS_H
#define PMR_OS_H
#include <sys/stat.h>
#ifdef _MSC_VER
#include <io.h>
#include <direct.h>
#include <stdint.h>
#define access _access
#define R_OK 4
#define X_OK 0   /* _access has no execute bit: existence is the best it can tell */
#define S_ISDIR(m) (((m) & _S_IFMT) == _S_IFDIR)
#define S_ISREG(m) (((m) & _S_IFMT) == _S_IFREG)
typedef intptr_t ssize_t;
/* a directory listing, as dirent.h has it */
typedef struct DIR DIR;
struct dirent { char d_name[260]; };
DIR *opendir(const char *path);
struct dirent *readdir(DIR *d);
int closedir(DIR *d);
/* a mutex that can be static: an SRWLOCK, one pointer, zero at rest */
typedef struct { void *p; } pmr_mutex;
#define PMR_MUTEX_INIT {0}
typedef void *pmr_thread;
#else
#include <dirent.h>
#include <pthread.h>
typedef pthread_mutex_t pmr_mutex;
#define PMR_MUTEX_INIT PTHREAD_MUTEX_INITIALIZER
typedef pthread_t pmr_thread;
#endif
void pmr_mutex_lock(pmr_mutex *m);
void pmr_mutex_unlock(pmr_mutex *m);
/* starts fn(arg) on a thread of its own: 0, or an errno value and no thread. join waits for it: 0 once it ended */
int pmr_thread_start(pmr_thread *t, void *(*fn)(void *), void *arg);
int pmr_thread_join(pmr_thread t);
/* from takes to's place, also where rename does not replace a file (Windows); 0 when it did */
int pmr_replace_file(const char *from, const char *to);
int pmr_pid(void);
int pmr_cpus(void);   /* the CPUs online (SMT threads count), at least 1 */
#endif
