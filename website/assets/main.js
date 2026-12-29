/**
 * Landing page interactivity:
 * - Theme toggle (dark / light, persisted)
 * - Hero interactive semantic-token spotlight
 * - Design topics: tabbed view plus a "show all topics" linear view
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
    let mut arena = #alloc mem::Arena.create(4 * mem::MB, name = "run")
    let mut allocator = mut arena.allocator()

    let own file = os::File.open("scores.txt") orelse return
    let own temp = mut arena.temp_begin()
    let raw = mut file.read_all(&mut allocator) orelse err {
        mem::temp_end(own temp)
        let _ = os::close(own file)
        return err
    }
    let _ = os::close(own file)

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
    all: `<strong>Pick a token above.</strong> Every write, allocation, hand-over and error exit in Pomar has a greppable mark where it happens.`,
    alloc: `<strong>#alloc</strong> marks OS-level memory or thread creation. Only setup code can use it, so after setup a program never asks the OS for more memory.`,
    own: `<strong>own</strong> marks a linear resource such as <code>File</code>, <code>Conn</code>, <code>Thread</code> or <code>mem::Temp</code>. Cleanup is a normal call where you write it, with no <code>defer</code> or destructor at <code>}</code>, and the compiler checks that every branch consumes the handle exactly once.`,
    mut: `<strong>mut / &amp;mut</strong> marks every writable binding, mutable borrow and mutating receiver at the call site. A call with no mark cannot mutate your data, except the synchronized <code>std/thread</code> primitives.`,
    set: `<strong>set</strong> marks every write to a variable, field or element. Grep for <code>set</code>, and for <code>#unsafe set</code> on globals, to find every state change in a file.`,
    orelse: `<strong>orelse</strong> marks every fallible exit. Write <code>orelse return</code> to pass the error up, or <code>orelse err { ... }</code> when live <code>own</code> values need cleanup first. There are no exceptions and no trailing <code>?</code>.`,
    naming: `<strong>Naming</strong> is fixed by the language. Packages are always qualified (<code>os::File</code>, <code>mem::Arena</code>), <code>CamelCase</code> is a type or variant, <code>snake_case</code> is a value or function, and <code>ALL_CAPS</code> is a constant (<code>MB</code>).`
  };

  const heroCodeEl = document.getElementById("hero-code");
  const heroCalloutEl = document.getElementById("hero-callout");
  if (heroCodeEl) {
    heroCodeEl.innerHTML = window.highlightPomar(HERO_SNIPPET);
  }

  document.querySelectorAll(".sem-pill").forEach((btn) => {
    btn.addEventListener("click", () => {
      const filter = btn.getAttribute("data-filter");
      document.querySelectorAll(".sem-pill").forEach((b) => {
        b.classList.toggle("active", b === btn);
        b.setAttribute("aria-pressed", b === btn ? "true" : "false");
      });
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
        markNoTranslate(heroCalloutEl);
      }
    });
  });

  // ---- Design topics ----
  // The seven topics live in #why-all as plain HTML (readable without JS).
  // Here they become tabs; #why-all stays the single source of truth.
  const tabsEl = document.getElementById("why-tabs");
  const panelEl = document.getElementById("why-panel");
  const titleEl = document.getElementById("why-title");
  const descEl = document.getElementById("why-desc");
  const codeEl = document.getElementById("why-code");
  const pointsEl = document.getElementById("why-points");
  const layoutEl = document.getElementById("why-layout");
  const allEl = document.getElementById("why-all");
  const toolbarEl = document.getElementById("why-toolbar");
  const expandBtn = document.getElementById("why-expand-toggle");

  function escHtml(s) {
    return s.replace(/&/g, "&amp;").replace(/</g, "&lt;").replace(/>/g, "&gt;").replace(/"/g, "&quot;");
  }

  // Inline code and code blocks stay untranslated when a browser translates the page.
  function markNoTranslate(scope) {
    scope.querySelectorAll("code, pre").forEach((el) => el.setAttribute("translate", "no"));
  }

  if (allEl && tabsEl && panelEl && layoutEl) {
    const topics = Array.from(allEl.querySelectorAll(".why-topic")).map((el) => ({
      id: el.getAttribute("data-id"),
      tabTitle: el.getAttribute("data-tab-title") || "",
      tabSub: el.getAttribute("data-tab-sub") || "",
      el: el
    }));

    allEl.querySelectorAll("pre.code-body").forEach((pre) => {
      pre.innerHTML = window.highlightPomar(pre.textContent);
    });

    tabsEl.innerHTML = topics.map(
      (t) =>
        `<button class="why-tab" id="why-tab-${t.id}" role="tab" type="button" data-id="${t.id}" aria-controls="why-panel" aria-selected="false" tabindex="-1">
          <span class="why-tab-title">${escHtml(t.tabTitle)}</span>
          <span class="why-tab-sub">${escHtml(t.tabSub)}</span>
        </button>`
    ).join("");
    const tabEls = Array.from(tabsEl.querySelectorAll(".why-tab"));

    function renderWhy(topic) {
      titleEl.textContent = topic.el.querySelector("h3").textContent;
      descEl.innerHTML = topic.el.querySelector(".why-topic-desc").innerHTML;
      codeEl.innerHTML = topic.el.querySelector("pre.code-body").innerHTML;
      pointsEl.innerHTML = topic.el.querySelector(".why-points").innerHTML;
      markNoTranslate(descEl);
      markNoTranslate(pointsEl);
      panelEl.setAttribute("aria-labelledby", "why-tab-" + topic.id);
      tabEls.forEach((btn) => {
        const active = btn.getAttribute("data-id") === topic.id;
        btn.classList.toggle("active", active);
        btn.setAttribute("aria-selected", active ? "true" : "false");
        btn.setAttribute("tabindex", active ? "0" : "-1");
      });
    }

    function selectTab(i, focus) {
      renderWhy(topics[i]);
      if (focus) tabEls[i].focus();
    }

    tabEls.forEach((btn, i) => btn.addEventListener("click", () => selectTab(i, false)));
    tabsEl.addEventListener("keydown", (e) => {
      const cur = tabEls.indexOf(document.activeElement);
      if (cur < 0) return;
      let next = -1;
      if (e.key === "ArrowDown" || e.key === "ArrowRight") next = (cur + 1) % tabEls.length;
      else if (e.key === "ArrowUp" || e.key === "ArrowLeft") next = (cur - 1 + tabEls.length) % tabEls.length;
      else if (e.key === "Home") next = 0;
      else if (e.key === "End") next = tabEls.length - 1;
      if (next < 0) return;
      e.preventDefault();
      selectTab(next, true);
    });

    selectTab(0, false);
    allEl.hidden = true;
    layoutEl.hidden = false;
    if (toolbarEl) toolbarEl.hidden = false;

    if (expandBtn) {
      expandBtn.addEventListener("click", () => {
        const showAll = allEl.hidden;
        allEl.hidden = !showAll;
        layoutEl.hidden = showAll;
        expandBtn.setAttribute("aria-pressed", showAll ? "true" : "false");
      });
    }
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


  // ---- Hydrate live metadata from data/meta.json ----
  fetch("data/meta.json?v=2")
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
