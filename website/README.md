# pomarlang website

Static landing page and searchable API reference for pomarlang, built to deploy directly from this repository via GitHub Pages (`.github/workflows/pages.yml`).

## Local Preview & Live Watch

Run these from the pomarlang repo root.

```sh
python3 website/scripts/dev.py              # regenerates API docs, watches std/vendor/doc, serves http://127.0.0.1:8080
python3 website/scripts/gen_api.py          # regenerate website/data/api.json and website/data/meta.json once
```

## Social preview picture

`website/assets/og.png` (1280×640) is what a shared link shows: `index.html` names it in `og:image` and `twitter:image`.
Its source is `website/scripts/og.html`, whose first lines give the command that renders it again.
GitHub's own preview is set by hand: **Settings → General → Social preview**, upload the same file.

## Enabling GitHub Pages

Once pushed to `https://github.com/bbodi/pomarlang`:
1. Open **Settings → Pages**.
2. Set **Source** to **GitHub Actions**.
3. Every push to `main` automatically regenerates `website/data/api.json` from that commit's `std/`, `vendor/`, `doc/std.md`, and `VERSION` and publishes the site to `https://bbodi.github.io/pomarlang/`.

## `wasm/`

The same landing page as a pomarlang program, drawn by nanoui on WebGL2 (`pomar build --target web --release`).
Its source is a pomarlang program kept outside this repository; its build script writes it into `website/wasm/`,
which is committed here as static files. Pages serves it at `/pomarlang/wasm/`.
