// A pseudo-terminal with a program in it, for test/tui/drive.pmr: a pty and fork on linux and macos,
// ConPTY on windows. Every call takes the PtyHandles that pmr_pty_spawn filled in.
#ifndef _WIN32
#define _GNU_SOURCE
#define _DARWIN_C_SOURCE
#endif
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

typedef struct {
	int64_t in;     // where keys are written: the master fd, or the pipe into the pseudo console
	int64_t out;    // where the screen is read: the master fd, or the pipe out of it
	int64_t proc;   // the pid, or the process handle
	int64_t con;    // the HPCON under windows, 0 elsewhere
	int64_t done;   // the program was reaped
} PtyHandles;

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <windows.h>

// by hand and looked up at run time: older SDK and MinGW headers lack them
typedef HRESULT(WINAPI *CreatePC)(COORD, HANDLE, HANDLE, DWORD, void **);
typedef HRESULT(WINAPI *ResizePC)(void *, COORD);
typedef void(WINAPI *ClosePC)(void *);
#define ATTRIBUTE_PSEUDOCONSOLE 0x00020016

static CreatePC create_pc;
static ResizePC resize_pc;
static ClosePC close_pc;

static int load(void) {
	HMODULE k = GetModuleHandleW(L"kernel32.dll");
	create_pc = (CreatePC)(void (*)(void))GetProcAddress(k, "CreatePseudoConsole");
	resize_pc = (ResizePC)(void (*)(void))GetProcAddress(k, "ResizePseudoConsole");
	close_pc = (ClosePC)(void (*)(void))GetProcAddress(k, "ClosePseudoConsole");
	return create_pc && resize_pc && close_pc;
}

static WCHAR *wide(const char *s) {
	int n = MultiByteToWideChar(CP_UTF8, 0, s, -1, NULL, 0);
	WCHAR *w = malloc(sizeof(WCHAR) * (size_t)n);
	MultiByteToWideChar(CP_UTF8, 0, s, -1, w, n);
	return w;
}

// argv as one command line, each word quoted when it has a space; the test's words have no quotes
static WCHAR *command_line(char *const argv[]) {
	size_t n = 1;
	for (int i = 0; argv[i]; i++) n += strlen(argv[i]) + 3;
	char *line = malloc(n), *p = line;
	for (int i = 0; argv[i]; i++) {
		int q = strchr(argv[i], ' ') != NULL;
		if (i) *p++ = ' ';
		if (q) *p++ = '"';
		size_t k = strlen(argv[i]);
		memcpy(p, argv[i], k);
		p += k;
		if (q) *p++ = '"';
	}
	*p = 0;
	WCHAR *w = wide(line);
	free(line);
	return w;
}

int64_t pmr_pty_spawn(char *const argv[], int64_t w, int64_t h, PtyHandles *p) {
	memset(p, 0, sizeof *p);
	if (!load()) return ERROR_PROC_NOT_FOUND;
	// the child reads the environment of this process: no other spawns here, so set it once
	SetEnvironmentVariableW(L"TERM", L"xterm-256color");
	SetEnvironmentVariableW(L"COLORTERM", L"truecolor");
	HANDLE in_r, in_w, out_r, out_w;
	if (!CreatePipe(&in_r, &in_w, NULL, 0)) return GetLastError();
	if (!CreatePipe(&out_r, &out_w, NULL, 0)) {
		DWORD e = GetLastError();
		CloseHandle(in_r); CloseHandle(in_w);
		return e;
	}
	void *con = NULL;
	COORD size = {(SHORT)w, (SHORT)h};
	HRESULT hr = create_pc(size, in_r, out_w, 0, &con);
	// the pseudo console holds its own copies
	CloseHandle(in_r);
	CloseHandle(out_w);
	if (FAILED(hr)) { CloseHandle(in_w); CloseHandle(out_r); return (int64_t)hr; }

	STARTUPINFOEXW si;
	memset(&si, 0, sizeof si);
	si.StartupInfo.cb = sizeof si;
	// null std handles: the child takes the pseudo console's, not this program's (a pipe under ssh or a script)
	si.StartupInfo.dwFlags = STARTF_USESTDHANDLES;
	SIZE_T bytes = 0;
	InitializeProcThreadAttributeList(NULL, 1, 0, &bytes);
	si.lpAttributeList = malloc(bytes);
	PROCESS_INFORMATION pi;
	memset(&pi, 0, sizeof pi);
	// the path as given: no search, no .exe added
	WCHAR *app = wide(argv[0]), *line = command_line(argv);
	DWORD failed = 0;
	if (!InitializeProcThreadAttributeList(si.lpAttributeList, 1, 0, &bytes)
	    || !UpdateProcThreadAttribute(si.lpAttributeList, 0, ATTRIBUTE_PSEUDOCONSOLE, con, sizeof con, NULL, NULL)
	    || !CreateProcessW(app, line, NULL, NULL, FALSE, EXTENDED_STARTUPINFO_PRESENT, NULL, NULL, &si.StartupInfo, &pi))
		failed = GetLastError();
	DeleteProcThreadAttributeList(si.lpAttributeList);
	free(si.lpAttributeList);
	free(app);
	free(line);
	if (failed) {
		close_pc(con);
		CloseHandle(in_w);
		CloseHandle(out_r);
		return failed;
	}
	CloseHandle(pi.hThread);
	p->in = (int64_t)(intptr_t)in_w;
	p->out = (int64_t)(intptr_t)out_r;
	p->proc = (int64_t)(intptr_t)pi.hProcess;
	p->con = (int64_t)(intptr_t)con;
	return 0;
}

int64_t pmr_pty_write(PtyHandles *p, const uint8_t *b, int64_t n) {
	while (n > 0) {
		DWORD w = 0;
		if (!WriteFile((HANDLE)(intptr_t)p->in, b, (DWORD)n, &w, NULL)) return -1;
		b += w; n -= w;
	}
	return 0;
}

// Anonymous pipes cannot be waited on with a timeout: peek, and sleep a millisecond while empty.
int64_t pmr_pty_read(PtyHandles *p, uint8_t *buf, int64_t cap, int64_t ms) {
	HANDLE h = (HANDLE)(intptr_t)p->out;
	ULONGLONG end = GetTickCount64() + (ULONGLONG)ms;
	for (;;) {
		DWORD avail = 0;
		if (!PeekNamedPipe(h, NULL, 0, NULL, &avail, NULL)) return -1;
		if (avail > 0) {
			DWORD got = 0;
			if (!ReadFile(h, buf, avail < (DWORD)cap ? avail : (DWORD)cap, &got, NULL)) return -1;
			return got;
		}
		if (GetTickCount64() >= end) return 0;
		Sleep(1);
	}
}

void pmr_pty_resize(PtyHandles *p, int64_t w, int64_t h) {
	COORD size = {(SHORT)w, (SHORT)h};
	resize_pc((void *)(intptr_t)p->con, size);
}

int64_t pmr_pty_poll(PtyHandles *p, int64_t *code) {
	if (WaitForSingleObject((HANDLE)(intptr_t)p->proc, 0) != WAIT_OBJECT_0) return 0;
	DWORD c = 0;
	GetExitCodeProcess((HANDLE)(intptr_t)p->proc, &c);
	*code = (int32_t)c;
	p->done = 1;
	return 1;
}

static DWORD WINAPI drain(LPVOID h) {
	char b[4096];
	DWORD got;
	while (ReadFile((HANDLE)h, b, sizeof b, &got, NULL)) {}
	return 0;
}

void pmr_pty_close(PtyHandles *p) {
	HANDLE proc = (HANDLE)(intptr_t)p->proc;
	if (!p->done) { TerminateProcess(proc, 1); WaitForSingleObject(proc, 5000); }
	CloseHandle(proc);
	CloseHandle((HANDLE)(intptr_t)p->in);
	// ClosePseudoConsole waits for the console to write its last; before Windows 11 24H2 that needs a reader
	HANDLE t = CreateThread(NULL, 0, drain, (LPVOID)(intptr_t)p->out, 0, NULL);
	close_pc((void *)(intptr_t)p->con);
	if (t) { WaitForSingleObject(t, 5000); CloseHandle(t); }
	CloseHandle((HANDLE)(intptr_t)p->out);
}

#else
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <sys/ioctl.h>
#include <sys/wait.h>
#include <termios.h>
#include <unistd.h>

extern char **environ;

// ptsname is not thread-safe, and a fork must not take another thread's half-made pty along
static pthread_mutex_t spawn_lock = PTHREAD_MUTEX_INITIALIZER;

static const char *const OWN_ENV[] = {"TERM=xterm-256color", "COLORTERM=truecolor"};

// this environment with TERM and COLORTERM set as a terminal like xterm's would
static char **child_env(void) {
	size_t n = 0;
	while (environ[n]) n++;
	char **e = malloc(sizeof(char *) * (n + 3));
	size_t k = 0;
	for (size_t i = 0; i < n; i++) {
		if (strncmp(environ[i], "TERM=", 5) == 0 || strncmp(environ[i], "COLORTERM=", 10) == 0) continue;
		e[k++] = environ[i];
	}
	e[k++] = (char *)OWN_ENV[0];
	e[k++] = (char *)OWN_ENV[1];
	e[k] = NULL;
	return e;
}

int64_t pmr_pty_spawn(char *const argv[], int64_t w, int64_t h, PtyHandles *p) {
	memset(p, 0, sizeof *p);
	char **env = child_env();
	pthread_mutex_lock(&spawn_lock);
	int failed = 0, m = -1, s = -1;
	char name[256];
	m = posix_openpt(O_RDWR | O_NOCTTY);
	if (m < 0 || fcntl(m, F_SETFD, FD_CLOEXEC) != 0 || grantpt(m) != 0 || unlockpt(m) != 0) failed = errno;
	if (!failed) {
		const char *n = ptsname(m);
		if (!n || strlen(n) >= sizeof name) failed = ENAMETOOLONG;
		else strcpy(name, n);
	}
	// the slave stays open here until the child has it: a master without one reads EIO on linux
	if (!failed && (s = open(name, O_RDWR | O_NOCTTY | O_CLOEXEC)) < 0) failed = errno;
	if (!failed) {
		struct winsize ws = {(unsigned short)h, (unsigned short)w, 0, 0};
		ioctl(m, TIOCSWINSZ, &ws);
	}
	pid_t pid = -1;
	if (!failed && (pid = fork()) < 0) failed = errno;
	if (pid == 0) {
		// async-signal-safe calls only: other threads may hold locks
		sigset_t none;
		sigemptyset(&none);
		sigprocmask(SIG_SETMASK, &none, NULL);
		signal(SIGPIPE, SIG_DFL);
		setsid();
		int t = open(name, O_RDWR);
		if (t < 0) _exit(127);
#ifdef TIOCSCTTY
		ioctl(t, TIOCSCTTY, 0);
#endif
		dup2(t, 0); dup2(t, 1); dup2(t, 2);
		if (t > 2) close(t);
		execve(argv[0], argv, env);
		_exit(127);
	}
	if (s >= 0) close(s);
	if (failed && m >= 0) close(m);
	pthread_mutex_unlock(&spawn_lock);
	free(env);
	if (failed) return failed;
	p->in = p->out = m;
	p->proc = pid;
	return 0;
}

int64_t pmr_pty_write(PtyHandles *p, const uint8_t *b, int64_t n) {
	while (n > 0) {
		ssize_t w = write((int)p->in, b, (size_t)n);
		if (w < 0) { if (errno == EINTR) continue; return -1; }
		b += w; n -= w;
	}
	return 0;
}

// Up to cap bytes of the screen. 0: nothing within ms. -1: the terminal is gone (the program ended).
int64_t pmr_pty_read(PtyHandles *p, uint8_t *buf, int64_t cap, int64_t ms) {
	struct pollfd f = {.fd = (int)p->out, .events = POLLIN};
	int r = poll(&f, 1, (int)ms);
	if (r < 0) return errno == EINTR ? 0 : -1;
	if (r == 0) return 0;
	ssize_t n = read((int)p->out, buf, (size_t)cap);
	if (n < 0) return errno == EINTR || errno == EAGAIN ? 0 : -1;
	if (n == 0) return -1;
	return n;
}

// the new size, and SIGWINCH as a terminal sends it
void pmr_pty_resize(PtyHandles *p, int64_t w, int64_t h) {
	struct winsize ws = {(unsigned short)h, (unsigned short)w, 0, 0};
	ioctl((int)p->in, TIOCSWINSZ, &ws);
	kill((pid_t)p->proc, SIGWINCH);
}

// 1 and the exit code once the program has ended (minus the signal that ended it), else 0
int64_t pmr_pty_poll(PtyHandles *p, int64_t *code) {
	int st = 0;
	pid_t r = waitpid((pid_t)p->proc, &st, WNOHANG);
	if (r != (pid_t)p->proc) return 0;
	*code = WIFEXITED(st) ? WEXITSTATUS(st) : -WTERMSIG(st);
	p->done = 1;
	return 1;
}

void pmr_pty_close(PtyHandles *p) {
	if (!p->done) {
		kill((pid_t)p->proc, SIGKILL);
		int st;
		while (waitpid((pid_t)p->proc, &st, 0) < 0 && errno == EINTR) {}
	}
	close((int)p->in);
}
#endif
