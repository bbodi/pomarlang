# web_hello

A web page whose pomar program has JS of its own. `page/page.pmr` names `page/page.mjs` with
`#js_source`; the JS supplies the module's `extern fn`s. It shows the three things such a library is
for:

1. pomar hands JS text: the page says "Hello from pomar".
2. JS answers with a value: the browser's language, which the program puts on the page.
3. JS keeps state that the program polls each frame: the button counts clicks, and the program
   writes the count into its label. This is how a page event reaches a pomar program.

## Build and open it

```sh
pomar build . --target web -o site
python3 -m http.server -d site       # then open http://localhost:8000
```

The build copies `page.mjs` and `dom.mjs`, which it imports by `./dom.mjs`, into `site/js/0/`.
`pomar run . --target wasm` runs it under node, where it prints its hello line and stops: there is
no page there, and `page.mjs` checks for one.

## Add an import

1. Declare it in `page/page.pmr`: `extern fn page_title(text: *u8, length: int)`.
2. Wrap it there in a `pub fn` that takes pomar values, so callers need no `#unsafe`.
3. Add `page_title(p, n) { ... }` to the object `page.mjs` returns; `h.str(p, n)` reads the text.
4. An `int` arrives as a `BigInt` and goes back as one; pointers and floats are numbers.
5. Call it from `main.pmr` and build again.
