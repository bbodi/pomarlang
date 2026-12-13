// std/process on linux and macos: starting a program without allocating in this process.
// posix_spawn's file actions grow a malloc'd list, so std/process uses vfork and execve here instead.
// The child shares this process's memory until execve, so it only calls async-signal-safe functions
// and reports a failure through a variable both sides see.
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdint.h>
#include <sys/wait.h>
#include <unistd.h>

#define FD_INHERIT (-1)
#define FD_NULL    (-2)
#define FD_STDOUT  (-3)

/* Starts path (a full path, or one with a slash) with argv and envp.
   fds[i] says what the child's fd i is: an fd to dup2, FD_INHERIT, FD_NULL or FD_STDOUT (stderr only).
   dir, when not null, is the child's folder. group makes the child lead a process group of its own.
   Gives 0 and the pid, or an errno. */
int64_t pmr_spawn(const char *path, char *const argv[], char *const envp[], const int64_t fds[3],
                  const char *dir, int64_t group, int64_t *pid) {
	volatile int failed = 0;
	pid_t p = vfork();
	if (p < 0) return errno;
	if (p == 0) {
		// before execve, so the group is there when pmr_spawn returns
		if (group && setpgid(0, 0) != 0) { failed = errno; _exit(127); }
		for (int i = 0; i < 3; i++) {
			int r = 0;
			if (fds[i] >= 0) r = dup2((int)fds[i], i);
			else if (fds[i] == FD_NULL) {
				int n = open("/dev/null", O_RDWR);
				if (n < 0) r = -1;
				else if (n != i) { r = dup2(n, i); close(n); }
			} else if (fds[i] == FD_STDOUT) r = dup2(1, i);
			if (r < 0) { failed = errno; _exit(127); }
		}
		if (dir && chdir(dir) != 0) { failed = errno; _exit(127); }
		// the child starts with SIGPIPE at its default, whatever this program did with it
		signal(SIGPIPE, SIG_DFL);
		execve(path, argv, envp);
		failed = errno;
		_exit(127);
	}
	if (failed != 0) {
		int status;
		while (waitpid(p, &status, 0) < 0 && errno == EINTR) {}
		return failed;
	}
	*pid = p;
	return 0;
}

/* Waits until fd a or b (-1: none) can be read or has hung up. Gives bit 1 for a, bit 2 for b,
   or a negative errno. */
int64_t pmr_poll2(int64_t a, int64_t b) {
	struct pollfd p[2] = {{(int)a, POLLIN, 0}, {(int)b, POLLIN, 0}};
	for (;;) {
		int r = poll(p, 2, -1);
		if (r < 0 && errno == EINTR) continue;
		if (r < 0) return -errno;
		int64_t ready = 0;
		if (a >= 0 && p[0].revents) ready |= 1;
		if (b >= 0 && p[1].revents) ready |= 2;
		return ready;
	}
}
