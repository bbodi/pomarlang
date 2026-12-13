"""Every mod::name that a comment in std/ or vendor/ mentions is a name pomar api lists for that module,
so a rename that leaves a doc behind fails here. A module pomar api does not know is not checked.
Run from the repository root by test/run.sh; prints the stale ones, then "N passed, M failed"."""
import pathlib, re, subprocess, sys

# placeholders in prose, not references
PLACEHOLDERS = {"sdl3::name", "str::f"}

def names_of_api():
    """module -> every name it exports: x, Type, Type.method, Enum.Variant."""
    api = {}
    for root in ("std", "vendor"):
        for os_name in ("linux", "macos", "windows", "wasm"):
            out = subprocess.run(["./build/pomar", "api", root, "--os", os_name], capture_output=True, text=True, encoding="utf-8", check=True).stdout
            module = None
            for line in out.splitlines():
                head = re.match(r"^(?:std|vendor)/([\w/]+)(?::|$)", line)
                if head:
                    module = head.group(1).split("/")[-1]
                    api.setdefault(module, set())
                    continue
                if module is None or line.startswith(" "):
                    continue
                decl = re.search(r"\bpub (?:[#\w()\"]+ )*?(?:fn|let|struct|enum|error)\s+([\w.]+)", line)
                if not decl:
                    continue
                name = decl.group(1)
                api[module].update({name, name.split(".")[0]})
                variants = re.match(r"^pub enum (\w+)\s*\{(.*)\}", line)
                if variants:
                    body = re.sub(r"\{[^}]*\}", "", variants.group(2))   # payload fields
                    for v in re.findall(r"(?:^|,)\s*(\w+)", body):
                        api[module].add(f"{variants.group(1)}.{v}")
    return api

api = names_of_api()
files = sorted([*pathlib.Path("std").rglob("*.pmr"), *pathlib.Path("vendor").rglob("*.pmr"), *pathlib.Path("vendor").rglob("*.pmr.part")])
stale = 0
checked = 0
for path in files:
    for number, line in enumerate(path.read_text(encoding="utf-8").splitlines(), 1):
        start = line.find("//")
        if start < 0:
            continue
        for ref in re.finditer(r"\b([a-z][a-z0-9_]*)::([A-Za-z_]\w*(?:\.[A-Za-z_]\w*)?)", line[start:]):
            module, name = ref.groups()
            if module not in api or f"{module}::{name}" in PLACEHOLDERS:
                continue
            checked += 1
            if name not in api[module]:
                print(f"FAIL {path}:{number}: {module}::{name} is not in pomar api {module}")
                stale += 1
print(f"{checked - stale} passed, {stale} failed")
sys.exit(1 if stale else 0)
