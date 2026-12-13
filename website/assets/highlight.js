/**
 * Lightweight Pomarlang tokenizer & syntax highlighter.
 * Respects Pomar's lexical rules:
 *  - CamelCase (or single cap + digits) = type / variant
 *  - ALL_CAPS (>= 2 capitals, no lowercase) = constant
 *  - #directive = compile-time / unchecked / effect directive
 *  - Distinct semantic classes for own, mut/&mut, set, orelse, #alloc, #unsafe
 */
(function (global) {
  "use strict";

  const KEYWORDS = new Set([
    "fn", "let", "if", "then", "else", "as", "loop", "while", "for", "in",
    "break", "continue", "return", "struct", "enum", "error", "import",
    "pub", "extern", "and", "or", "not", "true", "false", "use", "plain"
  ]);

  const PRIMITIVE_TYPES = new Set([
    "int", "uint", "usize", "isize", "i8", "i16", "i32", "i64",
    "u8", "u16", "u32", "u64", "f32", "f64", "bool", "Nothing", "Never"
  ]);

  const VALUE_WORDS = new Set(["none", "some", "ok", "ro"]);

  function esc(s) {
    return s
      .replace(/&/g, "&amp;")
      .replace(/</g, "&lt;")
      .replace(/>/g, "&gt;")
      .replace(/"/g, "&quot;");
  }

  function isIdentStart(ch) {
    return (ch >= "a" && ch <= "z") || (ch >= "A" && ch <= "Z") || ch === "_";
  }

  function isIdentChar(ch) {
    return isIdentStart(ch) || (ch >= "0" && ch <= "9");
  }

  function isAllCapsConst(word) {
    let caps = 0;
    for (let i = 0; i < word.length; i++) {
      const c = word[i];
      if (c >= "a" && c <= "z") return false;
      if (c >= "A" && c <= "Z") caps++;
    }
    return caps >= 2;
  }

  function isTypeIdent(word) {
    if (PRIMITIVE_TYPES.has(word)) return true;
    const c0 = word[0];
    if (c0 >= "A" && c0 <= "Z") {
      return !isAllCapsConst(word);
    }
    return false;
  }

  function span(cls, text, group) {
    const g = group ? ` data-sem="${group}"` : "";
    return `<span class="${cls}"${g}>${esc(text)}</span>`;
  }

  function highlightString(raw) {
    // Highlight ${...} interpolation segments inside normal string literals
    let out = "";
    let i = 0;
    const n = raw.length;
    let buf = "";
    const flush = () => {
      if (buf) {
        out += span("tok-str", buf);
        buf = "";
      }
    };
    while (i < n) {
      if (raw[i] === "\\" && i + 1 < n) {
        buf += raw[i] + raw[i + 1];
        i += 2;
        continue;
      }
      if (raw[i] === "$" && raw[i + 1] === "{") {
        flush();
        let depth = 1;
        let j = i + 2;
        while (j < n && depth > 0) {
          if (raw[j] === "{") depth++;
          else if (raw[j] === "}") depth--;
          j++;
        }
        const inner = raw.slice(i + 2, j - 1);
        out += span("tok-interp", "${") + highlightPomar(inner) + span("tok-interp", "}");
        i = j;
        continue;
      }
      buf += raw[i];
      i++;
    }
    flush();
    return out;
  }

  // Whether the word at i names an enum variant: right after the { or a , of a brace body, where a
  // struct has a field name and an enum a variant (Kind { Null, String, Array }).
  function isVariantName(code, i) {
    let j = i - 1;
    while (j >= 0 && code[j] === " ") j--;
    if (j < 0 || (code[j] !== "{" && code[j] !== ",")) return false;
    let depth = 0;
    for (let k = j; k >= 0; k--) {
      const c = code[k];
      if (c === ")" || c === "]" || c === "}") depth++;
      else if (c === "(" || c === "[" || c === "{") {
        if (depth === 0) return c === "{";
        depth--;
      }
    }
    return false;
  }

  // typeLink(qualifier, name), when given, returns the id of the type a name in the code stands for, or
  // null: such a name becomes a link that carries the id in data-type.
  function highlightPomar(code, typeLink) {
    let out = "";
    let i = 0;
    const n = code.length;

    while (i < n) {
      const c = code[i];

      // Line comment
      if (c === "/" && code[i + 1] === "/") {
        let j = i + 2;
        while (j < n && code[j] !== "\n") j++;
        out += span("tok-com", code.slice(i, j));
        i = j;
        continue;
      }

      // Raw string """..."""
      if (c === '"' && code[i + 1] === '"' && code[i + 2] === '"') {
        const end = code.indexOf('"""', i + 3);
        const j = end === -1 ? n : end + 3;
        out += span("tok-str", code.slice(i, j));
        i = j;
        continue;
      }

      // Regular string literal
      if (c === '"') {
        let j = i + 1;
        while (j < n && code[j] !== '"' && code[j] !== "\n") {
          j += code[j] === "\\" && j + 1 < n ? 2 : 1;
        }
        if (j < n && code[j] === '"') j++;
        out += highlightString(code.slice(i, j));
        i = j;
        continue;
      }

      // Char literal c'x'
      if (c === "c" && code[i + 1] === "'") {
        let j = i + 2;
        while (j < n && code[j] !== "'" && code[j] !== "\n") {
          j += code[j] === "\\" && j + 1 < n ? 2 : 1;
        }
        if (j < n && code[j] === "'") j++;
        out += span("tok-str", code.slice(i, j));
        i = j;
        continue;
      }

      // Directives (#alloc, #unsafe, #block, #builtin, #cast, #dump, #text, ...)
      if (c === "#") {
        let j = i + 1;
        while (j < n && isIdentChar(code[j])) j++;
        const word = code.slice(i, j);
        const sem =
          word === "#alloc" ? "alloc" :
          word === "#unsafe" || word === "#cast" || word === "#bitcast" ? "unsafe" :
          word === "#block" || word === "#text" ? "dir" : "";
        const cls = word === "#unsafe" ? "tok-unsafe" : "tok-dir";
        out += span(cls, word, sem);
        i = j;
        continue;
      }

      // &mut as a single highlighted mutation mark
      if (c === "&" && code.slice(i, i + 4) === "&mut" && !isIdentChar(code[i + 4] || "")) {
        out += span("tok-mut", "&mut", "mut");
        i += 4;
        continue;
      }

      // *mut as a single highlighted pointer-mut mark
      if (c === "*" && code.slice(i, i + 4) === "*mut" && !isIdentChar(code[i + 4] || "")) {
        out += span("tok-mut", "*mut", "mut");
        i += 4;
        continue;
      }

      // Numbers
      if (c >= "0" && c <= "9") {
        let j = i + 1;
        while (j < n && (isIdentChar(code[j]) || (code[j] === "." && code[j + 1] >= "0" && code[j + 1] <= "9"))) {
          j++;
        }
        out += span("tok-num", code.slice(i, j));
        i = j;
        continue;
      }

      // Identifiers & keywords
      if (isIdentStart(c)) {
        let j = i + 1;
        while (j < n && isIdentChar(code[j])) j++;
        const word = code.slice(i, j);

        if (word === "own") {
          out += span("tok-own", word, "own");
        } else if (word === "mut") {
          out += span("tok-mut", word, "mut");
        } else if (word === "set") {
          out += span("tok-set", word, "set");
        } else if (word === "orelse") {
          out += span("tok-orelse", word, "orelse");
        } else if (KEYWORDS.has(word)) {
          out += span("tok-kw", word);
        } else if (VALUE_WORDS.has(word)) {
          out += span("tok-val", word);
        } else if (isTypeIdent(word)) {
          const qual = /([a-z_][a-z0-9_]*)::$/.exec(code.slice(Math.max(0, i - 40), i));
          const id = typeLink && !isVariantName(code, i) ? typeLink(qual ? qual[1] : null, word) : null;
          out += id
            ? `<a class="tok-type type-link" data-sem="naming" data-type="${esc(id)}" href="#${esc(id)}">${esc(word)}</a>`
            : span("tok-type", word, "naming");
        } else if (isAllCapsConst(word)) {
          out += span("tok-const", word, "naming");
        } else if (code[j] === ":" && code[j + 1] === ":") {
          out += span("tok-mod", word, "naming");
        } else if (code[j] === "(" || (code[j] === "[" && code.indexOf("(", j) !== -1 && code.indexOf("(", j) < code.indexOf("\n", j) + 999)) {
          // Check if followed by '(' (or '[...]' then '(')
          if (code[j] === "(") {
            out += span("tok-fn", word, "naming");
          } else {
            out += esc(word);
          }
        } else {
          out += esc(word);
        }
        i = j;
        continue;
      }

      // Operators / punctuation
      if (c === "-" && code[i + 1] === ">") {
        out += span("tok-op", "->");
        i += 2;
        continue;
      }
      if (c === "=" && code[i + 1] === ">") {
        out += span("tok-op", "=>");
        i += 2;
        continue;
      }
      if (c === ":" && code[i + 1] === ":") {
        out += span("tok-op", "::", "naming");
        i += 2;
        continue;
      }
      if (c === "|") {
        out += span("tok-op", "|");
        i += 1;
        continue;
      }

      out += esc(c);
      i++;
    }

    return out;
  }

  global.highlightPomar = highlightPomar;
})(window);
