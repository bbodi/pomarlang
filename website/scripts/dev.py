#!/usr/bin/env python3
"""
Local dev server for the pomarlang website, with a file watcher.

Serves website/ over HTTP and watches the repo's std/, vendor/, doc/ and VERSION, so
website/data/api.json is made again whenever code or docs change.

Usage, from the pomarlang repo root:
    python3 website/scripts/dev.py [--port 8080] [--pomar path/to/pomarlang]
"""

from __future__ import annotations

import argparse
import functools
import http.server
import subprocess
import sys
import threading
import time
from pathlib import Path

SITE_DIR = Path(__file__).resolve().parent.parent
REPO_ROOT = SITE_DIR.parent
GEN_SCRIPT = Path(__file__).resolve().parent / "gen_api.py"


def snapshot_mtimes(pomar_root: Path) -> dict[str, float]:
    state: dict[str, float] = {}
    targets = [pomar_root / "std", pomar_root / "vendor", pomar_root / "doc", pomar_root / "VERSION"]
    for t in targets:
        if t.is_file():
            state[str(t)] = t.stat().st_mtime
        elif t.is_dir():
            for p in t.rglob("*"):
                if p.suffix in (".pmr", ".md") and p.is_file():
                    try:
                        state[str(p)] = p.stat().st_mtime
                    except OSError:
                        pass
    return state


def run_gen(pomar_root: Path) -> None:
    try:
        res = subprocess.run(
            [sys.executable, str(GEN_SCRIPT), str(pomar_root)],
            capture_output=True,
            text=True,
        )
        if res.returncode == 0:
            print(f"[watch] {res.stdout.strip()}", flush=True)
        else:
            print(f"[watch] generator failed:\n{res.stderr}", file=sys.stderr, flush=True)
    except Exception as exc:
        print(f"[watch] error: {exc}", file=sys.stderr, flush=True)


def watch_loop(pomar_root: Path, interval: float = 0.8) -> None:
    prev = snapshot_mtimes(pomar_root)
    while True:
        time.sleep(interval)
        curr = snapshot_mtimes(pomar_root)
        if curr != prev:
            changed = [k for k in set(curr) | set(prev) if curr.get(k) != prev.get(k)]
            prev = curr
            short = ", ".join(Path(c).name for c in changed[:4])
            if len(changed) > 4:
                short += f" (+{len(changed) - 4} more)"
            print(f"[watch] detected change: {short}", flush=True)
            run_gen(pomar_root)


class NoCacheHandler(http.server.SimpleHTTPRequestHandler):
    def end_headers(self) -> None:
        self.send_header("Cache-Control", "no-store")
        super().end_headers()

    def log_message(self, fmt: str, *args: object) -> None:
        # Keep console quiet for static asset chatter
        if args and str(args[0]).startswith("GET /data/"):
            super().log_message(fmt, *args)


def main() -> int:
    ap = argparse.ArgumentParser(description="Serve pomarlang website and watch std/vendor/doc for API doc updates.")
    ap.add_argument("--port", type=int, default=8080)
    ap.add_argument("--pomar", default=str(REPO_ROOT))
    args = ap.parse_args()

    pomar_root = Path(args.pomar).resolve()
    run_gen(pomar_root)

    watcher = threading.Thread(target=watch_loop, args=(pomar_root,), daemon=True)
    watcher.start()

    handler = functools.partial(NoCacheHandler, directory=str(SITE_DIR))
    with http.server.ThreadingHTTPServer(("127.0.0.1", args.port), handler) as httpd:
        print(f"[dev] serving {SITE_DIR} at http://127.0.0.1:{args.port}", flush=True)
        print(f"[dev] watching {pomar_root}/{{std,vendor,doc,VERSION}} for changes — Ctrl-C to stop", flush=True)
        try:
            httpd.serve_forever()
        except KeyboardInterrupt:
            print("\n[dev] stopped.")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
