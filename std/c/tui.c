// std/tui's terminal: raw mode, size, input bytes with a timeout, output, and memory that outlives arenas.
// The same escape sequences come in and go out on every OS; on windows the console is switched to VT mode.
// pmr_tui_open returns 0, or -1 with the reason in pmr_tui_error. Exit, panics included, restores the terminal.
#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#else
#define _GNU_SOURCE
#include <errno.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <sys/ioctl.h>
#include <termios.h>
#include <unistd.h>
#endif
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

static const char *last_error = "";
static int active = 0;
static int mouse_on = 0;

const char *pmr_tui_error(void) { return last_error; }

// the alternate screen, no cursor, bracketed paste, kitty keyboard flags 0 pushed: legacy keys whatever was set
static const char ENTER[] = "\x1b[?1049h\x1b[?25l\x1b[?2004h\x1b[>0u\x1b[2J";
static const char MOUSE_ON[] = "\x1b[?1000h\x1b[?1002h\x1b[?1006h";
static const char MOUSE_OFF[] = "\x1b[?1006l\x1b[?1002l\x1b[?1000l";
static const char LEAVE[] = "\x1b[0m\x1b[<u\x1b[?2004l\x1b[?25h\x1b[?1049l";

void *pmr_tui_alloc(int64_t n) { return calloc(1, (size_t)n); }
void pmr_tui_free(void *p) { free(p); }

#ifdef _WIN32
static HANDLE hin, hout;
static DWORD in_mode, out_mode;
static UINT out_cp;
static WCHAR high;   // the first half of a surrogate pair, from the record before

int64_t pmr_tui_write(const uint8_t *p, int64_t n) {
	while (n > 0) {
		DWORD w = 0;
		if (!WriteFile(hout, p, (DWORD)n, &w, NULL)) return -1;
		p += w; n -= w;
	}
	return 0;
}

static void restore(void) {
	if (!active) return;
	active = 0;
	if (mouse_on) pmr_tui_write((const uint8_t *)MOUSE_OFF, sizeof MOUSE_OFF - 1);
	pmr_tui_write((const uint8_t *)LEAVE, sizeof LEAVE - 1);
	SetConsoleMode(hin, in_mode);
	SetConsoleMode(hout, out_mode);
	SetConsoleOutputCP(out_cp);
}

int64_t pmr_tui_open(int64_t mouse) {
	static int hooked = 0;
	hin = GetStdHandle(STD_INPUT_HANDLE);
	hout = GetStdHandle(STD_OUTPUT_HANDLE);
	if (!GetConsoleMode(hin, &in_mode) || !GetConsoleMode(hout, &out_mode)) { last_error = "not a console"; return -1; }
	if (!SetConsoleMode(hout, out_mode | ENABLE_PROCESSED_OUTPUT | ENABLE_VIRTUAL_TERMINAL_PROCESSING | DISABLE_NEWLINE_AUTO_RETURN)) {
		last_error = "the console has no VT mode (Windows 10 or later)"; return -1;
	}
	// no line input, no echo, no ctrl+c signal, no quick edit: keys arrive as VT sequences
	SetConsoleMode(hin, ENABLE_VIRTUAL_TERMINAL_INPUT | ENABLE_WINDOW_INPUT | ENABLE_EXTENDED_FLAGS);
	out_cp = GetConsoleOutputCP();
	SetConsoleOutputCP(CP_UTF8);
	if (!hooked) { atexit(restore); hooked = 1; }
	active = 1;
	mouse_on = mouse != 0;
	pmr_tui_write((const uint8_t *)ENTER, sizeof ENTER - 1);
	if (mouse_on) pmr_tui_write((const uint8_t *)MOUSE_ON, sizeof MOUSE_ON - 1);
	return 0;
}

void pmr_tui_close(void) { restore(); }

void pmr_tui_size(int64_t *w, int64_t *h) {
	CONSOLE_SCREEN_BUFFER_INFO b;
	if (!GetConsoleScreenBufferInfo(hout, &b)) { *w = 80; *h = 24; return; }
	*w = b.srWindow.Right - b.srWindow.Left + 1;
	*h = b.srWindow.Bottom - b.srWindow.Top + 1;
}

static int put_utf8(uint8_t *b, uint32_t c) {
	if (c < 0x80) { b[0] = (uint8_t)c; return 1; }
	if (c < 0x800) { b[0] = 0xC0 | (c >> 6); b[1] = 0x80 | (c & 63); return 2; }
	if (c < 0x10000) { b[0] = 0xE0 | (c >> 12); b[1] = 0x80 | ((c >> 6) & 63); b[2] = 0x80 | (c & 63); return 3; }
	b[0] = 0xF0 | (c >> 18); b[1] = 0x80 | ((c >> 12) & 63); b[2] = 0x80 | ((c >> 6) & 63); b[3] = 0x80 | (c & 63);
	return 4;
}

// The bytes of key presses, as UTF-8. 0: nothing in time, or only other records (a resize: the caller looks).
int64_t pmr_tui_read(uint8_t *buf, int64_t cap, int64_t ms) {
	if (WaitForSingleObject(hin, ms < 0 ? INFINITE : (DWORD)ms) != WAIT_OBJECT_0) return 0;
	INPUT_RECORD rs[64];
	DWORD n = 0;
	int64_t max = cap / 4 < 64 ? cap / 4 : 64, got = 0;
	if (!ReadConsoleInputW(hin, rs, (DWORD)max, &n)) return -1;
	for (DWORD i = 0; i < n; i++) {
		if (rs[i].EventType != KEY_EVENT || !rs[i].Event.KeyEvent.bKeyDown) continue;
		WCHAR c = rs[i].Event.KeyEvent.uChar.UnicodeChar;
		if (c == 0) continue;
		if (c >= 0xD800 && c < 0xDC00) { high = c; continue; }
		uint32_t cp = c;
		if (c >= 0xDC00 && c < 0xE000) { if (!high) continue; cp = 0x10000 + ((uint32_t)(high - 0xD800) << 10) + (c - 0xDC00); high = 0; }
		for (WORD r = 0; r < rs[i].Event.KeyEvent.wRepeatCount && got + 4 <= cap; r++) got += put_utf8(buf + got, cp);
	}
	return got;
}

#else
static struct termios saved;
static int saved_err = -1;   // the real stderr, while fd 2 is the held file
static FILE *held;            // what was written to stderr while the UI was up
static volatile sig_atomic_t resized;

int64_t pmr_tui_write(const uint8_t *p, int64_t n) {
	while (n > 0) {
		ssize_t w = write(1, p, (size_t)n);
		if (w < 0) { if (errno == EINTR) continue; return -1; }
		p += w; n -= w;
	}
	return 0;
}

static void restore(void) {
	if (!active) return;
	active = 0;
	if (mouse_on) pmr_tui_write((const uint8_t *)MOUSE_OFF, sizeof MOUSE_OFF - 1);
	pmr_tui_write((const uint8_t *)LEAVE, sizeof LEAVE - 1);
	tcsetattr(0, TCSAFLUSH, &saved);
	signal(SIGWINCH, SIG_DFL);
	if (saved_err >= 0) {
		// what went to stderr meanwhile, a panic among it, shows now on the normal screen
		fflush(stderr);
		dup2(saved_err, 2);
		close(saved_err);
		saved_err = -1;
		char b[4096];
		size_t n;
		rewind(held);
		while ((n = fread(b, 1, sizeof b, held)) > 0) { if (write(2, b, n) < 0) break; }
		fclose(held);
		held = NULL;
	}
}

static void on_winch(int sig) { (void)sig; resized = 1; }

int64_t pmr_tui_open(int64_t mouse) {
	static int hooked = 0;
	if (!isatty(0) || !isatty(1)) { last_error = "stdin and stdout must be a terminal"; return -1; }
	if (tcgetattr(0, &saved) != 0) { last_error = "cannot read the terminal's mode"; return -1; }
	struct termios raw = saved;
	raw.c_iflag &= ~(tcflag_t)(IGNBRK | BRKINT | PARMRK | ISTRIP | INLCR | IGNCR | ICRNL | IXON);
	raw.c_oflag &= ~(tcflag_t)OPOST;
	raw.c_lflag &= ~(tcflag_t)(ECHO | ECHONL | ICANON | ISIG | IEXTEN);
	raw.c_cflag &= ~(tcflag_t)(CSIZE | PARENB);
	raw.c_cflag |= CS8;
	raw.c_cc[VMIN] = 1;
	raw.c_cc[VTIME] = 0;
	if (tcsetattr(0, TCSAFLUSH, &raw) != 0) { last_error = "cannot set the terminal to raw mode"; return -1; }
	if (!hooked) { atexit(restore); hooked = 1; }
	active = 1;
	// no SA_RESTART: a resize wakes the poll in pmr_tui_read
	struct sigaction sa;
	memset(&sa, 0, sizeof sa);
	sa.sa_handler = on_winch;
	sigemptyset(&sa.sa_mask);
	sigaction(SIGWINCH, &sa, NULL);
	if (isatty(2) && (held = tmpfile()) != NULL) {
		fflush(stderr);
		saved_err = dup(2);
		dup2(fileno(held), 2);
	}
	mouse_on = mouse != 0;
	pmr_tui_write((const uint8_t *)ENTER, sizeof ENTER - 1);
	if (mouse_on) pmr_tui_write((const uint8_t *)MOUSE_ON, sizeof MOUSE_ON - 1);
	return 0;
}

void pmr_tui_close(void) { restore(); }

void pmr_tui_size(int64_t *w, int64_t *h) {
	struct winsize ws;
	if (ioctl(1, TIOCGWINSZ, &ws) != 0 || ws.ws_col == 0) { *w = 80; *h = 24; return; }
	*w = ws.ws_col;
	*h = ws.ws_row;
}

// Up to cap bytes of input. 0: nothing within ms (-1 waits for ever), or a resize came first. -1: input is gone.
int64_t pmr_tui_read(uint8_t *buf, int64_t cap, int64_t ms) {
	if (resized) { resized = 0; return 0; }
	struct pollfd p = { .fd = 0, .events = POLLIN };
	int r = poll(&p, 1, ms < 0 ? -1 : (int)ms);
	if (r < 0) return errno == EINTR ? 0 : -1;
	if (r == 0) return 0;
	ssize_t n = read(0, buf, (size_t)cap);
	if (n < 0) return errno == EINTR || errno == EAGAIN ? 0 : -1;
	if (n == 0) return -1;
	return n;
}
#endif
