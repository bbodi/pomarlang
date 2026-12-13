/**
 * Renders pomar doc comments and doc/std.md notes as HTML.
 * The docs are hard-wrapped plain text with a few Markdown habits:
 *  - a blank line ends a paragraph; wrapped lines join into one
 *  - lines indented 4+ spaces (or a ``` fence) are pomar code, highlighted
 *  - lines indented 2-3 spaces are a preformatted table, shown as they are
 *  - "- " starts a list item, also right under a line of text; its wrapped lines are indented or not
 *  - `code` and **bold** inline; `code` that names a symbol becomes a link
 */
(function (global) {
  "use strict";

  function esc(s) {
    return String(s)
      .replace(/&/g, "&amp;")
      .replace(/</g, "&lt;")
      .replace(/>/g, "&gt;")
      .replace(/"/g, "&quot;");
  }

  function indentOf(line) {
    return line.length - line.trimStart().length;
  }

  function isBlank(line) {
    return line.trim() === "";
  }

  const LIST_MARK = /^ {0,3}[-*] +/;
  const FENCE = /^ {0,3}```/;

  // Removes the smallest indent of the non-blank lines and trailing blank lines.
  function dedent(lines) {
    while (lines.length && isBlank(lines[lines.length - 1])) lines.pop();
    const cut = Math.min(...lines.filter((l) => !isBlank(l)).map(indentOf));
    return lines.map((l) => l.slice(cut)).join("\n");
  }

  function parseBlocks(text) {
    const lines = String(text || "").replace(/\t/g, "    ").split("\n");
    const blocks = [];
    let i = 0;
    const n = lines.length;

    // The next non-blank line at or after j, or -1.
    const nextFilled = (j) => {
      while (j < n && isBlank(lines[j])) j++;
      return j < n ? j : -1;
    };

    while (i < n) {
      const line = lines[i];
      if (isBlank(line)) { i++; continue; }

      if (FENCE.test(line)) {
        const lang = line.trim().slice(3).trim().toLowerCase();
        const body = [];
        i++;
        while (i < n && !FENCE.test(lines[i])) body.push(lines[i++]);
        i++; // the closing fence
        const plain = lang !== "" && lang !== "pomar" && lang !== "pmr";
        blocks.push({ kind: plain ? "pre" : "code", text: dedent(body) });
        continue;
      }

      if (LIST_MARK.test(line)) {
        const items = [];
        while (i < n) {
          if (LIST_MARK.test(lines[i])) {
            items.push([lines[i].replace(LIST_MARK, "")]);
            i++;
          } else if (!isBlank(lines[i])) {
            items[items.length - 1].push(lines[i].trim());
            i++;
          } else {
            const j = nextFilled(i);
            if (j === -1 || !LIST_MARK.test(lines[j])) break;
            i = j;
          }
        }
        blocks.push({ kind: "list", items: items.map((parts) => parts.join(" ")) });
        continue;
      }

      if (indentOf(line) >= 2) {
        const body = [];
        while (i < n) {
          if (!isBlank(lines[i]) && indentOf(lines[i]) >= 2) {
            body.push(lines[i++]);
          } else if (isBlank(lines[i])) {
            const j = nextFilled(i);
            if (j === -1 || indentOf(lines[j]) < 2) break;
            while (i < j) body.push(lines[i++]);
          } else {
            break;
          }
        }
        const least = Math.min(...body.filter((l) => !isBlank(l)).map(indentOf));
        blocks.push({ kind: least >= 4 ? "code" : "pre", text: dedent(body) });
        continue;
      }

      // A paragraph runs to a blank line, a fence, a list or a code line: docs often put those right under text.
      const parts = [];
      while (i < n && !isBlank(lines[i]) && !FENCE.test(lines[i]) &&
        (parts.length === 0 || (indentOf(lines[i]) < 4 && !LIST_MARK.test(lines[i])))) {
        parts.push(lines[i++].trim());
      }
      blocks.push({ kind: "para", text: parts.join(" ") });
    }
    return blocks;
  }

  // Plain text: **bold** and bare URLs.
  function renderPlain(text) {
    let html = esc(text);
    html = html.replace(/\*\*([^*]+)\*\*/g, "<strong>$1</strong>");
    html = html.replace(/\bhttps?:\/\/[^\s<]*[^\s<.,;:)]/g, (url) =>
      `<a href="${url}" target="_blank" rel="noopener">${url}</a>`);
    return html;
  }

  function renderInline(text, resolve) {
    let out = "";
    let last = 0;
    const re = /`([^`]+)`/g;
    let m;
    while ((m = re.exec(text)) !== null) {
      out += renderPlain(text.slice(last, m.index));
      const code = m[1];
      const target = resolve ? resolve(code) : null;
      const inner = `<code class="doc-inline">${global.highlightPomar(code)}</code>`;
      out += target
        ? `<a class="doc-link" href="#${esc(target.anchor)}" data-goto-mod="${esc(target.mod)}" data-goto-anchor="${esc(target.anchor)}">${inner}</a>`
        : inner;
      last = re.lastIndex;
    }
    return out + renderPlain(text.slice(last));
  }

  function renderBlock(block, resolve) {
    if (block.kind === "para") return `<p>${renderInline(block.text, resolve)}</p>`;
    if (block.kind === "list") {
      return `<ul>${block.items.map((item) => `<li>${renderInline(item, resolve)}</li>`).join("")}</ul>`;
    }
    const body = block.kind === "code" ? global.highlightPomar(block.text) : esc(block.text);
    return `<div class="doc-code-wrap"><pre class="doc-code${block.kind === "pre" ? " doc-pre" : ""}">${body}</pre>` +
      `<button class="doc-copy" type="button" title="Copy">copy</button></div>`;
  }

  // resolve(codeText) gives { mod, anchor } for `code` that names something, or null.
  function renderDoc(text, resolve) {
    return parseBlocks(text).map((b) => renderBlock(b, resolve)).join("");
  }

  global.renderDoc = renderDoc;
})(window);
