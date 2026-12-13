// std/tui's terminal: raw mode, size, input bytes with a timeout, output, and memory that outlives arenas.
// The same escape sequences come in and go out on every OS; on windows the console is switched to VT mode.
// pmr_tui_open returns 0, or -1 with the reason in pmr_tui_error. Exit, panics included, restores the terminal.
#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#else
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stdio.h>
#include <sys/ioctl.h>
#include <termios.h>
#include <unistd.h>
#endif
#include <signal.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

static const char *last_error = "";
static volatile sig_atomic_t active = 0;

const char *pmr_tui_error(void) { return last_error; }

// pmr_tui_open's flags; std/tui's terminal.pmr has the same numbers
enum { OPEN_MOUSE = 1, OPEN_HOVER = 2, OPEN_FOCUS = 4, OPEN_KITTY = 8, OPEN_INLINE = 16, OPEN_HELD = 32 };

// the bytes that take the terminal over and give it back, made by open for its flags; the signal path writes leave
// as it is, so it is built ahead
static char enter[256], leave[256];
static size_t enter_n, leave_n;
// Changed while the terminal is active. The fatal handler only reads these bits.
static volatile sig_atomic_t touched = 0;
enum { TOUCHED_CURSOR_SHAPE = 1, TOUCHED_TITLE = 2 };
// an inline UI: how many of its rows are below the cursor, to step over before giving the terminal back; -1 none
static volatile sig_atomic_t rows_below = -1;

static void add(char *buf, size_t *n, const char *s) {
	size_t k = strlen(s);
	memcpy(buf + *n, s, k);
	*n += k;
}

// The alternate screen (not inline), no cursor, bracketed paste, and kitty keyboard flags pushed: 27 for held keys
// (disambiguate, press/repeat/release, every key as a sequence, its text), 1 (disambiguate) for kitty keys, else 0,
// so keys come as legacy whatever was set. Held keys also turn on focus reports, as losing the window drops every
// key. Leave turns off the same, in reverse.
static void build(int64_t flags) {
	int inline_ui = (flags & OPEN_INLINE) != 0;
	enter_n = leave_n = 0;
	if (!inline_ui) add(enter, &enter_n, "\x1b[?1049h");
	add(enter, &enter_n, "\x1b[?25l\x1b[?2004h");
	add(enter, &enter_n, (flags & OPEN_HELD) ? "\x1b[>27u" : (flags & OPEN_KITTY) ? "\x1b[>1u" : "\x1b[>0u");
	if (!inline_ui) add(enter, &enter_n, "\x1b[2J");
	// hover: every move (1003), not only drags (1002)
	if (flags & OPEN_MOUSE) {
		int hover = (flags & OPEN_HOVER) != 0;
		add(enter, &enter_n, hover ? "\x1b[?1000h\x1b[?1003h\x1b[?1006h" : "\x1b[?1000h\x1b[?1002h\x1b[?1006h");
		add(leave, &leave_n, hover ? "\x1b[?1006l\x1b[?1003l\x1b[?1000l" : "\x1b[?1006l\x1b[?1002l\x1b[?1000l");
	}
	if (flags & (OPEN_FOCUS | OPEN_HELD)) {
		add(enter, &enter_n, "\x1b[?1004h");
		add(leave, &leave_n, "\x1b[?1004l");
	}
	add(leave, &leave_n, "\x1b[0m\x1b[<u\x1b[?2004l\x1b[?25h");
	if (!inline_ui) add(leave, &leave_n, "\x1b[?1049l");
	rows_below = inline_ui ? 0 : -1;
	touched = 0;
}

void pmr_tui_touched(int64_t what) { touched |= (sig_atomic_t)what; }

void pmr_tui_rows_below(int64_t n) { rows_below = n > SIG_ATOMIC_MAX ? SIG_ATOMIC_MAX : (sig_atomic_t)n; }

// Down past an inline UI and onto a new line, so the shell's prompt comes below it. Async-signal-safe.
static int park(char *buf) {
	if (rows_below < 0) return 0;
	int n = 0;
	if (rows_below > 0) {
		char digits[20];
		int k = 0;
		for (int64_t v = rows_below; v > 0; v /= 10) digits[k++] = (char)('0' + v % 10);
		buf[n++] = '\x1b'; buf[n++] = '[';
		while (k > 0) buf[n++] = digits[--k];
		buf[n++] = 'B';
	}
	buf[n++] = '\r'; buf[n++] = '\n';
	return n;
}

int64_t pmr_tui_write(const uint8_t *p, int64_t n);

// The Unix signal path uses the same writes as a normal close. The mode sequences stay fixed while active.
static void leave_screen(void) {
	static const uint8_t reset_shape[] = "\x1b[0 q", pop_title[] = "\x1b[23;2t";
	char b[32];
	int n = park(b);
	pmr_tui_write((const uint8_t *)b, n);
	pmr_tui_write((const uint8_t *)leave, (int64_t)leave_n);
	if (touched & TOUCHED_CURSOR_SHAPE) pmr_tui_write(reset_shape, sizeof reset_shape - 1);
	if (touched & TOUCHED_TITLE) pmr_tui_write(pop_title, sizeof pop_title - 1);
}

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
	leave_screen();
	SetConsoleMode(hin, in_mode);
	SetConsoleMode(hout, out_mode);
	SetConsoleOutputCP(out_cp);
}

int64_t pmr_tui_open(int64_t flags) {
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
	build(flags);
	active = 1;
	pmr_tui_write((const uint8_t *)enter, (int64_t)enter_n);
	return 0;
}

void pmr_tui_close(void) { restore(); }

void pmr_tui_size(int64_t *w, int64_t *h) {
	CONSOLE_SCREEN_BUFFER_INFO b;
	if (!GetConsoleScreenBufferInfo(hout, &b)) { *w = 80; *h = 24; return; }
	*w = b.srWindow.Right - b.srWindow.Left + 1;
	*h = b.srWindow.Bottom - b.srWindow.Top + 1;
}

// The console tells no pixel size: 0 by 0, and the caller asks the terminal with CSI 16 t.
void pmr_tui_pixel_size(int64_t *pw, int64_t *ph) { *pw = 0; *ph = 0; }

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
// SIGWINCH writes a byte here and pmr_tui_read polls it beside stdin, so a resize between two polls is not lost
static int wake[2] = { -1, -1 };
// signals that end the program without atexit: the terminal is given back before they do
static const int FATAL[] = { SIGTERM, SIGHUP, SIGINT, SIGQUIT };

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
	leave_screen();
	tcsetattr(0, TCSAFLUSH, &saved);
	signal(SIGWINCH, SIG_DFL);
	for (size_t i = 0; i < sizeof FATAL / sizeof FATAL[0]; i++) signal(FATAL[i], SIG_DFL);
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

static void on_winch(int sig) {
	(void)sig;
	int saved_errno = errno;
	if (write(wake[1], "w", 1) < 0) {}   // a full pipe already holds a wake-up
	errno = saved_errno;
}

// Only async-signal-safe calls: the terminal back as it was, stderr back, then the signal's own default action.
static void on_fatal(int sig) {
	if (active) {
		active = 0;
		leave_screen();
		tcsetattr(0, TCSAFLUSH, &saved);
		if (saved_err >= 0) dup2(saved_err, 2);
	}
	signal(sig, SIG_DFL);
	raise(sig);
}

static void watch(int sig, void (*handler)(int)) {
	struct sigaction sa;
	memset(&sa, 0, sizeof sa);
	sa.sa_handler = handler;
	sigemptyset(&sa.sa_mask);
	sigaction(sig, &sa, NULL);
}

int64_t pmr_tui_open(int64_t flags) {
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
	if (wake[0] < 0 && pipe(wake) == 0) {
		for (int i = 0; i < 2; i++) {
			fcntl(wake[i], F_SETFL, fcntl(wake[i], F_GETFL) | O_NONBLOCK);
			fcntl(wake[i], F_SETFD, FD_CLOEXEC);
		}
	}
	build(flags);
	active = 1;
	watch(SIGWINCH, on_winch);
	for (size_t i = 0; i < sizeof FATAL / sizeof FATAL[0]; i++) {
		// a signal the program chose to ignore stays ignored
		struct sigaction old;
		if (sigaction(FATAL[i], NULL, &old) == 0 && old.sa_handler == SIG_DFL) watch(FATAL[i], on_fatal);
	}
	if (isatty(2) && (held = tmpfile()) != NULL) {
		fflush(stderr);
		saved_err = dup(2);
		dup2(fileno(held), 2);
	}
	pmr_tui_write((const uint8_t *)enter, (int64_t)enter_n);
	return 0;
}

void pmr_tui_close(void) { restore(); }

void pmr_tui_size(int64_t *w, int64_t *h) {
	struct winsize ws;
	if (ioctl(1, TIOCGWINSZ, &ws) != 0 || ws.ws_col == 0) { *w = 80; *h = 24; return; }
	*w = ws.ws_col;
	*h = ws.ws_row;
}

// The window's size in pixels, 0 by 0 where the terminal does not fill it in (some muxers, serial lines).
void pmr_tui_pixel_size(int64_t *pw, int64_t *ph) {
	struct winsize ws;
	if (ioctl(1, TIOCGWINSZ, &ws) != 0) { *pw = 0; *ph = 0; return; }
	*pw = ws.ws_xpixel;
	*ph = ws.ws_ypixel;
}

// Up to cap bytes of input. 0: nothing within ms (-1 waits for ever), or a resize came first. -1: input is gone.
int64_t pmr_tui_read(uint8_t *buf, int64_t cap, int64_t ms) {
	struct pollfd p[2] = { { .fd = 0, .events = POLLIN }, { .fd = wake[0], .events = POLLIN } };
	int r = poll(p, wake[0] < 0 ? 1 : 2, ms < 0 ? -1 : (int)ms);
	if (r < 0) return errno == EINTR ? 0 : -1;
	if (r == 0) return 0;
	if (p[1].revents & POLLIN) {
		// a resize: empty the pipe and let the caller look at the size
		char b[64];
		while (read(wake[0], b, sizeof b) > 0) {}
		return 0;
	}
	ssize_t n = read(0, buf, (size_t)cap);
	if (n < 0) return errno == EINTR || errno == EAGAIN ? 0 : -1;
	if (n == 0) return -1;
	return n;
}
#endif
