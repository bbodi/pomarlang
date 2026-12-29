/**
 * Searchable API documentation explorer for pomarlang.
 * Loads data/api.json, made by website/scripts/gen_api.py.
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

  const sidebarEl = document.getElementById("api-sidebar");
  const mobileSelectEl = document.getElementById("mobile-mod-select");
  const searchEl = document.getElementById("api-search");
  const chipsEl = document.getElementById("filter-chips");
  const metaEl = document.getElementById("result-meta");
  const bannerEl = document.getElementById("module-banner");
  const listEl = document.getElementById("symbol-list");
  const footerStampEl = document.getElementById("api-footer-stamp");

  const INITIAL_LIMIT = 120;

  let apiData = null;
  let allEntries = []; // flattened searchable entries: { mod, item, searchText, nameLow, qualLow }
  let selectedMod = "all"; // "all" or module id like "std/os"
  let selectedKind = "all";
  let query = "";
  let showAllResults = false;
  let anchorsByMod = new Map(); // module id -> Map(symbol name -> anchor of its first card)
  let modsByName = new Map(); // short name ("net") -> module, std before vendor
  let selectedType = null; // a type id ("std/os::File") while its type view shows
  let typesByMod = new Map(); // module id -> Set of its struct, enum and error names
  let typeEntries = new Map(); // type id -> the entry of its declaration
  let relations = new Map(); // type id -> { create, hooks, fns, takes, returns }: function entries

  const TYPE_KINDS = new Set(["struct", "enum", "error"]);
  // A String takes every Str function and an Array every Slice one, by the dot-call.
  const ALSO_TAKES = new Map([
    ["std/string::String", "std/str::Str"],
    ["std/array::Array", "std/array::Slice"],
  ]);

  function esc(s) {
    return String(s || "")
      .replace(/&/g, "&amp;")
      .replace(/</g, "&lt;")
      .replace(/>/g, "&gt;")
      .replace(/"/g, "&quot;");
  }

  function slugId(modId, name, idx) {
    const clean = `${modId}/${name}`.replace(/[^A-Za-z0-9_./-]/g, "_");
    return idx ? `${clean}-${idx}` : clean;
  }

  function matchesKind(item, kind) {
    const flags = item.flags || [];
    if (kind === "all") return true;
    if (kind === "fn") return item.kind === "fn" || item.kind === "extern";
    if (kind === "type") return item.kind === "struct" || item.kind === "enum";
    if (kind === "error") return item.kind === "error";
    if (kind === "const") return item.kind === "const";
    if (kind === "panics") return Boolean(item.panics);
    if (kind === "alloc") return flags.includes("alloc");
    if (kind === "unsafe") return flags.includes("unsafe");
    if (kind === "own") return flags.includes("own");
    if (kind === "directive") return item.kind === "directive";
    return true;
  }

  function scoreEntry(entry, terms, rawQ) {
    if (!terms.length) return 1;
    // Every term must match somewhere in searchText
    for (let i = 0; i < terms.length; i++) {
      if (!entry.searchText.includes(terms[i])) return 0;
    }
    let score = 10;
    if (entry.nameLow === rawQ || entry.qualLow === rawQ) score += 200;
    else if (entry.nameLow.startsWith(rawQ) || entry.qualLow.startsWith(rawQ)) score += 110;
    else if (entry.nameLow.includes(rawQ)) score += 65;

    for (let i = 0; i < terms.length; i++) {
      const t = terms[i];
      if (entry.nameLow === t) score += 80;
      else if (entry.nameLow.startsWith(t)) score += 45;
      else if (entry.nameLow.includes(t)) score += 25;
      if (entry.modLow === t || entry.modShort === t) score += 30;
      if (entry.cNameLow && entry.cNameLow.includes(t)) score += 35;
    }
    // Slightly favor std/ over huge vendor/gl tables when tied
    if (!entry.mod.vendor) score += 8;
    if (entry.mod.prelude) score += 4;
    return score;
  }

  // The id of the type a signature in module modId means by qual::name or name: the module's own
  // types, then the prelude's. Mirrors TypeIndex.resolve in scripts/gen_api.py.
  function resolveType(modId, qual, name) {
    if (qual) {
      const owner = modsByName.get(qual);
      return owner && typesByMod.get(owner.id).has(name) ? `${owner.id}::${name}` : null;
    }
    if (typesByMod.get(modId)?.has(name)) return `${modId}::${name}`;
    for (const m of apiData.modules) {
      if (m.prelude && typesByMod.get(m.id).has(name)) return `${m.id}::${name}`;
    }
    return null;
  }

  function sigHtml(mod, item) {
    return window.highlightPomar(item.signature, (qual, name) => resolveType(mod.id, qual, name));
  }

  // "os::File"; a prelude type goes by its bare name.
  function typeLabel(tid) {
    const [modId, name] = tid.split("::");
    const mod = apiData.modules.find((m) => m.id === modId);
    return mod && mod.prelude ? name : `${modId.split("/").pop()}::${name}`;
  }

  // Each function goes in one group per type, the first that fits: it makes the type, is one of its
  // hooks, works on it (x.f()), takes it later or gives it back.
  function buildRelations() {
    const groupsOf = (tid) => {
      if (!relations.has(tid)) relations.set(tid, { create: [], hooks: [], fns: [], takes: [], returns: [] });
      return relations.get(tid);
    };
    for (const e of allEntries) {
      const it = e.item;
      const placed = new Set();
      const put = (tid, group) => {
        if (!tid || placed.has(tid)) return;
        placed.add(tid);
        groupsOf(tid)[group].push(e);
      };
      put(it.ctor, "create");
      put(it.hook_for, "hooks");
      // a from_json hook is for what it makes; its *mut Reader parameter is only where it reads from
      if (it.hook !== "json::from_json") put(it.recv, "fns");
      for (const t of it.takes || []) put(t, "takes");
      for (const t of it.returns || []) put(t, "returns");
    }
  }

  function relationCount(tid) {
    const r = relations.get(tid);
    return r ? r.create.length + r.hooks.length + r.fns.length + r.takes.length + r.returns.length : 0;
  }

  // takes:File and returns:os::File in the search box filter by type; the other words search as before.
  function parseQuery(raw) {
    const filters = [];
    const words = [];
    for (const w of raw.trim().split(/\s+/).filter(Boolean)) {
      const m = /^(takes|returns):(.+)$/i.exec(w);
      if (m) filters.push({ key: m[1].toLowerCase(), type: m[2].toLowerCase() });
      else words.push(w);
    }
    return { filters, text: words.join(" ") };
  }

  // Whether type id tid is what the user typed: File, os::File or std/os::File, any case.
  function typeMatches(tid, want) {
    const [modId, name] = tid.toLowerCase().split("::");
    const sep = want.lastIndexOf("::");
    if (sep < 0) return name === want;
    const qual = want.slice(0, sep);
    return name === want.slice(sep + 2) && (modId === qual || modId.endsWith("/" + qual));
  }

  function passesFilters(item, filters) {
    return filters.every((f) => {
      const ids = f.key === "takes" ? [item.recv, ...(item.takes || [])] : item.returns || [];
      return ids.some((id) => id && typeMatches(id, f.type));
    });
  }

  function kindBadge(item) {
    if (item.kind === "fn") return `<span class="badge badge-fn">fn</span>`;
    if (item.kind === "extern") return `<span class="badge badge-fn">extern</span>`;
    if (item.kind === "struct") return `<span class="badge badge-type">struct</span>`;
    if (item.kind === "enum") return `<span class="badge badge-type">enum</span>`;
    if (item.kind === "error") return `<span class="badge badge-error">error</span>`;
    if (item.kind === "const") return `<span class="badge badge-const">let</span>`;
    if (item.kind === "directive") return `<span class="badge badge-directive">${esc(item.topic)}</span>`;
    return "";
  }

  function flagBadges(item) {
    const flags = item.flags || [];
    let out = "";
    if (flags.includes("own")) out += `<span class="badge badge-own">own</span>`;
    if (flags.includes("alloc")) out += `<span class="badge badge-alloc">#alloc</span>`;
    if (flags.includes("unsafe")) out += `<span class="badge badge-unsafe">#unsafe</span>`;
    if (flags.includes("builtin")) out += `<span class="badge badge-builtin">#builtin</span>`;
    if (item.oses && item.oses.length) {
      out += `<span class="badge badge-os">${esc(item.oses.join(" / "))}</span>`;
    }
    return out;
  }

  // Finds what an inline `code` span in a doc names: a module id, `mod::Name`, `Name` or
  // `Type.method` in the module being read, or a prelude name. Null for anything else.
  function resolverFor(mod, selfAnchor) {
    const prelude = apiData.modules.filter((m) => m.prelude);
    const inMod = (m, name) => {
      const anchors = anchorsByMod.get(m.id);
      const anchor = anchors && (anchors.get(name) || anchors.get(name.split(".")[0]));
      return anchor && anchor !== selfAnchor ? { mod: m.id, anchor } : null;
    };
    return (code) => {
      const text = code.trim().replace(/\(\)$/, "");
      // `#cast`: the directive's card
      if (/^#[a-z_]+$/.test(text)) {
        const anchor = anchorsByMod.get("directives")?.get(text);
        return anchor && anchor !== selfAnchor ? { mod: "directives", anchor } : null;
      }
      if (anchorsByMod.has(text)) return mod && text === mod.id ? null : { mod: text, anchor: text };
      const m = /^(?:([a-z_][a-z0-9_]*)::)?([A-Za-z_]\w*(?:\.[A-Za-z_]\w*)?)$/.exec(text);
      if (!m) return null;
      if (m[1]) {
        const owner = modsByName.get(m[1]);
        return owner ? inMod(owner, m[2]) : null;
      }
      if (mod) {
        const hit = inMod(mod, m[2]);
        if (hit) return hit;
      }
      // A lone lower-case word is too often a plain word ("close", "read") to link outside its module.
      if (!/[A-Z.]/.test(m[2])) return null;
      for (const p of prelude) {
        const hit = inMod(p, m[2]);
        if (hit) return hit;
      }
      return null;
    };
  }

  // Shows a module, and scrolls to one of its symbol cards when anchor names one.
  function goTo(modId, anchor) {
    selectedType = null;
    selectedMod = modId;
    query = "";
    searchEl.value = "";
    showAllResults = true;
    renderSidebar();
    renderContent();
    if (anchor && anchor !== modId) {
      history.replaceState(null, "", `${window.location.pathname}#${anchor}`);
      const el = document.getElementById(anchor);
      if (el) {
        el.classList.add("highlight-target");
        el.scrollIntoView({ behavior: "smooth", block: "center" });
      }
    } else {
      updateUrl();
      window.scrollTo({ top: 0, behavior: "smooth" });
    }
  }

  function renderSidebar() {
    const groups = new Map();
    for (const m of apiData.modules) {
      if (!groups.has(m.group)) groups.set(m.group, []);
      groups.get(m.group).push(m);
    }

    let html = `
      <div class="sidebar-group">
        <button class="mod-btn ${selectedMod === "all" ? "active" : ""}" data-mod="all" type="button">
          <span>All Modules</span>
          <span class="mod-count">${apiData.stats.symbols}</span>
        </button>
      </div>
    `;

    let selectHtml = `<option value="all">All Modules (${apiData.stats.symbols})</option>`;

    for (const [groupName, mods] of groups.entries()) {
      html += `<div class="sidebar-group"><div class="sidebar-group-title">${esc(groupName)}</div>`;
      selectHtml += `<optgroup label="${esc(groupName)}">`;
      for (const m of mods) {
        const active = selectedMod === m.id ? "active" : "";
        html += `
          <button class="mod-btn ${active}" data-mod="${esc(m.id)}" type="button" title="${esc(m.summary)}">
            <span>${esc(m.id)}</span>
            <span class="mod-count">${m.items.length}</span>
          </button>`;
        selectHtml += `<option value="${esc(m.id)}" ${selectedMod === m.id ? "selected" : ""}>${esc(m.id)} (${m.items.length})</option>`;
      }
      html += `</div>`;
      selectHtml += `</optgroup>`;
    }

    sidebarEl.innerHTML = html;
    mobileSelectEl.innerHTML = selectHtml;

    sidebarEl.querySelectorAll(".mod-btn").forEach((btn) => {
      btn.addEventListener("click", () => {
        selectedType = null;
        selectedMod = btn.getAttribute("data-mod");
        showAllResults = false;
        updateUrl();
        renderSidebar();
        renderContent();
        window.scrollTo({ top: 0, behavior: "smooth" });
      });
    });
  }

  function renderModuleBanner(mod) {
    if (!mod) {
      bannerEl.innerHTML = "";
      return;
    }
    const resolve = resolverFor(mod, null);
    const importText = mod.directives
      ? "compiler directives — no import"
      : mod.prelude
        ? "prelude — available with no import"
        : `import "${mod.id}"`;
    bannerEl.innerHTML = `
      <div class="mod-banner">
        <div class="mod-banner-top">
          <h1>${esc(mod.id)}</h1>
          <span class="import-pill">${esc(importText)}</span>
        </div>
        ${mod.doc || mod.summary ? `<div class="doc-md mod-doc-text">${window.renderDoc(mod.doc || mod.summary, resolve)}</div>` : ""}
        ${mod.notes ? `<div class="mod-notes"><div class="mod-notes-title">Idioms <span>doc/std.md</span></div><div class="doc-md">${window.renderDoc(mod.notes, resolve)}</div></div>` : ""}
      </div>
    `;
  }

  function renderSymbolCard(entry) {
    const { mod, item, anchor } = entry;
    const repo = apiData.repo || "https://github.com/bbodi/pomarlang";
    const srcHref = `${repo}/blob/main/${item.file}#L${item.line}`;
    const docBody = item.doc || item.summary || "";
    const showModTag = selectedMod === "all" || Boolean(query);

    return `
      <article class="sym-card" id="${esc(anchor)}">
        <div class="sym-head">
          <div class="sym-left">
            ${showModTag ? `<button class="sym-mod-tag" data-jump-mod="${esc(mod.id)}" type="button">${esc(mod.id)}</button>` : ""}
            ${kindBadge(item)}
            ${flagBadges(item)}
          </div>
          <div class="sym-actions">
            <button type="button" data-copy-anchor="${esc(anchor)}" title="Copy link">#</button>
            <a href="${esc(srcHref)}" target="_blank" rel="noopener" title="${esc(item.file)}:${item.line}">${esc(item.file.split("/").pop())}:${item.line}</a>
          </div>
        </div>
        <pre class="sym-sig">${sigHtml(mod, item)}</pre>
        ${docBody ? `<div class="doc-md sym-doc">${window.renderDoc(docBody, resolverFor(mod, anchor))}</div>` : ""}
        ${item.see && item.see.length ? `
          <div class="sym-see">Spec: ${item.see.map((l) => `<a href="${esc(`${repo}/blob/main/${l.path}`)}" target="_blank" rel="noopener">${esc(l.text)}</a>`).join(", ")}</div>` : ""}
        ${item.panics || item.cost ? `
          <div class="sym-meta-lines">
            ${item.panics ? `<span class="meta-pill meta-panic"><strong>panics:</strong> ${esc(item.panics)}</span>` : ""}
            ${item.cost ? `<span class="meta-pill meta-cost"><strong>cost:</strong> ${esc(item.cost)}</span>` : ""}
          </div>` : ""}
        ${TYPE_KINDS.has(item.kind) && !selectedType ? typeApiButton(`${mod.id}::${item.name}`) : ""}
      </article>
    `;
  }

  // "API: 5 create · 12 functions · ..." under a type's card; opens its type view.
  function typeApiButton(tid) {
    const r = relations.get(tid);
    if (!r) return "";
    const parts = [
      [r.create.length, "create"],
      [r.fns.length, r.fns.length === 1 ? "function" : "functions"],
      [r.hooks.length, r.hooks.length === 1 ? "hook" : "hooks"],
      [r.takes.length, "taken by", true],
      [r.returns.length, "returned by", true],
    ].filter(([n]) => n > 0).map(([n, what, before]) => (before ? `${what} ${n}` : `${n} ${what}`));
    return `<button class="type-api-btn" type="button" data-open-type="${esc(tid)}">API for ${esc(typeLabel(tid))}: ${esc(parts.join(" · "))} &rarr;</button>`;
  }

  function inlineDoc(text) {
    return esc(text).replace(/`([^`]+)`/g, "<code>$1</code>");
  }

  // One function in a type view: its signature, its module when it lives elsewhere, a link to its card.
  function renderRelRow(e, typeModId) {
    return `
      <div class="rel-row">
        <div class="rel-top">
          ${e.mod.id !== typeModId ? `<span class="sym-mod-tag rel-mod">${esc(e.mod.id)}</span>` : ""}
          <pre class="rel-sig">${sigHtml(e.mod, e.item)}</pre>
          <a class="rel-jump" href="#${esc(e.anchor)}" data-goto-mod="${esc(e.mod.id)}" data-goto-anchor="${esc(e.anchor)}" title="Open its card">&#8599;</a>
        </div>
        ${e.item.summary ? `<div class="rel-sum">${inlineDoc(e.item.summary)}</div>` : ""}
      </div>`;
  }

  // Everything that makes, works on, takes or gives back one type, across every module.
  function renderTypeView(tid) {
    const t = typeEntries.get(tid);
    const r = relations.get(tid) || { create: [], hooks: [], fns: [], takes: [], returns: [] };
    const typeModId = t.mod.id;
    const name = t.item.name;
    // the type's own module first, then the others in module order
    const ordered = (list) => [...list].sort((a, b) => (a.mod.id !== typeModId) - (b.mod.id !== typeModId));
    const rows = (list) => ordered(list).map((e) => renderRelRow(e, typeModId)).join("");
    const section = (title, hint, list) => list.length ? `
      <section class="rel-section">
        <h2>${title} <span class="rel-count">${list.length}</span></h2>
        <p class="rel-hint">${hint}</p>
        ${rows(list)}
      </section>` : "";
    const folded = (title, hint, list) => list.length ? `
      <details class="rel-section rel-folded" ${list.length <= 8 ? "open" : ""}>
        <summary><h2>${title} <span class="rel-count">${list.length}</span></h2></summary>
        <p class="rel-hint">${hint}</p>
        ${rows(list)}
      </details>` : "";

    const importText = t.mod.prelude ? "prelude — available with no import" : `import "${t.mod.id}"`;
    bannerEl.innerHTML = `
      <div class="mod-banner type-banner">
        <div class="mod-banner-top">
          <h1>${esc(typeLabel(tid))}</h1>
          <span class="import-pill">${esc(importText)}</span>
        </div>
        <p class="rel-hint">The functions that make, work on, take or return a <code>${esc(name)}</code>, in every module.
          <button class="link-btn" type="button" data-goto-mod="${esc(typeModId)}" data-goto-anchor="${esc(typeModId)}">Back to ${esc(typeModId)}</button></p>
      </div>`;

    const alias = ALSO_TAKES.get(tid);
    const aliasNote = alias ? `
      <p class="rel-alias">A <code>${esc(name)}</code> also takes every <code>${esc(typeLabel(alias))}</code> function by the dot-call.
        <button class="link-btn" type="button" data-open-type="${esc(alias)}">Show the ${relationCount(alias)} for ${esc(typeLabel(alias))} &rarr;</button></p>` : "";

    const total = relationCount(tid);
    metaEl.textContent = `${total} function${total === 1 ? "" : "s"} for ${tid}`;
    listEl.innerHTML =
      renderSymbolCard(t) +
      section("Create", `Called through the type: <code>${esc(name)}(..)</code>, <code>${esc(name)}.make(..)</code>.`, r.create) +
      section("Functions", `The ${esc(name)} comes first: call them as <code>x.f(..)</code>.`, r.fns) +
      section("Hooks", "Operators and protocols it supports: <code>#impl(op::..)</code>, <code>core::fmt</code>, <code>json</code>, iteration.", r.hooks) +
      aliasNote +
      folded("Also takes", `Functions that take a ${esc(name)} after their first parameter.`, r.takes) +
      folded("Returned by", `Functions that give a ${esc(name)} back.`, r.returns) +
      (total ? "" : `<div class="empty-state">No function in std or vendor names <code>${esc(name)}</code>.</div>`);
  }

  // Buttons above the results when the search is a type's name: one per type of that name.
  function typePills(parsed) {
    const word = parsed.text.trim().toLowerCase();
    if (parsed.filters.length || !word || /\s/.test(word)) return "";
    const pills = [];
    for (const tid of typeEntries.keys()) {
      const n = relationCount(tid);
      if (n && typeMatches(tid, word)) {
        pills.push(`<button class="type-pill" type="button" data-open-type="${esc(tid)}">Show ${n} function${n === 1 ? "" : "s"} for <strong>${esc(typeLabel(tid))}</strong> &rarr;</button>`);
      }
    }
    return pills.length ? `<div class="type-pills">${pills.join("")}</div>` : "";
  }

  function openType(tid) {
    if (!typeEntries.has(tid)) return;
    selectedType = tid;
    selectedMod = typeEntries.get(tid).mod.id;
    query = "";
    searchEl.value = "";
    history.pushState(null, "", `${window.location.pathname}#${tid}`);
    renderSidebar();
    renderContent();
    window.scrollTo({ top: 0, behavior: "smooth" });
  }

  function renderContent() {
    if (selectedType) {
      renderTypeView(selectedType);
      return;
    }
    const parsed = parseQuery(query);
    const rawQ = parsed.text.toLowerCase();
    const terms = rawQ ? rawQ.split(/\s+/).filter(Boolean) : [];
    const activeModObj = selectedMod !== "all" ? apiData.modules.find((m) => m.id === selectedMod) : null;

    // Show module banner when viewing a specific module with no active search query
    renderModuleBanner(!query.trim() ? activeModObj : null);

    let matches = [];
    for (let i = 0; i < allEntries.length; i++) {
      const e = allEntries[i];
      if (selectedMod !== "all" && e.mod.id !== selectedMod) continue;
      if (!matchesKind(e.item, selectedKind)) continue;
      if (parsed.filters.length && !passesFilters(e.item, parsed.filters)) continue;
      const sc = scoreEntry(e, terms, rawQ);
      if (sc > 0) matches.push({ e, sc });
    }

    if (rawQ) {
      matches.sort((a, b) => b.sc - a.sc || a.e.item.name.localeCompare(b.e.item.name));
    }

    const total = matches.length;
    const scopeLabel = selectedMod === "all" ? "all modules" : selectedMod;
    metaEl.textContent = `${total} symbol${total === 1 ? "" : "s"} in ${scopeLabel}`;

    const pills = typePills(parsed);
    if (total === 0) {
      listEl.innerHTML = pills + `
        <div class="empty-state">
          <p style="margin:0 0 8px;color:var(--text);font-weight:600">No matching symbols found</p>
          <p style="margin:0;font-size:0.88rem">Try clearing a filter chip, switching to <strong>All Modules</strong>, or searching a shorter name.</p>
        </div>`;
      return;
    }

    const visible = showAllResults ? matches : matches.slice(0, INITIAL_LIMIT);
    let html = pills + visible.map((m) => renderSymbolCard(m.e)).join("");

    if (!showAllResults && total > INITIAL_LIMIT) {
      html += `
        <div style="text-align:center;padding:18px 0">
          <button class="btn btn-ghost" id="show-more-btn" type="button">
            Show all ${total} matching symbols (showing ${INITIAL_LIMIT})
          </button>
        </div>`;
    }

    listEl.innerHTML = html;

    const moreBtn = document.getElementById("show-more-btn");
    if (moreBtn) {
      moreBtn.addEventListener("click", () => {
        showAllResults = true;
        renderContent();
      });
    }

  }

  function updateUrl() {
    const params = new URLSearchParams();
    if (query.trim()) params.set("q", query.trim());
    const qs = params.toString() ? `?${params.toString()}` : "";
    const hash = selectedType ? `#${selectedType}` : selectedMod !== "all" ? `#${selectedMod}` : "";
    history.replaceState(null, "", `${window.location.pathname}${qs}${hash}`);
  }

  function applyInitialRoute() {
    const params = new URLSearchParams(window.location.search);
    const q = params.get("q");
    if (q) {
      query = q;
      searchEl.value = q;
    }

    const hash = decodeURIComponent((window.location.hash || "").replace(/^#/, ""));
    if (!hash) return;

    const typeEntry = typeEntries.get(hash);
    if (typeEntry) {
      selectedType = hash;
      selectedMod = typeEntry.mod.id;
      return;
    }

    // Match exact module id first
    const exactMod = apiData.modules.find((m) => m.id === hash);
    if (exactMod) {
      selectedMod = exactMod.id;
      return;
    }

    // Match module/symbol anchor
    const targetEntry = allEntries.find((e) => e.anchor === hash);
    if (targetEntry) {
      selectedMod = targetEntry.mod.id;
      showAllResults = true;
      setTimeout(() => {
        const el = document.getElementById(targetEntry.anchor);
        if (el) {
          el.classList.add("highlight-target");
          el.scrollIntoView({ behavior: "smooth", block: "center" });
        }
      }, 60);
    }
  }

  // ---- Wire Controls ----
  // Links and copy buttons inside rendered docs, in the banner and in the cards.
  document.addEventListener("click", (ev) => {
    const typeLink = ev.target.closest("[data-open-type], .type-link");
    if (typeLink) {
      if (ev.metaKey || ev.ctrlKey || ev.shiftKey || ev.button !== 0) return;
      ev.preventDefault();
      openType(typeLink.getAttribute("data-open-type") || typeLink.getAttribute("data-type"));
      return;
    }
    const jump = ev.target.closest("[data-jump-mod]");
    if (jump) {
      goTo(jump.getAttribute("data-jump-mod"), null);
      return;
    }
    const copyAnchor = ev.target.closest("[data-copy-anchor]");
    if (copyAnchor) {
      const anchor = copyAnchor.getAttribute("data-copy-anchor");
      const url = `${window.location.origin}${window.location.pathname}#${anchor}`;
      history.replaceState(null, "", `#${anchor}`);
      if (navigator.clipboard) navigator.clipboard.writeText(url).catch(() => {});
      copyAnchor.textContent = "copied";
      setTimeout(() => { copyAnchor.textContent = "#"; }, 1100);
      return;
    }
    const link = ev.target.closest("[data-goto-mod]");
    if (link) {
      if (ev.metaKey || ev.ctrlKey || ev.shiftKey || ev.button !== 0) return;
      ev.preventDefault();
      goTo(link.getAttribute("data-goto-mod"), link.getAttribute("data-goto-anchor"));
      return;
    }
    const copy = ev.target.closest(".doc-copy");
    if (copy) {
      const code = copy.parentElement.querySelector("pre").textContent;
      if (navigator.clipboard) navigator.clipboard.writeText(code).catch(() => {});
      copy.textContent = "copied";
      setTimeout(() => { copy.textContent = "copy"; }, 1100);
    }
  });

  let searchTimer = null;
  searchEl.addEventListener("input", () => {
    clearTimeout(searchTimer);
    searchTimer = setTimeout(() => {
      query = searchEl.value;
      selectedType = null;
      showAllResults = false;
      updateUrl();
      renderContent();
    }, 60);
  });

  mobileSelectEl.addEventListener("change", () => {
    selectedType = null;
    selectedMod = mobileSelectEl.value;
    showAllResults = false;
    updateUrl();
    renderSidebar();
    renderContent();
  });

  chipsEl.querySelectorAll(".chip").forEach((btn) => {
    btn.addEventListener("click", () => {
      selectedKind = btn.getAttribute("data-kind");
      selectedType = null;
      showAllResults = false;
      chipsEl.querySelectorAll(".chip").forEach((b) => b.classList.toggle("active", b === btn));
      renderContent();
    });
  });

  // Keyboard shortcuts: '/' or Cmd/Ctrl+K focuses search, Esc clears
  document.addEventListener("keydown", (ev) => {
    if ((ev.metaKey || ev.ctrlKey) && ev.key.toLowerCase() === "k") {
      ev.preventDefault();
      searchEl.focus();
      searchEl.select();
    } else if (ev.key === "/" && document.activeElement !== searchEl && document.activeElement.tagName !== "INPUT") {
      ev.preventDefault();
      searchEl.focus();
    } else if (ev.key === "Escape" && document.activeElement === searchEl) {
      if (searchEl.value) {
        searchEl.value = "";
        query = "";
        selectedType = null;
        updateUrl();
        renderContent();
      } else {
        searchEl.blur();
      }
    }
  });

  // Back and forward move between type views, which push history.
  window.addEventListener("popstate", () => {
    if (!apiData) return;
    selectedType = null;
    selectedMod = "all";
    query = "";
    searchEl.value = "";
    showAllResults = false;
    applyInitialRoute();
    renderSidebar();
    renderContent();
  });

  // ---- Boot ----
  fetch("data/api.json?v=2")
    .then((r) => {
      if (!r.ok) throw new Error(`HTTP ${r.status}`);
      return r.json();
    })
    .then((data) => {
      apiData = data;
      const ver = document.getElementById("nav-version");
      if (ver && data.version) ver.textContent = "v" + data.version;
      hydrateGithub(data.repo);
      if (footerStampEl) {
        const dt = data.generated_at ? data.generated_at.replace("T", " ").replace("Z", " UTC") : "";
        footerStampEl.innerHTML =
          `Auto-generated from <strong>pomarlang v${esc(data.version)}</strong> &middot; ` +
          `${data.stats.std_modules} std + ${data.stats.vendor_modules} vendor modules &middot; ` +
          `${data.stats.symbols} public symbols` +
          `${data.stats.directives ? ` &middot; ${data.stats.directives} directives` : ""}${dt ? ` &middot; ${esc(dt)}` : ""}`;
      }

      // Flatten searchable index
      allEntries = [];
      for (const mod of data.modules) {
        const anchors = new Map([[mod.id, mod.id]]);
        anchorsByMod.set(mod.id, anchors);
        if (!modsByName.has(mod.name) || (modsByName.get(mod.name).vendor && !mod.vendor)) modsByName.set(mod.name, mod);
        typesByMod.set(mod.id, new Set(mod.items.filter((it) => TYPE_KINDS.has(it.kind)).map((it) => it.name)));
        const seenNames = new Map();
        for (const item of mod.items) {
          const count = seenNames.get(item.name) || 0;
          seenNames.set(item.name, count + 1);
          const anchor = slugId(mod.id, item.name, count);
          if (!anchors.has(item.name)) anchors.set(item.name, anchor);
          const nameLow = item.name.toLowerCase();
          const modLow = mod.id.toLowerCase();
          const modShort = mod.name.toLowerCase();
          const qualLow = `${modShort}::${nameLow}`;
          const cNameLow = (item.c_name || "").toLowerCase();
          const searchText = [
            modLow,
            qualLow,
            nameLow,
            item.signature.toLowerCase(),
            (item.doc || item.summary || "").toLowerCase(),
            (item.panics || "").toLowerCase(),
            (item.cost || "").toLowerCase(),
            cNameLow,
            (item.flags || []).join(" "),
          ].join(" ");
          const entry = { mod, item, anchor, nameLow, modLow, modShort, qualLow, cNameLow, searchText };
          allEntries.push(entry);
          if (TYPE_KINDS.has(item.kind) && !typeEntries.has(`${mod.id}::${item.name}`)) typeEntries.set(`${mod.id}::${item.name}`, entry);
        }
      }
      buildRelations();

      applyInitialRoute();
      renderSidebar();
      renderContent();
    })
    .catch((err) => {
      listEl.innerHTML = `
        <div class="empty-state">
          <p style="margin:0 0 8px;color:var(--coral);font-weight:600">Could not load data/api.json</p>
          <p style="margin:0;font-size:0.88rem">From the pomarlang repo root, run <code>python3 website/scripts/gen_api.py</code> and serve the site over HTTP, or run <code>python3 website/scripts/dev.py</code>, which does both.</p>
          <p style="margin:8px 0 0;font-size:0.8rem;color:var(--text-dim)">${esc(err.message)}</p>
        </div>`;
      metaEl.textContent = "Failed to load";
    });
})();
