# Drives the std/tui demos in a pseudo-terminal: sends keys the way xterm and kitty send them, reads the screen
# back through a small VT model, and checks what it shows. Standard library only.
#     python3 test/tui/pty.py DIR     (DIR holds the built demos, by name)
# Prints failures, then "N passed, M failed".
import concurrent.futures, fcntl, os, pty, select, signal, struct, sys, termios, time, unicodedata

LEAVE = b"\x1b[<u\x1b[?2004l\x1b[?25h\x1b[?1049l"


class Screen:
    """Just enough VT for std/tui's output: cursor moves, clears, text. Colors and modes are skipped."""

    def __init__(self, w, h):
        self.resize(w, h)
        self.pending = b""

    def resize(self, w, h):
        self.w, self.h = w, h
        self.rows = [[" "] * w for _ in range(h)]
        self.x = self.y = 0

    def text(self):
        return "\n".join("".join(r).rstrip() for r in self.rows)

    def feed(self, b):
        b = self.pending + b
        i, n = 0, len(b)
        while i < n:
            c = b[i]
            if c == 0x1B:
                if i + 1 >= n:
                    break
                if b[i + 1] != ord("["):
                    i += 2
                    continue
                j = i + 2
                while j < n and not (0x40 <= b[j] <= 0x7E):
                    j += 1
                if j >= n:
                    break
                self.csi(b[i + 2 : j].decode("latin-1"), chr(b[j]))
                i = j + 1
            elif c < 0x20:
                if c == 0x0D:
                    self.x = 0
                elif c == 0x0A:
                    self.y = min(self.y + 1, self.h - 1)
                i += 1
            else:
                k = 1 if c < 0x80 else 2 if c < 0xE0 else 3 if c < 0xF0 else 4
                if i + k > n:
                    break
                self.put(b[i : i + k].decode("utf-8", "replace"))
                i += k
        self.pending = b[i:]

    def csi(self, p, fin):
        if fin == "H":
            parts = (p.split(";") + ["", ""])[:2]
            self.y = min(max(int(parts[0] or 1) - 1, 0), self.h - 1)
            self.x = min(max(int(parts[1] or 1) - 1, 0), self.w - 1)
        elif fin == "J" and p == "2":
            self.rows = [[" "] * self.w for _ in range(self.h)]
        elif fin == "K":
            for x in range(self.x, self.w):
                self.rows[self.y][x] = " "

    def put(self, ch):
        if unicodedata.combining(ch):
            return
        wide = unicodedata.east_asian_width(ch) in "WF"
        if self.x < self.w:
            self.rows[self.y][self.x] = ch
            if wide and self.x + 1 < self.w:
                self.rows[self.y][self.x + 1] = ""
        self.x += 2 if wide else 1


class Demo:
    def __init__(self, prog, args, w=80, h=24):
        self.screen = Screen(w, h)
        self.raw = bytearray()
        self.status = None
        self.pid, self.fd = pty.fork()
        if self.pid == 0:
            os.environ["TERM"] = "xterm-256color"
            os.environ["COLORTERM"] = "truecolor"
            os.execv(prog, [prog] + args)
        self.size(w, h, signal_it=False)

    def size(self, w, h, signal_it=True):
        fcntl.ioctl(self.fd, termios.TIOCSWINSZ, struct.pack("HHHH", h, w, 0, 0))
        self.screen.resize(w, h)
        if signal_it:
            os.kill(self.pid, signal.SIGWINCH)

    def pump(self, t):
        end = time.time() + t
        while time.time() < end:
            r, _, _ = select.select([self.fd], [], [], 0.02)
            if not r:
                continue
            try:
                b = os.read(self.fd, 65536)
            except OSError:
                return
            if not b:
                return
            self.raw.extend(b)
            self.screen.feed(b)

    def wait_exit(self, t):
        end = time.time() + t
        while time.time() < end:
            self.pump(0.05)
            done, st = os.waitpid(self.pid, os.WNOHANG)
            if done:
                self.status = os.waitstatus_to_exitcode(st)
                return True
        return False

    def kill(self):
        if self.status is None:
            try:
                os.kill(self.pid, signal.SIGKILL)
                os.waitpid(self.pid, 0)
            except OSError:
                pass
        os.close(self.fd)


# Each step: (what is sent, what must hold after). Sent: bytes, ("size", w, h), or None. Checks: "changed" and
# "same" against the screen before the step, ("has", text), ("lacks", text), "exits" (status 0, terminal given back).
XTERM_J, KITTY_J, KITTY_J_ALT, KITTY_J_UP = b"j", b"\x1b[106u", b"\x1b[106:74u", b"\x1b[106;1:3u"
DEMOS = {
    "markdown": (["doc/guide.md"], [
        (None, ("has", "Markdown")),
        (None, ("has", " 0% ")),
        (XTERM_J, "changed"),
        (KITTY_J, "changed"),
        (KITTY_J_ALT, "changed"),
        (KITTY_J_UP, "same"),
        (b"\x1b[B", "changed"),
        (b"\x1b[1;1:3B", "same"),
        (b"G", ("has", "100%")),
        (b"\x1b[103u", ("has", " 0% ")),
        (b"?", ("has", "close help")),
        (b"?", ("lacks", "close help")),
        (("size", 60, 18), ("has", "? Help")),
        (b"q", "exits"),
    ]),
    "groceries": ([], [
        (None, ("has", "Groceries")),
        (XTERM_J, "changed"),
        (KITTY_J_ALT, "changed"),
        (b"/", ("has", "Filter:")),
        (b"ban", ("has", "Bananas")),
        (None, ("lacks", "Garlic")),
        (b"\r", ("has", "“ban”")),
        (b"\x1b", ("lacks", "“ban”")),
        (None, ("has", "36 items")),
        (("size", 50, 16), ("has", "Groceries")),
        (b"\x1b[113u", "exits"),
    ]),
    "tasks": ([], [
        (None, ("has", "write the parser")),
        (b"\t", "same"),
        (b"\x1b[B", ("has", "││fuzz the decoder")),
        (b"\r", ("has", "1 of 4")),
        (b"\x1b[13u", ("has", "0 of 4")),
        (b"\x1b[3;5u", None),
        (b"\x1b[99;5u", "exits"),
    ]),
    "spinners": ([], [
        (None, ("has", "MiniDot")),
        (None, "changed"),
        (("size", 60, 20), ("has", "Spinners")),
        (b"\x1b[113;1:3u", None),
        (b"\x1b[27u", "exits"),
    ]),
    "install": ([], [
        (None, ("has", "Installing")),
        (b"\x1b[27;5;99~", "exits"),
    ]),
    "compose": ([], [
        (None, ("has", "#pomarlang")),
        (b"\r", ("has", "#release-notes")),
        (b"j\r", ("has", "to #release-notes")),
        (b"\x1b[9u", None),
        (b"Hi there", ("has", "│ Hi there")),
        (b"\t", None),
        (b"one\rtwo", ("has", "2 words")),
        (b"\x1b[13u\x1b[13uthree", ("has", "three")),
        (b"\x1b[111;5u", ("has", "Sign it")),
        (b"\x1b[B\x1b[B\r", ("has", "sent from std/tui")),
        (None, ("lacks", "Sign it")),
        (b"\x13", ("has", "Sent to #release-notes")),
        (None, ("has", "1 sent")),
        (b"\x0f\x1b", ("lacks", "Sign it")),
        (b"\x03", "exits"),
    ]),
    "gallery": ([], [
        (None, ("has", "Spinners")),
        (b"2", ("has", "Bar chart")),
        (None, ("has", "Line chart")),
        (b"3", ("has", "▾ pomarlang")),
        (b"\t", None),
        (b"h", ("lacks", "▾ std")),
        (b"l", ("has", "spinners.pmr")),
        (b"4", ("has", ".pmr files")),
        (b"5", ("has", "Su Mo Tu We Th Fr Sa")),
        (b"\x1b[6~", "changed"),
        (b"6", ("lacks", "Su Mo Tu We Th Fr Sa")),
        (b"w", "changed"),
        (b"1", ("has", "Spinners")),
        (b"t", ("has", "Saved 3 files")),
        (b"q", "exits"),
    ]),
    "forms": ([], [
        (None, ("has", "Sign up")),
        (b"Al", ("has", "3 letters or more")),
        (b"ice", ("lacks", "3 letters or more")),
        (b"\tpo", ("has", "3 letters or more")),
        (b"\t", ("lacks", "3 letters or more")),
        (b"\tsecret", ("has", "8 characters or more")),
        (None, ("has", "\u2022\u2022\u2022\u2022\u2022\u2022")),
        (b"78", ("lacks", "8 characters or more")),
        (b"\t\x1b[C", ("has", "( ) Free  (\u2022) Pro")),
        (b"\t\r", ("has", "signed up Alice (pomar) on Pro")),
        (b"\tjs", ("has", "[ ] std/json")),
        (None, ("lacks", "[ ] std/http")),
        (b"\t ", ("has", "[x] std/json")),
        (b"\ts", ("has", "package \u25b2")),
        (b"\x1b", ("has", "Quit?")),
        (b"\x1b[C\r", ("lacks", "Quit?")),
        (b"\x03", ("has", "Quit?")),
        (b"\r", "exits"),
    ]),
    "fire": ([], [
        (None, ("has", "fire ·")),
        (b"m", ("has", "plasma ·")),
        (b"\x1b[109u", ("has", "fire ·")),
        (b" ", ("has", "embers ·")),
        (("size", 70, 20), ("has", "70×40 px")),
        (b"q", "exits"),
    ]),
}


def run(name, prog, args, steps):
    fails = []
    d = Demo(prog, args)
    try:
        d.pump(0.8)
        for i, (send, check) in enumerate(steps):
            before = d.screen.text()
            if isinstance(send, tuple):
                d.size(send[1], send[2])
            elif send:
                os.write(d.fd, send)
            what = f"{name} step {i + 1} ({send!r})"
            if check == "exits":
                if not d.wait_exit(3):
                    fails.append(f"{what}: did not exit")
                elif d.status != 0:
                    fails.append(f"{what}: exit status {d.status}")
                elif not bytes(d.raw).endswith(LEAVE):
                    fails.append(f"{what}: the terminal was not given back, output ends {bytes(d.raw[-40:])!r}")
                break
            d.pump(0.5)
            now = d.screen.text()
            bad = None
            if check == "changed" and now == before:
                bad = "the screen did not change"
            elif check == "same" and now != before:
                bad = "the screen changed"
            elif isinstance(check, tuple) and check[0] == "has" and check[1] not in now:
                bad = f"no {check[1]!r} on the screen"
            elif isinstance(check, tuple) and check[0] == "lacks" and check[1] in now:
                bad = f"{check[1]!r} still on the screen"
            if bad:
                fails.append(f"{what}: {bad}\n" + "\n".join("    |" + l for l in now.split("\n")))
                break
    finally:
        d.kill()
    return fails


def main():
    bin_dir = sys.argv[1]
    only = sys.argv[2:]
    todo = [(name, os.path.join(bin_dir, name), args, steps) for name, (args, steps) in DEMOS.items() if not only or name in only]
    # all demos at once, a thread each: the run is mostly waiting on the screen
    with concurrent.futures.ThreadPoolExecutor(len(todo) or 1) as pool:
        results = list(pool.map(lambda t: run(*t), todo))
    passed = failed = 0
    for fails in results:
        for f in fails:
            print("FAIL tui pty:", f)
        if fails:
            failed += 1
        else:
            passed += 1
    print(f"{passed} passed, {failed} failed")


main()
