/**
 * Landing page interactivity:
 * - Theme toggle (dark / light, persisted)
 * - Hero interactive semantic-token spotlight
 * - "The Whys" tabbed design deep-dive
 * - Copy-to-clipboard buttons
 * - Hydrates live version, module count, and GitHub URL from data/meta.json
 */
(function () {
  "use strict";

  // ---- Theme ----
  const root = document.documentElement;
  function readTheme() {
    try {
      const t = localStorage.getItem("pomar-theme");
      if (t === "light" || t === "dark") return t;
    } catch (e) { /* storage blocked */ }
    return window.matchMedia && window.matchMedia("(prefers-color-scheme: light)").matches ? "light" : "dark";
  }
  root.setAttribute("data-theme", readTheme());
  const themeBtn = document.getElementById("theme-toggle");
  if (themeBtn) {
    themeBtn.addEventListener("click", () => {
      const next = root.getAttribute("data-theme") === "light" ? "dark" : "light";
      root.setAttribute("data-theme", next);
      try { localStorage.setItem("pomar-theme", next); } catch (e) { /* storage blocked */ }
    });
  }

  // ---- Mobile nav ----
  const siteHeader = document.querySelector(".site-header");
  const navToggle = document.getElementById("nav-toggle");
  const primaryNav = document.getElementById("primary-nav");
  function setNav(open, restoreFocus) {
    if (!siteHeader || !navToggle) return;
    siteHeader.classList.toggle("nav-open", open);
    navToggle.setAttribute("aria-expanded", open ? "true" : "false");
    if (!open && restoreFocus) navToggle.focus();
  }
  if (siteHeader && navToggle) {
    navToggle.addEventListener("click", () => setNav(!siteHeader.classList.contains("nav-open")));
    if (primaryNav) {
      primaryNav.addEventListener("click", (e) => {
        if (e.target.closest && e.target.closest(".nav-link")) setNav(false);
      });
    }
    document.addEventListener("keydown", (e) => {
      if (e.key === "Escape" && siteHeader.classList.contains("nav-open")) setNav(false, true);
    });
    document.addEventListener("click", (e) => {
      if (siteHeader.classList.contains("nav-open") && !siteHeader.contains(e.target)) setNav(false);
    });
    if (window.matchMedia) {
      const wide = window.matchMedia("(min-width: 801px)");
      const onWide = (e) => { if (e.matches) setNav(false); };
      wide.addEventListener("change", onWide);
    }
  }

  // ---- GitHub links ----
  function hydrateGithub(repo) {
    if (!repo) return;
    const base = repo.replace(/\/+$/, "");
    document.querySelectorAll("[data-github-link]").forEach((a) => a.setAttribute("href", repo));
    document.querySelectorAll("[data-github-path]").forEach((a) => {
      const path = (a.getAttribute("data-github-path") || "").replace(/^\/+/, "");
      a.setAttribute("href", base + "/" + path);
    });
  }

  // ---- Hero Code + Spotlight ----
  const HERO_SNIPPET = `import "std/os"

#alloc fn main() -> Nothing | os::FsError {
    let mut arena     = #alloc mem::Arena.create(4 * mem::MB, name = "run")
    let mut allocator = mut arena.allocator()

    let own file = os::File.open("scores.txt") orelse return
    let own temp = mut arena.temp_begin()
    let raw = mut file.read_all(&mut allocator) orelse err {
        mem::temp_end(own temp)
        os::close(own file)
        return err
    }
    os::close(own file)

    let total = {
        let mut total = 0
        for line in Str.from_bytes(raw).lines() {
            if let score = line.parse_int() {
                set total += score
            }
        }
        total
    }
    mem::temp_end(own temp)
    println("total = \${total}")
}`;

  const SPOTLIGHT_CALLOUTS = {
    all: `<strong>Click a token pill above</strong> — every semantic event in pomarlang has a greppable mark right where it happens.`,
    alloc: `<strong>#alloc</strong> marks OS-level memory or thread creation. Plain functions and hot loops cannot call <code>#alloc</code>, proving your program never asks the OS for more memory after setup.`,
    own: `<strong>own</strong> marks linear resources (<code>File</code>, <code>Conn</code>, <code>Thread</code>, <code>mem::Temp</code>). Preferred over RAII and <code>defer</code>: no invisible code runs at <code>}</code>—cleanup executes right where you write it, and every branch must consume the handle once.`,
    mut: `<strong>mut / &amp;mut</strong> marks every writable binding, mutable borrow, mutating receiver, and mutable-handle value right at the call site. A call with no mark cannot mutate your data (except synchronized <code>std/thread</code> primitives).`,
    set: `<strong>set</strong> marks every write to a variable, field, or element. Grep for <code>set</code> (and <code>#unsafe set</code> for globals) to find every state mutation in a file.`,
    orelse: `<strong>orelse</strong> makes every fallible exit path explicit: write <code>orelse return</code> to propagate cleanly, or <code>orelse err { ... }</code> when live <code>own</code> values need cleanup. No hidden exceptions, no trailing <code>?</code>.`,
    naming: `<strong>Consistent naming</strong> is enforced across the language: packages are always qualified as <code>package::...</code> (<code>os::File</code>, <code>mem::Arena</code>), <code>CamelCase</code> is a type or variant, <code>snake_case</code> is a value or function (<code>read_all</code>), and <code>ALL_CAPS</code> is a constant (<code>MB</code>).`
  };

  const heroCodeEl = document.getElementById("hero-code");
  const heroCalloutEl = document.getElementById("hero-callout");
  if (heroCodeEl) {
    heroCodeEl.innerHTML = window.highlightPomar(HERO_SNIPPET);
  }

  document.querySelectorAll(".sem-pill").forEach((btn) => {
    btn.addEventListener("click", () => {
      const filter = btn.getAttribute("data-filter");
      document.querySelectorAll(".sem-pill").forEach((b) => b.classList.toggle("active", b === btn));
      if (!heroCodeEl) return;

      heroCodeEl.querySelectorAll(".spot-hit").forEach((el) => el.classList.remove("spot-hit"));
      if (filter === "all") {
        heroCodeEl.classList.remove("spotlight-active");
      } else {
        heroCodeEl.classList.add("spotlight-active");
        heroCodeEl.querySelectorAll(`[data-sem="${filter}"]`).forEach((el) => el.classList.add("spot-hit"));
      }
      if (heroCalloutEl && SPOTLIGHT_CALLOUTS[filter]) {
        heroCalloutEl.innerHTML = SPOTLIGHT_CALLOUTS[filter];
      }
    });
  });

  // ---- Interactive "The Whys" Deep Dive ----
  const WHY_TOPICS = [
    {
      id: "ownership",
      tabTitle: "Linear own (No RAII / defer)",
      tabSub: "Explicit cleanup, never hidden at }",
      title: "Why linear own instead of RAII, defer, or a borrow checker?",
      desc: "RAII hides destructors at every closing brace, and even defer schedules implicit, invisible code to run out-of-order at scope exit—forcing you to mentally unwind a stack of deferred calls at every return. With linear own, cleanup runs right where it is written, and one O(N) bitset walk guarantees every path consumes the handle exactly once.",
      code: `error ReadFailed { code: int }

own struct Conn { fd: int }

#link("close") extern fn c_close(fd: int) -> int

fn main() {
    let reply = query(-1) orelse err {
        println("query failed: \${err.code}")
        return
    }
    println(reply)
}

// Borrowed pointers stay plain (*Conn); own only appears where ownership transfers:
fn query(fd: int) -> Str | ReadFailed {
    let own conn = Conn(fd = fd)
    let reply = read_banner(&conn) orelse err {
        close(own conn)       // explicit & visible — no hidden defer at }
        return err
    }
    close(own conn)           // compiler proves every path consumes conn once
    return reply
}

fn read_banner(conn: *Conn) -> Str | ReadFailed {
    if conn.fd < 0 then return ReadFailed(code = conn.fd)
    return "PONG"
}

// Consuming a leaf own value: release the OS handle, then end linearity with forget:
fn close(conn: own Conn) {
    let _ = #unsafe c_close(conn.fd)
    #unsafe forget(own conn)
}`,
      points: [
        { title: "Why own over defer", body: "<code>defer</code> still runs invisible code behind your back at the end of a scope. With <code>own</code>, reading top-to-bottom shows the exact order every <code>close</code> or <code>temp_end</code> executes, while the compiler catches every missed path." },
        { title: "Memory is plain, handles are own", body: "<code>Array[int]</code> and <code>String</code> are plain values with zero lifetime annotations; borrowed pointers stay <code>*Conn</code> / <code>*mut Conn</code>, and <code>[plain T]</code> / <code>[own T]</code> constrain generics cleanly." }
      ]
    },
    {
      id: "memory",
      tabTitle: "Bounded Memory & #alloc",
      tabSub: "Arenas, heaps & debug traps",
      title: "Why explicit allocators + an #alloc setup effect?",
      desc: "Hidden mallocs turn latency and OOM behavior into guesswork. In pomarlang, Arena and Heap are ordinary pomar code in std/. Setup functions reserve bounded address space with #alloc; ordinary functions take *mut mem::Allocator and can never ask the OS for more.",
      code: `#alloc fn main() {
    let mut assets_arena = #alloc mem::Arena.create(16 * mem::MB, name = "assets")
    let mut frame_arena  = #alloc mem::Arena.create(4 * mem::MB,  name = "frame")
    let mut assets       = mut assets_arena.allocator()
    run(&mut assets, &mut frame_arena)
}

fn run(assets: *mut mem::Allocator, frame_arena: *mut mem::Arena) {
    let mut frame  = mut frame_arena.allocator()
    let mut scores = Array[int].with_cap(mut assets, 128)
    mut scores.push(mut assets, 42)          // grows inside assets if full
    let own mark   = mut frame_arena.temp_begin()
    println(fmt(&mut frame, "count = \${scores.len()}"))
    mem::temp_end(own mark)                  // rewinds scratch; checked linear
    mut frame_arena.free_all()               // O(1) frame reset
}`,
      points: [
        { title: "Static stack-escape + debug soft caps", body: "Stack pointers and local [N]T slices can never escape their function (compile error). Native debug builds warn at the first cap overrun. Set POMAR_MEMREPORT=1 to see allocator peaks, resident pages and scratch scopes." },
        { title: "PROT_NONE stale-pointer traps", body: "When an arena resets or a heap frees in a debug build, stale pointers trap with exact store and free lines. Release builds skip this check but keep bounds and overflow checks." }
      ]
    },
    {
      id: "mutation",
      tabTitle: "Call-Site Marks & [T, m]",
      tabSub: "Deep read-only & [T, m]",
      title: "Why mark mutation at call sites—and how [T, m] keeps it DRY?",
      desc: "Every binding and parameter is deeply read-only unless marked mut. Calling any function that can mutate caller-reachable memory—pointers, slices, or structs holding *mut—requires &mut or mut right at the call site. Lowercase [T, m] eliminates get/get_mut duplication.",
      code: `import "std/thread"

struct Counter { total: *mut int }

// Synchronized std/thread primitives are the one unmarked exception:
let STOP = thread::AtomicBool(false)

fn main() {
    let mut items = [2]int[10, 20]
    let read_ptr  = at(&items, 0)         // m = ro  -> *int
    let mut ptr   = at(&mut items, 1)     // m = mut -> *mut int
    set *ptr += *read_ptr                 // every write is a set

    let mut total   = 0
    let mut counter = Counter(total = &mut total)
    bump(mut counter, *ptr)               // Counter holds *mut -> call site marks mut
    STOP.store(true)
    if STOP.load() { println("total = \${total}") }
}

// One function serves both read-only and mutable callers via [T, m]:
fn at[T, m](xs: *m [2]T, index: int) -> *m T {
    return &m xs[index]
}

fn bump(mut c: Counter, delta: int) {
    set *c.total += delta
}`,
      points: [
        { title: "One airtight call-site invariant", body: "An unmarked call <code>f(x)</code> changes nothing reachable from <code>x</code>—except synchronized <code>std/thread</code> primitives like <code>AtomicBool</code>, <code>Mutex</code>, and <code>Channel</code>. Mutable globals require <code>#unsafe set</code>." },
        { title: "Tight, statement-scoped mutability", body: "Build mutable state inside a block expression <code>let total = { let mut n = 0; ...; n }</code>; lingering <code>let mut</code> bindings trigger a statement-based lint warning." }
      ]
    },
    {
      id: "errors",
      tabTitle: "Errors (T | E)",
      tabSub: "Plain error values, sets & orelse",
      title: "Why T | E unions instead of Result wrappers or exceptions?",
      desc: "Errors are plain values—nominal structs combined with | into flattening sets with global tags, so widening is a zero-cost copy. Functions returning a value or an error use the same | (Endpoint | EndpointError); failure-only functions return Nothing | E and succeed by reaching the end. Callers handle exits inline with orelse and match sets exhaustively.",
      code: `error EmptyHost
error BadPort   { raw: Str }
error PortRange { port: int }
error ParseError    = BadPort | PortRange
error EndpointError = EmptyHost | ParseError

struct Endpoint { host: Str, port: int }

fn main() {
    let ep = Endpoint.parse("api:8080") orelse err {
        if err as EndpointError.{
            EmptyHost => println("missing host")
            BadPort   => println("bad port: \${err.raw}")
            PortRange => println("out of range: \${err.port}")
        }
        return
    }
    require_high_port(ep.port) orelse err {
        println("privileged port: \${err.port}")
        return
    }
    println("ready on \${ep.host}:\${ep.port}")
}

fn Endpoint.parse(text: Str) -> Endpoint | EndpointError {
    let parts = text.split_once(":") orelse return BadPort(raw = text)
    if parts.before.len() == 0 then return EmptyHost
    let port = parse_port(parts.after) orelse return   // widens ParseError -> EndpointError
    return Endpoint(host = parts.before, port = port)
}

fn parse_port(raw: Str) -> int | ParseError {
    let port = raw.parse_int() orelse return BadPort(raw = raw)
    if (port < 1) or (port > 65535) then return PortRange(port = port)
    return port
}

fn require_high_port(port: int) -> Nothing | PortRange {
    if port < 1024 then return PortRange(port = port)  // reaching the end succeeds
}`,
      points: [
        { title: "Errors are simple values, not monads", body: "No <code>Result</code> wrapper—<code>T | E</code> reuses error-set <code>|</code>, <code>Nothing | E</code> handles failure-only calls, and <code>orelse return</code> widens and propagates exits right on the line." },
        { title: "Exhaustive handling, zero silent drops", body: "Every error return must be handled with <code>orelse</code>, and <code>if err as E.{ ... }</code> checks every variant exhaustively—adding a new error to a set becomes a compile error at every matcher." }
      ]
    },
    {
      id: "blocks",
      tabTitle: "Inline #block (No Closures)",
      tabSub: "Zero-cost control flow & iterators",
      title: "Why inline #block and stateless *fn instead of closures?",
      desc: "Closures drag in hidden heap environments and break return/break semantics. Synchronous iteration uses compile-time inline #block parameters (where return/break/continue cross naturally and locals are captured on the stack), lazy iterator adapters take plain *fn pointers, and async/threaded APIs pass an explicit (state, *fn) pair.",
      code: `fn main() {
    if let hit = find_target(20) {
        println("found \${hit}")
    }
    // Stateless *fn adapter + capturing #block terminal (captures bonus on the stack):
    let scores = [4]int[10, -2, 7, 3]
    let bonus  = 1
    let sum = scores.iter().filter_fn(is_valid).fold(0, { acc, x => acc + x + bonus })
    println("sum = \${sum}")
}

fn find_target(limit: int) -> ?int {
    for i in each_even(limit) {
        if i == 14 then return some(i)   // returns from find_target directly!
    }
    return none
}

fn each_even(limit: int, body: #block(index: int)) {
    for i in 0..limit {
        if (i % 2) == 0 { body(i) }
    }
}

fn is_valid(x: int) -> bool { return x > 0 }`,
      points: [
        { title: "Ownership-aware inline expansion", body: "The checker walks <code>#block</code> bodies in the caller's environment without cloning AST nodes, so linear <code>own</code> rules work across <code>break</code> and <code>return</code>." },
        { title: "Zero-allocation #text & iterators", body: "<code>#text</code> streams interpolation directly to log/assert; <code>std/iterator</code> combines lazy <code>filter_fn</code>/<code>map_fn</code> with <code>#block</code> <code>fold</code> and <code>filter_into_array</code>." }
      ]
    },
    {
      id: "diagnostics",
      tabTitle: "Power Diagnostics",
      tabSub: "assert, #dump & checked release math",
      title: "Why power assert, inline #dump, and checked math in --release?",
      desc: "A bare \"assertion failed\" or silent integer wrap in production turns a 10-second fix into an hour of print-debugging. pomarlang makes failure output rich by default—and keeps overflow, bounds, and conversion checks on even in --release.",
      code: `fn main() {
    let hash = pack_row(width = 100, margin = 20, count = 42, seed = 17)
    println("hash = \${hash}")
}

fn pack_row(width: int, margin: int, count: int, seed: u64) -> u64 {
    // 1. Power assert prints every evaluated sub-expression + stack trace on panic:
    assert((width + margin) == 120)
    // If called with margin = 24:
    //   layout.pmr:8: panic: assertion failed: (width + margin) == 120
    //     width + margin = 124, width = 100, margin = 24
    //     at layout.pmr:8 in pack_row
    //     at layout.pmr:2 in main

    // 2. #dump e prints e and its sub-expressions to stderr and evaluates to e:
    let scaled = #dump width * 2      // one word to add, one word to remove

    // 3. Overflow & narrowing conversions panic in --release too:
    let byte = u8(count)              // panics if count < 0 or > 255
    return wrapping_add(seed, u64(scaled + byte))  // explicit wrap
}`,
      points: [
        { title: "Zero-overhead panic call chains", body: "Debug builds reconstruct full DWARF/PE stack traces on panic at zero runtime cost (and catch runaway recursion); opt in for release with <code>--stack-trace</code>." },
        { title: "Safe arithmetic in --release by default", body: "<code>+</code>, <code>-</code>, <code>*</code>, bounds checks, and <code>u8(x)</code> conversions stay checked in <code>--release</code>. Only explicit <code>wrapping_*</code>, <code>#cast</code>, or <code>--unchecked</code> wraps." }
      ]
    },
    {
      id: "agents",
      tabTitle: "AI-Agent Friendliness",
      tabSub: "Habit repair, lints & pomar api",
      title: "Why design explicitly for AI agents alongside humans?",
      desc: "Agents fail in predictable ways on new languages: drifting back to C/Rust syntax, guessing stdlib signatures, or falling back to C idioms. pomarlang turns those failure modes into fast, single-pass compiler feedback—and dogfoods the exact same lints across std/.",
      code: `// 1. Parser recognizes C/Rust/Go habits, prints the pomar form, AND keeps checking:
//    x?          -> "there is no ?: write orelse return"
//    &&          -> "there is no &&: write and"
//    Point{x: 1} -> "struct literal uses parentheses: Point(x = ...)"

// 2. Closest-name suggestions across types, fields, methods, and modules:
//    path::jion  -> "path has no function jion, did you mean join?"
//    s.bytes()   -> "no bytes for Str in this module or Str's module, did you mean as_bytes?"

// 3. C-in-pomar lints (--deny-warnings) + machine-readable API contracts:
//    if state == "a" ... else if state == "b" ... else if state == "c"
//    -> warning: state is compared with 3 strings in a row: a closed set of words is an enum...
//    $ pomar api std/os read_file  -> signature, doc, panics: & cost:`,
      points: [
        { title: "All errors & suggestions in one pass", body: "Instead of bailing on the first mistake, the compiler repairs foreign syntax inline, lists all type/ownership errors at once, and suggests closest names (<code>did you mean ...?</code>) for typos." },
        { title: "Tiny prompt & RAM budgets for parallel agents", body: "<code>doc/guide.md</code> (&lt;1,000 lines) and <code>AGENTS.md</code> (&lt;160 lines) fit in one prompt, while ~28&ndash;75 MB peak compiler RSS and zero <code>target/</code> folders let many agents build in parallel worktrees without OOM pressure." }
      ]
    }
  ];

  const tabsEl = document.getElementById("why-tabs");
  const titleEl = document.getElementById("why-title");
  const descEl = document.getElementById("why-desc");
  const codeEl = document.getElementById("why-code");
  const pointsEl = document.getElementById("why-points");

  function renderWhy(topic) {
    if (!titleEl) return;
    titleEl.textContent = topic.title;
    descEl.textContent = topic.desc;
    codeEl.innerHTML = window.highlightPomar(topic.code);
    pointsEl.innerHTML = topic.points
      .map((p) => `<div class="why-point"><strong>${p.title}</strong>${p.body}</div>`)
      .join("");
    document.querySelectorAll(".why-tab").forEach((btn) => {
      const active = btn.getAttribute("data-id") === topic.id;
      btn.classList.toggle("active", active);
      btn.setAttribute("aria-selected", active ? "true" : "false");
    });
  }

  if (tabsEl) {
    tabsEl.innerHTML = WHY_TOPICS.map(
      (t) =>
        `<button class="why-tab" role="tab" type="button" data-id="${t.id}">
          <span class="why-tab-title">${t.tabTitle}</span>
          <span class="why-tab-sub">${t.tabSub}</span>
        </button>`
    ).join("");
    tabsEl.querySelectorAll(".why-tab").forEach((btn) => {
      btn.addEventListener("click", () => {
        const found = WHY_TOPICS.find((t) => t.id === btn.getAttribute("data-id"));
        if (found) renderWhy(found);
      });
    });
    renderWhy(WHY_TOPICS[0]);
  }

  // ---- Highlight pomar blocks (textContent stays the plain source for copy) ----
  document.querySelectorAll('pre[data-lang="pomar"]').forEach((el) => {
    if (typeof window.highlightPomar === "function") el.innerHTML = window.highlightPomar(el.textContent);
  });

  // ---- Copy Buttons ----
  function fallbackCopy(text) {
    const prevActive = document.activeElement;
    const ta = document.createElement("textarea");
    ta.value = text;
    ta.setAttribute("readonly", "");
    ta.style.cssText = "position:fixed;left:-9999px;top:0;opacity:0";
    document.body.appendChild(ta);
    ta.select();
    let ok = false;
    try { ok = document.execCommand("copy"); } catch (e) { ok = false; }
    document.body.removeChild(ta);
    if (prevActive && prevActive.focus) prevActive.focus();
    return ok;
  }
  document.querySelectorAll(".copy-btn[data-copy]").forEach((btn) => {
    let timer = null;
    let prev = null;
    function flash(msg) {
      if (prev === null) prev = btn.textContent;
      btn.textContent = msg;
      clearTimeout(timer);
      timer = setTimeout(() => { btn.textContent = prev; prev = null; }, 1300);
    }
    btn.addEventListener("click", () => {
      const target = document.getElementById("cmd-" + btn.getAttribute("data-copy"));
      if (!target) return;
      const text = target.textContent.trim();
      const viaFallback = () => flash(fallbackCopy(text) ? "Copied!" : "Copy failed");
      if (navigator.clipboard && navigator.clipboard.writeText) {
        navigator.clipboard.writeText(text).then(() => flash("Copied!")).catch(viaFallback);
      } else {
        viaFallback();
      }
    });
  });

  // ---- Inline "Why not X" reader ----
  function escHtml(s) {
    return s.replace(/&/g, "&amp;").replace(/</g, "&lt;").replace(/>/g, "&gt;").replace(/"/g, "&quot;").replace(/'/g, "&#39;");
  }
  // Escape first, then linkify; the escaped URL has no quotes or angle brackets.
  function linkify(text) {
    return escHtml(text).replace(/https:\/\/[^\s<>"]+/g, (m) => {
      const url = m.replace(/(?:&quot;|&#39;|&gt;|&lt;|[.,;:!?)])+$/, "");
      const tail = m.slice(url.length);
      return `<a href="${url}" target="_blank" rel="noopener">${url}</a>${tail}`;
    });
  }
  // Sections are a title line followed by a line of 3+ dashes; the body runs to the next title.
  function parseWhyNot(text) {
    const lines = text.replace(/\r/g, "").split("\n");
    const out = [];
    let cur = null;
    for (let i = 0; i < lines.length; i++) {
      if (i + 1 < lines.length && lines[i].trim() && /^-{3,}\s*$/.test(lines[i + 1])) {
        cur = { title: lines[i].trim(), lines: [] };
        out.push(cur);
        i++;
      } else if (cur) {
        cur.lines.push(lines[i]);
      }
    }
    return out.map((s) => ({ title: s.title, body: s.lines.join(" ").replace(/\s+/g, " ").trim() }));
  }
  function renderWhyNot(sections) {
    return sections
      .map((s) => `<article class="why-not-item"><h4>${linkify(s.title)}</h4><p>${linkify(s.body)}</p></article>`)
      .join("");
  }

  const wnToggle = document.getElementById("why-not-toggle");
  const wnDrawer = document.getElementById("why-not-drawer");
  const wnContent = document.getElementById("why-not-content");
  if (wnToggle && wnDrawer) {
    let loaded = false;
    wnToggle.addEventListener("click", () => {
      const open = wnDrawer.hidden;
      wnDrawer.hidden = !open;
      wnToggle.setAttribute("aria-expanded", open ? "true" : "false");
      wnToggle.textContent = open ? "Hide per-language notes" : "Read per-language notes";
      if (!open || loaded || !wnContent) return;
      loaded = true;
      wnContent.textContent = "Loading...";
      fetch("why-not.txt")
        .then((r) => {
          if (!r.ok) throw new Error("HTTP " + r.status);
          return r.text();
        })
        .then((txt) => {
          const sections = parseWhyNot(txt);
          if (!sections.length) throw new Error("no sections");
          wnContent.innerHTML = renderWhyNot(sections);
        })
        .catch(() => {
          loaded = false;
          wnContent.innerHTML = '<p>Could not load the notes. <a href="why-not.txt" target="_blank" rel="noopener">Open why-not.txt</a></p>';
        });
    });
  }

  // ---- Hydrate live metadata from tiny data/meta.json ----
  fetch("data/meta.json")
    .then((r) => (r.ok ? r.json() : null))
    .then((data) => {
      if (!data) return;
      const ver = document.getElementById("nav-version");
      if (ver && data.version) ver.textContent = "v" + data.version;
      const modCount = document.getElementById("hero-modules");
      if (modCount && data.stats) modCount.textContent = String(data.stats.modules);
      hydrateGithub(data.repo);
    })
    .catch(() => {});
})();
