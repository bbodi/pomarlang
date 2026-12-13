# A Markdown pager, in pomarlang

A **Markdown pager** written on `std/tui`. Scroll with the arrows, `j` and `k`,
the mouse wheel, or page by page with `space` and `b`. Press `?` for the keys.

## Why immediate mode

Every frame draws the whole document again, from nothing but the text and a scroll offset. There is no widget
tree to keep in sync: the *state is the program's*, and the screen follows it. The terminal only hears about the
cells that **changed**, so scrolling one line writes one line's worth of difference.

> Simple things should be simple, complex things should be possible.
> — Alan Kay

## What it renders

- Headings, with the first one on a badge
- **Bold**, *italic*, `inline code` and [links](https://commonmark.org)
- Lists, nested ones too
  - like this one
  - and this
- Block quotes, rules, tables and fenced code
1. Ordered lists keep their numbers
2. And wrap their long lines under the text, not under the number, so a paragraph in a list stays readable

### A table

| Library      | Language   | Model            |
|--------------|------------|------------------|
| Dear ImGui   | C++        | immediate mode   |
| ratatui      | Rust       | immediate mode   |
| std/tui      | pomarlang  | immediate mode   |

---

### Some code

```pomarlang
// a frame per event: draw everything, show the difference
fn main() {
    let own t = tui::Terminal.open() orelse return
    loop {
        let mut f = tui::Frame.make(&mut t)
        tui::text(&mut f, f.area, "hello", st = tui::Style.make().bold())
        if tui::pressed(&mut f, tui::Key.Q) then break
        tui::show(&mut f)
    }
    tui::close(own t)
}
```

```sh
# build it optimised
build/pomar run examples/tui/markdown.pmr --release -- README.md
```

## The end

That is all. Open your own file with `markdown.pmr -- path/to/file.md`, and press `q` to leave.
