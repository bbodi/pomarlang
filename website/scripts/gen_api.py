#!/usr/bin/env python3
"""
Generate website/data/api.json and meta.json from a pomarlang checkout (std/, vendor/, doc/std.md, VERSION).

Zero external dependencies — runs locally, in dev watch mode, or in GitHub Actions
without needing to compile the C compiler first. Mirrors `pomar api`'s exact doc-comment
and signature conventions (see src/apicmd.c).

Usage, from the pomarlang repo root (what .github/workflows/pages.yml runs):
    python3 website/scripts/gen_api.py [.] [--out website/data/api.json] [--repo https://github.com/bbodi/pomarlang]
"""

from __future__ import annotations

import argparse
import datetime
import json
import os
import re
import sys
from pathlib import Path
from typing import Any

OS_SUFFIXES = ("_unix", "_linux", "_android", "_macos", "_windows", "_wasm")
PRELUDE_MODULES = ("std/core", "std/array", "std/map", "std/str", "std/string", "std/mem", "std/op")

MODULE_GROUPS = {
    "std/core": ("Prelude", 0),
    "std/array": ("Prelude", 1),
    "std/map": ("Prelude", 2),
    "std/str": ("Prelude", 3),
    "std/string": ("Prelude", 4),
    "std/mem": ("Prelude", 5),
    "std/op": ("Prelude", 6),
    "std/heap": ("Memory & Iteration", 10),
    "std/iterator": ("Memory & Iteration", 11),
    "std/collections": ("Memory & Iteration", 12),
    "std/utf8": ("Text & Data", 20),
    "std/unicode": ("Text & Data", 21),
    "std/regex": ("Text & Data", 22),
    "std/json": ("Text & Data", 23),
    "std/toml": ("Text & Data", 24),
    "std/bin": ("Text & Data", 25),
    "std/base64": ("Text & Data", 26),
    "std/enc": ("Text & Data", 27),
    "std/gzip": ("Text & Data", 28),
    "std/crypto": ("Crypto & Hashing", 30),
    "std/hash": ("Crypto & Hashing", 31),
    "std/os": ("System & Concurrency", 40),
    "std/path": ("System & Concurrency", 41),
    "std/slashpath": ("System & Concurrency", 42),
    "std/process": ("System & Concurrency", 43),
    "std/flag": ("System & Concurrency", 44),
    "std/time": ("System & Concurrency", 45),
    "std/thread": ("System & Concurrency", 46),
    "std/build": ("System & Concurrency", 47),
    "std/log": ("System & Concurrency", 48),
    "std/net": ("Networking & Web", 50),
    "std/tls": ("Networking & Web", 51),
    "std/http": ("Networking & Web", 52),
    "std/fetch": ("Networking & Web", 53),
    "std/web": ("Networking & Web", 54),
    "std/tui": ("UI & Math", 60),
    "std/tui/extras": ("UI & Math", 61),
    "std/math": ("UI & Math", 62),
    "std/math32": ("UI & Math", 63),
    "std/vecmath": ("UI & Math", 64),
    "std/rand": ("UI & Math", 65),
    "std/prop": ("Testing", 70),
}

DECL_START_RE = re.compile(
    r"^(?:#[a-z_]+(?:\([^)]*\))?\s+)*"
    r"(?:pub\s+)?"
    r"(?:#[a-z_]+(?:\([^)]*\))?\s+)*"
    r"(?:own\s+)?"
    r"(?:extern\s+)?"
    r"(fn|struct|enum|error|let)\b"
)

PUB_DECL_RE = re.compile(
    r"^(?P<prefix>(?:#[a-z_]+(?:\([^)]*\))?\s+)*)"
    r"pub\s+"
    r"(?P<mid>(?:(?:#[a-z_]+(?:\([^)]*\))?|own|extern)\s+)*)"
    r"(?P<kw>fn|struct|enum|error|let)\s+"
    r"(?P<rest>.*)"
)

LINK_RE = re.compile(r'#link\(\s*"([^"]+)"\s*\)')


def strip_line_comment(text: str) -> str:
    """Remove // comment from a single line while respecting string and char literals."""
    out: list[str] = []
    i = 0
    n = len(text)
    while i < n:
        c = text[i]
        if c == '"':
            if text[i : i + 3] == '"""':
                end = text.find('"""', i + 3)
                if end == -1:
                    out.append(text[i:])
                    break
                out.append(text[i : end + 3])
                i = end + 3
                continue
            j = i + 1
            while j < n and text[j] != '"':
                if text[j] == "\\" and j + 1 < n:
                    j += 2
                else:
                    j += 1
            out.append(text[i : min(j + 1, n)])
            i = j + 1
            continue
        if c == "'" and i > 0 and text[i - 1] == "c":
            j = i + 1
            while j < n and text[j] != "'":
                if text[j] == "\\" and j + 1 < n:
                    j += 2
                else:
                    j += 1
            out.append(text[i : min(j + 1, n)])
            i = j + 1
            continue
        if c == "/" and i + 1 < n and text[i + 1] == "/":
            break
        out.append(c)
        i += 1
    return "".join(out)


def flatten_ws(text: str) -> str:
    """Collapse whitespace outside string/char literals into single spaces."""
    parts: list[str] = []
    i = 0
    n = len(text)
    pending_space = False
    while i < n:
        c = text[i]
        if c == "/" and i + 1 < n and text[i + 1] == "/":
            while i < n and text[i] != "\n":
                i += 1
            pending_space = True
            continue
        if c in " \t\r\n":
            pending_space = True
            i += 1
            continue
        if pending_space and parts:
            parts.append(" ")
        pending_space = False
        if c == '"':
            if text[i : i + 3] == '"""':
                end = text.find('"""', i + 3)
                end = end + 3 if end != -1 else n
                parts.append(text[i:end])
                i = end
                continue
            j = i + 1
            while j < n and text[j] != '"' and text[j] != "\n":
                j += 2 if text[j] == "\\" and j + 1 < n else 1
            end = min(j + 1, n)
            parts.append(text[i:end])
            i = end
            continue
        if c == "'" and i > 0 and text[i - 1] == "c":
            j = i + 1
            while j < n and text[j] != "'" and text[j] != "\n":
                j += 2 if text[j] == "\\" and j + 1 < n else 1
            end = min(j + 1, n)
            parts.append(text[i:end])
            i = end
            continue
        parts.append(c)
        i += 1
    s = "".join(parts)
    s = re.sub(r"\(\s+", "(", s)
    s = re.sub(r"\s+\)", ")", s)
    s = re.sub(r"\[\s+", "[", s)
    s = re.sub(r"\s+\]", "]", s)
    s = re.sub(r",\s*\)", ")", s)
    s = re.sub(r",\s*\]", "]", s)
    return s.strip()


def bracket_delta(line: str) -> int:
    """Net ()[]{} depth change on a line, ignoring comments and string/char literals."""
    code = strip_line_comment(line)
    depth = 0
    i = 0
    n = len(code)
    while i < n:
        c = code[i]
        if c == '"':
            j = i + 1
            while j < n and code[j] != '"':
                j += 2 if code[j] == "\\" and j + 1 < n else 1
            i = j + 1
            continue
        if c == "'" and i > 0 and code[i - 1] == "c":
            j = i + 1
            while j < n and code[j] != "'":
                j += 2 if code[j] == "\\" and j + 1 < n else 1
            i = j + 1
            continue
        if c in "([{":
            depth += 1
        elif c in ")]}":
            depth -= 1
        i += 1
    return depth


def is_comment_line(line: str) -> bool:
    return line.lstrip(" \t").startswith("//")


def is_decl_line(line: str) -> bool:
    return bool(DECL_START_RE.match(line.lstrip(" \t")))


def is_oneline_decl(line: str) -> bool:
    return is_decl_line(line) and bracket_delta(line) == 0


def extract_doc_at(lines: list[str], idx: int) -> list[str]:
    """Mirror src/apicmd.c doc_at: // lines right above idx, or inherited from a run of one-line decls."""
    cur = idx
    while True:
        first = cur
        while first > 0 and is_comment_line(lines[first - 1]):
            first -= 1
        if first < cur:
            out: list[str] = []
            for k in range(first, cur):
                raw = lines[k].lstrip(" \t")[2:]
                if raw.startswith(" "):
                    raw = raw[1:]
                out.append(raw.rstrip())
            return out
        if cur > 0 and is_oneline_decl(lines[cur - 1]):
            cur -= 1
            continue
        return []


def extract_module_doc(lines: list[str]) -> list[str]:
    """Comment block at top of file, unless immediately followed by a declaration."""
    end = 0
    while end < len(lines) and is_comment_line(lines[end]):
        end += 1
    if end == 0:
        return []
    if end < len(lines) and is_decl_line(lines[end]):
        return []
    out: list[str] = []
    for k in range(end):
        raw = lines[k].lstrip(" \t")[2:]
        if raw.startswith(" "):
            raw = raw[1:]
        out.append(raw.rstrip())
    return out


def first_sentence(doc_lines: list[str]) -> str:
    prose: list[str] = []
    for line in doc_lines:
        if line.startswith("panics:") or line.startswith("cost:"):
            continue
        if not line.strip():
            if prose:
                break
            continue
        prose.append(line.strip())
    text = " ".join(prose)
    if not text:
        return ""
    for i, ch in enumerate(text):
        if ch != ".":
            continue
        if i + 1 < len(text) and text[i + 1] != " ":
            continue
        if i > 0 and text[i - 1] == ".":
            continue
        word_start = text.rfind(" ", 0, i) + 1
        word = text[word_start:i]
        if word in ("e.g", "i.e", "vs"):
            continue
        return text[: i + 1]
    return text


def parse_doc_parts(doc_lines: list[str]) -> dict[str, Any]:
    panics: list[str] = []
    costs: list[str] = []
    prose_lines: list[str] = []
    for line in doc_lines:
        if line.startswith("panics:"):
            panics.append(line[len("panics:") :].strip())
        elif line.startswith("cost:"):
            costs.append(line[len("cost:") :].strip())
        else:
            prose_lines.append(line)
    # Trim trailing blank lines in prose
    while prose_lines and not prose_lines[-1].strip():
        prose_lines.pop()
    return {
        "summary": first_sentence(doc_lines),
        "doc": "\n".join(prose_lines).strip(),
        "panics": "; ".join(panics),
        "cost": "; ".join(costs),
    }


def extract_body_fields(body_text: str, kw: str) -> str:
    """Format struct pub fields (hiding private as '..') or enum/error members on one line."""
    # Split top-level comma/newline items inside { ... }
    items: list[str] = []
    buf: list[str] = []
    depth = 0
    i = 0
    n = len(body_text)
    while i < n:
        c = body_text[i]
        if c == "/" and i + 1 < n and body_text[i + 1] == "/":
            while i < n and body_text[i] != "\n":
                i += 1
            continue
        if c == '"':
            j = i + 1
            while j < n and body_text[j] != '"' and body_text[j] != "\n":
                j += 2 if body_text[j] == "\\" and j + 1 < n else 1
            buf.append(body_text[i : min(j + 1, n)])
            i = j + 1
            continue
        if c in "([{":
            depth += 1
            buf.append(c)
        elif c in ")]}":
            depth -= 1
            buf.append(c)
        elif depth == 0 and c in ",\n":
            chunk = flatten_ws("".join(buf))
            if chunk:
                items.append(chunk)
            buf = []
        else:
            buf.append(c)
        i += 1
    chunk = flatten_ws("".join(buf))
    if chunk:
        items.append(chunk)

    shown: list[str] = []
    hidden = False
    for it in items:
        if kw == "struct":
            if it.startswith("pub "):
                shown.append(it[4:].strip())
            else:
                hidden = True
        else:
            shown.append(it)
    if hidden:
        shown.append("..")
    if not shown:
        return "{}"
    return "{ " + ", ".join(shown) + " }"


def extract_decl_name(kw: str, rest: str) -> str:
    if kw == "fn":
        # Handles: Type.name[T](...), Type(...), name[T](...)
        m = re.match(r"([A-Za-z_][A-Za-z0-9_]*(?:\.[A-Za-z_][A-Za-z0-9_]*)?)", rest)
        return m.group(1) if m else rest.split("(")[0].strip()
    m = re.match(r"([A-Za-z_][A-Za-z0-9_]*)", rest)
    return m.group(1) if m else rest.split()[0]


def parse_file_decls(path: Path, rel_file: str, os_tag: str | None) -> tuple[list[str], list[dict[str, Any]]]:
    text = path.read_text(encoding="utf-8", errors="replace")
    lines = text.splitlines()
    mod_doc = extract_module_doc(lines)

    items: list[dict[str, Any]] = []
    depth = 0
    in_raw_str = False
    i = 0
    n = len(lines)

    while i < n:
        line = lines[i]
        stripped = line.lstrip(" \t")

        # Track raw triple-quoted strings spanning lines
        if in_raw_str:
            if '"""' in line:
                if line.count('"""') % 2 == 1:
                    in_raw_str = False
            i += 1
            continue

        if depth == 0:
            m = PUB_DECL_RE.match(stripped)
            if m:
                start_line = i + 1
                kw = m.group("kw")
                prefix = m.group("prefix") or ""
                mid = m.group("mid") or ""
                rest = m.group("rest") or ""
                full_attrs = prefix + " " + mid

                # Gather the complete header (and body for struct/enum/error)
                sig_lines: list[str] = [stripped]
                j = i
                cur_depth = bracket_delta(stripped)

                # For fn: stop once we have the header before '{' at depth 0
                if kw == "fn":
                    # Find opening '{' outside ()[] or end of multi-line header
                    header_buf: list[str] = []
                    p_depth = 0
                    found_body = False
                    k = i
                    while k < n:
                        code = strip_line_comment(lines[k])
                        seg: list[str] = []
                        ci = 0
                        cn = len(code)
                        while ci < cn:
                            ch = code[ci]
                            if ch == '"':
                                q = ci + 1
                                while q < cn and code[q] != '"':
                                    q += 2 if code[q] == "\\" and q + 1 < cn else 1
                                seg.append(code[ci : min(q + 1, cn)])
                                ci = q + 1
                                continue
                            if ch in "([":
                                p_depth += 1
                                seg.append(ch)
                            elif ch in ")]":
                                p_depth -= 1
                                seg.append(ch)
                            elif ch == "{" and p_depth <= 0:
                                found_body = True
                                break
                            else:
                                seg.append(ch)
                            ci += 1
                        header_buf.append("".join(seg))
                        if found_body:
                            break
                        if p_depth <= 0 and k >= i:
                            # If next non-empty token is not continuation of signature
                            joined = flatten_ws(" ".join(header_buf))
                            if ")" in joined and not joined.endswith("->") and not joined.endswith(","):
                                break
                        k += 1
                    signature = flatten_ws(" ".join(header_buf))
                elif kw in ("struct", "enum", "error"):
                    # Collect until closing '}' if it has a brace body, else single line
                    code0 = strip_line_comment(stripped)
                    if "{" in code0:
                        block_lines = [code0]
                        b_depth = bracket_delta(code0)
                        k = i + 1
                        while b_depth > 0 and k < n:
                            c_line = strip_line_comment(lines[k])
                            block_lines.append(c_line)
                            b_depth += bracket_delta(c_line)
                            k += 1
                        whole = "\n".join(block_lines)
                        brace_at = whole.find("{")
                        end_brace = whole.rfind("}")
                        head = flatten_ws(whole[:brace_at])
                        body_inner = whole[brace_at + 1 : end_brace] if end_brace > brace_at else ""
                        signature = f"{head} {extract_body_fields(body_inner, kw)}"
                    else:
                        signature = flatten_ws(code0)
                else:
                    # pub let
                    code0 = strip_line_comment(stripped)
                    if "=" in code0:
                        lhs, rhs = code0.split("=", 1)
                        rhs_flat = flatten_ws(rhs)
                        if len(rhs_flat) > 64 or rhs_flat.startswith("[") or rhs_flat.startswith("{"):
                            signature = flatten_ws(lhs)
                        else:
                            signature = flatten_ws(code0)
                    else:
                        signature = flatten_ws(code0)

                name = extract_decl_name(kw, rest)
                link_m = LINK_RE.search(full_attrs)
                c_symbol = link_m.group(1) if link_m else ""

                doc_lines = extract_doc_at(lines, i)
                doc_parts = parse_doc_parts(doc_lines)
                if not doc_parts["summary"] and "extern" in mid and c_symbol:
                    doc_parts["summary"] = f"C binding for {c_symbol}."

                # Kind classification
                if kw == "fn":
                    kind = "extern" if "extern" in mid else "fn"
                elif kw == "let":
                    kind = "const"
                elif kw == "error":
                    kind = "error"
                else:
                    kind = kw  # struct, enum

                flags: list[str] = []
                if "own" in mid.split():
                    flags.append("own")
                if "#alloc" in full_attrs:
                    flags.append("alloc")
                if "#unsafe" in full_attrs:
                    flags.append("unsafe")
                if "#builtin" in full_attrs:
                    flags.append("builtin")
                if "extern" in mid.split():
                    flags.append("extern")
                if "#packed" in full_attrs:
                    flags.append("packed")

                # Clean leading #link(...) from display signature for readability
                display_sig = re.sub(r'^#link\("[^"]+"\)\s*', "", signature)
                display_sig = re.sub(r"^pub\s+", "", display_sig)

                items.append(
                    {
                        "name": name,
                        "kind": kind,
                        "signature": display_sig,
                        "summary": doc_parts["summary"],
                        "doc": doc_parts["doc"],
                        "panics": doc_parts["panics"],
                        "cost": doc_parts["cost"],
                        "flags": flags,
                        "c_name": c_symbol,
                        "file": rel_file,
                        "line": start_line,
                        "os": os_tag,
                    }
                )

        # Advance brace depth and raw string state
        code_no_comment = strip_line_comment(line)
        if code_no_comment.count('"""') % 2 == 1:
            in_raw_str = True
        depth = max(0, depth + bracket_delta(line))
        i += 1

    return mod_doc, items


def split_os_stem(stem: str) -> tuple[str, str | None]:
    for suf in OS_SUFFIXES:
        if stem.endswith(suf):
            return stem[: -len(suf)], suf[1:]
    return stem, None


def parse_std_md_sections(std_md_path: Path) -> dict[str, str]:
    """Extract concise idiom/overview paragraphs per module heading from doc/std.md."""
    if not std_md_path.exists():
        return {}
    text = std_md_path.read_text(encoding="utf-8", errors="replace")
    sections: dict[str, str] = {}
    current_mods: list[str] = []
    buf: list[str] = []

    def flush() -> None:
        if not current_mods:
            return
        # The whole section, code fences too: the site renders it as Markdown.
        prose = re.sub(r"\n{3,}", "\n\n", "\n".join(buf).strip())
        if prose:
            for mod in current_mods:
                sections[mod] = prose

    for line in text.splitlines():
        if line.startswith("## "):
            flush()
            heading = line[3:].strip()
            buf = []
            found = re.findall(r"std/[a-z0-9_]+(?:/[a-z0-9_]+)*", heading)
            if not found and heading == "Str":
                found = ["std/str"]
            current_mods = found
        else:
            buf.append(line)
    flush()
    return sections


SEE_LINK_RE = re.compile(r"\[([^\]]+)\]\(([^)]+)\)")


def parse_directives(md_path: Path) -> dict[str, Any] | None:
    """doc/directives.md as one pseudo-module: each `### #name` an item, its first code block the form,
    its `See:` line the spec links, the `## ` heading above it the topic."""
    if not md_path.exists():
        return None
    rel_file = "doc/directives.md"
    text = re.sub(r"<!--.*?-->\n?", "", md_path.read_text(encoding="utf-8"), flags=re.S)
    intro: list[str] = []
    items: list[dict[str, Any]] = []
    topic = ""
    current: dict[str, Any] | None = None
    body: list[str] = []
    form = "before"  # the item's first code block: before, inside, done
    in_fence = False

    def flush() -> None:
        if current is None:
            return
        current["doc"] = re.sub(r"\n{3,}", "\n\n", "\n".join(body).strip())
        current["summary"] = first_sentence(current["doc"].splitlines())
        items.append(current)

    for lineno, line in enumerate(text.splitlines(), 1):
        fence = line.startswith("```")
        if current is not None and form != "done":
            if fence:
                form = "inside" if form == "before" else "done"
            elif form == "inside":
                current["signature"] = line.strip()
            continue
        if fence:
            in_fence = not in_fence
        if not in_fence and line.startswith("## "):
            flush()
            current = None
            topic = line[3:].strip()
        elif not in_fence and line.startswith("### "):
            flush()
            current = {"name": line[4:].strip(), "kind": "directive", "signature": "", "topic": topic,
                       "file": rel_file, "line": lineno}
            body = []
            form = "before"
        elif current is None:
            if not topic and not line.startswith("# "):
                intro.append(line)
        elif not in_fence and line.startswith("See:"):
            current["see"] = [{"text": t, "path": "doc/" + p} for t, p in SEE_LINK_RE.findall(line)]
        else:
            body.append(line)
    flush()

    doc = "\n".join(intro).strip()
    return {
        "id": "directives",
        "name": "directives",
        "group": "Language",
        "group_order": -10,
        "prelude": False,
        "vendor": False,
        "directives": True,
        "summary": first_sentence(doc.splitlines()),
        "doc": doc,
        "notes": "",
        "files": [rel_file],
        "items": items,
    }


def discover_modules(root: Path, base_name: str) -> dict[str, list[tuple[Path, str, str | None]]]:
    """Group .pmr files into logical modules (merging OS-suffixed siblings)."""
    base_dir = root / base_name
    if not base_dir.exists():
        return {}

    modules: dict[str, list[tuple[Path, str, str | None]]] = {}
    for p in sorted(base_dir.rglob("*.pmr")):
        rel_parts = p.relative_to(base_dir).parts
        # Skip C source subdirs, testdata, hidden dirs, and _test files
        if any(part.startswith(".") or part.startswith("_") or part in ("c", "testdata", "bearssl") for part in rel_parts):
            continue
        if p.stem.endswith("_test"):
            continue

        stem, os_tag = split_os_stem(p.stem)
        parent_parts = rel_parts[:-1]
        # Folder module: when dir/dir.pmr exists, every .pmr in dir/ belongs to module dir
        is_folder_mod = bool(parent_parts) and (p.parent / f"{parent_parts[-1]}.pmr").is_file()
        if is_folder_mod:
            mod_id = "/".join((base_name, *parent_parts))
        else:
            mod_id = "/".join((base_name, *parent_parts, stem))

        rel_file = str(p.relative_to(root)).replace(os.sep, "/")
        modules.setdefault(mod_id, []).append((p, rel_file, os_tag))

    return modules


# ---- How each function relates to the types it names ----
# Pomar has no methods: a type's operations are plain functions spread over its module and others.
# Every fn row gets the qualified ids ("std/os::File") of the types it makes (ctor), takes first
# (recv, the x of x.f()), takes later (takes) and gives back (returns), its #impl hook and the
# type that hook serves (hook_for).

TYPE_KINDS = ("struct", "enum", "error")
TYPE_REF_RE = re.compile(r"(?<![A-Za-z0-9_])(?:([a-z_][a-z0-9_]*)::)?([A-Z][A-Za-z0-9_]*)\b")
BUILTIN_CTORS = ("with_cap", "with_len", "from_ptr", "make")
SLICE_ID = "std/array::Slice"
ALLOCATOR_ID = "std/mem::Allocator"


def split_top(text: str, sep: str) -> list[str]:
    """Split on sep outside ()[]{} and string literals."""
    parts: list[str] = []
    depth = 0
    start = 0
    i = 0
    while i < len(text):
        c = text[i]
        if c == '"':
            j = i + 1
            while j < len(text) and text[j] != '"':
                j += 2 if text[j] == "\\" else 1
            i = j + 1
            continue
        if c in "([{":
            depth += 1
        elif c in ")]}":
            depth -= 1
        elif depth == 0 and text.startswith(sep, i):
            parts.append(text[start:i])
            start = i + len(sep)
            i = start
            continue
        i += 1
    parts.append(text[start:])
    return [p.strip() for p in parts if p.strip()]


def parse_fn_signature(sig: str) -> dict[str, Any] | None:
    """Pieces of a fn signature: hook, name, generic names, parameter types, return type."""
    rest = sig
    hook = ""
    while rest.startswith("#") or rest.startswith("extern ") or rest.startswith("own "):
        m = re.match(r"#impl\(([^)]*)\)\s*", rest)
        if m:
            hook = m.group(1).strip()
            rest = rest[m.end() :]
            continue
        m = re.match(r"(?:#[a-z_]+(?:\([^)]*\))?|extern|own)\s+", rest)
        if not m:
            return None
        rest = rest[m.end() :]
    m = re.match(r"fn\s+([A-Za-z_][A-Za-z0-9_]*(?:\.[A-Za-z_][A-Za-z0-9_]*)?)", rest)
    if not m:
        return None
    name = m.group(1)
    rest = rest[m.end() :]
    generics: set[str] = set()
    if rest.startswith("["):
        close = rest.find("]")
        # [plain T, m]: the name is the last word
        generics = {g.split()[-1] for g in rest[1:close].split(",") if g.strip()}
        rest = rest[close + 1 :]
    if not rest.startswith("("):
        return None
    depth = 0
    for i, c in enumerate(rest):
        depth += c in "([{"
        depth -= c in ")]}"
        if depth == 0:
            break
    params: list[str | None] = []
    for p in split_top(rest[1:i], ","):
        decl = split_top(p, "=")[0]
        _, colon, ty = decl.partition(":")
        ty = ty.strip()
        # A block or a function pointer: its inner types are not what the function takes.
        params.append(None if not colon or ty.startswith("#block") or ty.startswith("*fn") else ty)
    ret = rest[i + 1 :].strip()
    ret = ret[2:].strip() if ret.startswith("->") else ""
    return {"hook": hook, "name": name, "generics": generics, "params": params, "ret": ret}


class TypeIndex:
    """Resolves the type names a module's signatures use to qualified ids."""

    def __init__(self, modules: list[dict[str, Any]]) -> None:
        self.types: dict[str, set[str]] = {}
        self.by_short: dict[str, str] = {}
        for m in modules:
            self.types[m["id"]] = {it["name"] for it in m["items"] if it["kind"] in TYPE_KINDS}
            short = m["name"]
            # std wins over a vendor module of the same short name
            if short not in self.by_short or (self.by_short[short].startswith("vendor/") and not m["vendor"]):
                self.by_short[short] = m["id"]

    def resolve(self, mod_id: str, qual: str | None, name: str, generics: set[str]) -> str | None:
        if qual:
            owner = self.by_short.get(qual)
            return f"{owner}::{name}" if owner and name in self.types.get(owner, ()) else None
        if name in generics:
            return None
        if name in self.types.get(mod_id, ()):
            return f"{mod_id}::{name}"
        for p in PRELUDE_MODULES:
            if name in self.types.get(p, ()):
                return f"{p}::{name}"
        return None

    def refs(self, mod_id: str, text: str, generics: set[str]) -> list[str]:
        out: list[str] = []
        for m in TYPE_REF_RE.finditer(text):
            tid = self.resolve(mod_id, m.group(1), m.group(2), generics)
            if tid and tid not in out:
                out.append(tid)
        if re.search(r"(?<![\]0-9A-Za-z_])\[\]", text) and SLICE_ID not in out:
            out.append(SLICE_ID)
        return out

    def receiver(self, mod_id: str, ty: str, generics: set[str]) -> str | None:
        """The named type of a first parameter, through own, ?, *, *mut, *m; []T is a Slice."""
        t = ty
        while True:
            m = re.match(r"(?:own\s+|\?|\*mut\s+|\*([a-z_][a-z0-9_]*)\s+|\*)", t)
            if not m:
                break
            if m.group(1) and m.group(1) not in generics:
                t = t[1:]  # *u8 x: only the pointer, the word is the type
                continue
            t = t[m.end() :]
        if t.startswith("[]"):
            return SLICE_ID
        m = TYPE_REF_RE.match(t)
        return self.resolve(mod_id, m.group(1), m.group(2), generics) if m else None


def add_type_links(modules: list[dict[str, Any]]) -> None:
    index = TypeIndex(modules)
    for mod in modules:
        mod_id = mod["id"]
        for row in mod["items"]:
            if row["kind"] not in ("fn", "extern") or "#decl" in row["signature"]:
                continue
            sig = parse_fn_signature(row["signature"])
            if not sig:
                continue
            gen = sig["generics"]
            params = sig["params"]
            recv = index.receiver(mod_id, params[0], gen) if params and params[0] else None
            takes: list[str] = []
            for p in params[1:]:
                for tid in index.refs(mod_id, p, gen) if p else []:
                    if tid not in takes:
                        takes.append(tid)
            returns = index.refs(mod_id, sig["ret"], gen)

            ctor = None
            name = sig["name"]
            if "." in name:
                ctor = index.resolve(mod_id, None, name.split(".")[0], gen)
            elif name[0].isupper():
                ctor = index.resolve(mod_id, None, name, gen)
            elif name in BUILTIN_CTORS and "builtin" in row.get("flags", ()) and returns:
                # Array[T].with_cap: a #builtin that makes a type of this module that no parameter has
                made = returns[0]
                if made.startswith(mod_id + "::") and made != recv and made not in takes:
                    ctor = made
            # A constructor is called through its type, never as x.f(); and an allocator passed first is
            # where the function allocates, not what it works on, outside std/mem itself.
            if recv and (ctor or (recv == ALLOCATOR_ID and mod_id != "std/mem")):
                if recv not in takes:
                    takes.insert(0, recv)
                recv = None
            if ctor:
                row["ctor"] = ctor
            if recv:
                row["recv"] = recv
            if takes:
                row["takes"] = takes
            if returns:
                row["returns"] = returns
            if sig["hook"]:
                row["hook"] = sig["hook"]
                # the type the hook is for: what from_json makes on success (int | JsonError: none), else the receiver
                if sig["hook"] == "json::from_json":
                    made = split_top(sig["ret"], "|")
                    target = index.receiver(mod_id, made[0], gen) if made else None
                else:
                    target = recv
                if target:
                    row["hook_for"] = target


def build_api(pomar_root: Path, repo_url: str) -> dict[str, Any]:
    version_file = pomar_root / "VERSION"
    version = version_file.read_text(encoding="utf-8").strip() if version_file.exists() else "0.1.0"
    std_notes = parse_std_md_sections(pomar_root / "doc" / "std.md")

    raw_modules: dict[str, list[tuple[Path, str, str | None]]] = {}
    raw_modules.update(discover_modules(pomar_root, "std"))
    raw_modules.update(discover_modules(pomar_root, "vendor"))

    modules_out: list[dict[str, Any]] = []
    total_symbols = 0

    for mod_id, files in raw_modules.items():
        # Put folder-module root file (dir/dir.pmr) first, then non-OS files, then OS-specific files
        short_name = mod_id.split("/")[-1]
        files.sort(key=lambda t: (0 if t[0].stem == short_name else 1, 0 if t[2] is None else 1, t[1]))
        mod_doc_lines: list[str] = []
        merged_items: list[dict[str, Any]] = []
        seen_keys: dict[tuple[str, str], dict[str, Any]] = {}

        for path, rel_file, os_tag in files:
            doc_lines, decls = parse_file_decls(path, rel_file, os_tag)
            if not mod_doc_lines and doc_lines and os_tag is None:
                mod_doc_lines = doc_lines
            for item in decls:
                # Merge identical pub decls across OS files (e.g. os_linux + os_macos)
                dedup_key = (item["name"], item["signature"])
                if dedup_key in seen_keys:
                    existing = seen_keys[dedup_key]
                    if os_tag and os_tag not in existing["oses"]:
                        existing["oses"].append(os_tag)
                    continue
                item["oses"] = [os_tag] if os_tag else []
                del item["os"]
                seen_keys[dedup_key] = item
                merged_items.append(item)

        if not merged_items and not mod_doc_lines:
            continue

        summary = first_sentence(mod_doc_lines)
        short_name = mod_id.split("/")[-1]
        if summary.lower().startswith(f"{short_name}: "):
            summary = summary[len(short_name) + 2 :]
        full_doc = "\n".join(mod_doc_lines).strip()

        is_vendor = mod_id.startswith("vendor/")
        is_prelude = mod_id in PRELUDE_MODULES
        if is_vendor:
            group_name, group_order = ("Vendor C Bindings", 90)
        else:
            group_name, group_order = MODULE_GROUPS.get(mod_id, ("Standard Library", 60))

        compact_items: list[dict[str, Any]] = []
        for it in merged_items:
            row: dict[str, Any] = {
                "name": it["name"],
                "kind": it["kind"],
                "signature": it["signature"],
                "file": it["file"],
                "line": it["line"],
            }
            if it["summary"]:
                row["summary"] = it["summary"]
            if it["doc"] and it["doc"] != it["summary"]:
                row["doc"] = it["doc"]
            if it["panics"]:
                row["panics"] = it["panics"]
            if it["cost"]:
                row["cost"] = it["cost"]
            if it["flags"]:
                row["flags"] = it["flags"]
            if it["c_name"]:
                row["c_name"] = it["c_name"]
            if it["oses"]:
                row["oses"] = it["oses"]
            compact_items.append(row)

        modules_out.append(
            {
                "id": mod_id,
                "name": short_name,
                "group": group_name,
                "group_order": group_order,
                "prelude": is_prelude,
                "vendor": is_vendor,
                "summary": summary or (std_notes.get(mod_id, "").split(".")[0] + "." if mod_id in std_notes else ""),
                "doc": full_doc,
                "notes": std_notes.get(mod_id, ""),
                "files": [rel for _, rel, _ in files],
                "items": compact_items,
            }
        )
        total_symbols += len(compact_items)

    modules_out.sort(key=lambda m: (m["group_order"], m["id"]))
    add_type_links(modules_out)
    # After the type links: a directive's form is not a signature to resolve.
    directives = parse_directives(pomar_root / "doc" / "directives.md")
    if directives:
        modules_out.insert(0, directives)

    return {
        "version": version,
        "repo": repo_url.rstrip("/"),
        "generated_at": datetime.datetime.now(datetime.timezone.utc).strftime("%Y-%m-%dT%H:%M:%SZ"),
        "stats": {
            "modules": len(modules_out) - bool(directives),
            "std_modules": sum(1 for m in modules_out if not m["vendor"]) - bool(directives),
            "vendor_modules": sum(1 for m in modules_out if m["vendor"]),
            "symbols": total_symbols,
            "directives": len(directives["items"]) if directives else 0,
        },
        "modules": modules_out,
    }


def main() -> int:
    ap = argparse.ArgumentParser(description="Generate searchable API JSON for pomarlang.")
    ap.add_argument(
        "pomar_dir",
        nargs="?",
        default=str(Path(__file__).resolve().parent.parent.parent),
        help="Path to the pomarlang repository (default: repo root)",
    )
    ap.add_argument(
        "--out",
        default=str(Path(__file__).resolve().parent.parent / "data" / "api.json"),
        help="Output JSON file path (default: website/data/api.json)",
    )
    ap.add_argument(
        "--repo",
        default=os.environ.get("POMAR_REPO_URL", "https://github.com/bbodi/pomarlang"),
        help="GitHub repository URL for source links",
    )
    args = ap.parse_args()

    pomar_root = Path(args.pomar_dir).resolve()
    if not (pomar_root / "std").is_dir():
        print(f"error: could not find std/ under {pomar_root}", file=sys.stderr)
        return 1

    data = build_api(pomar_root, args.repo)
    out_path = Path(args.out).resolve()
    out_path.parent.mkdir(parents=True, exist_ok=True)
    tmp_path = out_path.with_suffix(".json.tmp")
    tmp_path.write_text(json.dumps(data, separators=(",", ":"), ensure_ascii=False) + "\n", encoding="utf-8")
    tmp_path.replace(out_path)

    # Also write tiny meta.json (~300 bytes) so the landing page never downloads the full symbol index
    meta = {
        "version": data["version"],
        "repo": data["repo"],
        "generated_at": data["generated_at"],
        "stats": data["stats"],
    }
    meta_path = out_path.parent / "meta.json"
    meta_tmp = meta_path.with_suffix(".json.tmp")
    meta_tmp.write_text(json.dumps(meta, separators=(",", ":"), ensure_ascii=False) + "\n", encoding="utf-8")
    meta_tmp.replace(meta_path)

    st = data["stats"]
    print(
        f"generated {out_path} — pomarlang v{data['version']}: "
        f"{st['std_modules']} std + {st['vendor_modules']} vendor modules, {st['symbols']} public symbols"
    )
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
