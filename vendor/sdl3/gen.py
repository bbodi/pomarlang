#!/usr/bin/env python3
"""Generates vendor/sdl3.pmr from the SDL3 headers.

    python3 vendor/sdl3/gen.py [--include /usr/include/SDL3] [-o vendor/sdl3.pmr]

The raw binding (constants, structs, extern fns) is generated; the safe layer
is vendor/sdl3/helpers.pmr.part, appended as is. Constant values and struct
layouts are asked of the C compiler (cc), so they match the installed headers.
"""
import sys as _alloc_sys
from pathlib import Path as _AllocPath
_alloc_sys.path.insert(0, str(_AllocPath(__file__).resolve().parents[1]))
from alloc_effects import sdl_may_allocate as may_allocate
import argparse, os, re, subprocess, sys, tempfile

HERE = os.path.dirname(os.path.abspath(__file__))

HEADERS = """init error video events keyboard scancode keycode mouse render surface pixels
rect timer audio gamepad joystick filesystem clipboard properties blendmode power
cpuinfo version hints touch messagebox misc iostream platform time guid locale sensor
""".split()

# Functions taking a callback that may be null, bound with the callback as ?*u8.
NULLABLE_CALLBACKS = {"SDL_OpenAudioDeviceStream"}
# Functions from headers we do not scan that are still wanted.
EXTRA_FUNCS = {"SDL_free"}
# (function, parameter) -> pomarlang type, where the header's type is not the useful one:
# mostly a pointer SDL accepts as NULL, which is a ?*T.
PARAM_TYPE = {
    ("SDL_free", "mem"): "*u8",
    ("SDL_OpenAudioDeviceStream", "userdata"): "?*u8",
    ("SDL_CreateWindowAndRenderer", "window"): "*mut ?*u8",
    ("SDL_CreateWindowAndRenderer", "renderer"): "*mut ?*u8",
    ("SDL_UpdateTexture", "rect"): "?*Rect",
    ("SDL_RenderTextureRotated", "srcrect"): "?*FRect",
    ("SDL_RenderTextureRotated", "center"): "?*FPoint",
    ("SDL_RenderReadPixels", "rect"): "?*Rect",
}
# Functions whose returned pointer is NULL on failure, so the pomarlang side is ?*T.
NULLABLE_RETURN = {"SDL_CreateWindow", "SDL_GL_CreateContext", "SDL_CreateTexture", "SDL_RenderReadPixels",
                   "SDL_ConvertSurface", "SDL_OpenAudioDeviceStream", "SDL_OpenGamepad", "SDL_IOFromFile",
                   "SDL_GL_GetCurrentWindow"}

# Structs bound as plain data. name -> pomarlang name
VALUE_STRUCTS = ["SDL_Point", "SDL_FPoint", "SDL_Rect", "SDL_FRect", "SDL_Color", "SDL_FColor",
                 "SDL_Vertex", "SDL_AudioSpec", "SDL_GUID", "SDL_DisplayMode", "SDL_PathInfo",
                 "SDL_MessageBoxColor"]
# Bound as a struct, but only ever used through a pointer from SDL.
HANDLE_STRUCTS = ["SDL_Surface"]
# One-line doc of each bound struct.
STRUCT_DOC = {
    "SDL_Point": "An integer point, SDL_Point.",
    "SDL_FPoint": "A float point, SDL_FPoint.",
    "SDL_Rect": "An integer rectangle, SDL_Rect: top-left x, y and w, h.",
    "SDL_FRect": "A float rectangle, SDL_FRect: top-left x, y and w, h.",
    "SDL_Color": "An RGBA color, 8 bits a channel, SDL_Color.",
    "SDL_FColor": "An RGBA color, a float a channel, SDL_FColor.",
    "SDL_Vertex": "A vertex for render_geometry: position, color and texture coordinate, SDL_Vertex.",
    "SDL_AudioSpec": "An audio format: sample format, channel count and sample rate, SDL_AudioSpec.",
    "SDL_GUID": "A 16-byte GUID, SDL_GUID.",
    "SDL_DisplayMode": "A display mode: size, pixel format, density and refresh rate, SDL_DisplayMode.",
    "SDL_PathInfo": "A file's type, size and times, SDL_PathInfo.",
    "SDL_MessageBoxColor": "An RGB color of a message box color scheme, SDL_MessageBoxColor.",
    "SDL_Surface": "Pixels in CPU memory, SDL_Surface; only ever used through a pointer from SDL.",
}

# Event structs and the prefix of their accessors. "" means no prefix.
EVENT_STRUCTS = [
    ("SDL_CommonEvent", "event_"), ("SDL_WindowEvent", "window_"), ("SDL_KeyboardEvent", "key_"),
    ("SDL_TextInputEvent", "text_"), ("SDL_MouseMotionEvent", "motion_"),
    ("SDL_MouseButtonEvent", "button_"), ("SDL_MouseWheelEvent", "wheel_"),
    ("SDL_JoyAxisEvent", "joy_axis_"), ("SDL_JoyButtonEvent", "joy_button_"),
    ("SDL_JoyDeviceEvent", "joy_device_"), ("SDL_GamepadAxisEvent", "gamepad_axis_"),
    ("SDL_GamepadButtonEvent", "gamepad_button_"), ("SDL_GamepadDeviceEvent", "gamepad_device_"),
    ("SDL_TouchFingerEvent", "finger_"), ("SDL_DropEvent", "drop_"),
    ("SDL_AudioDeviceEvent", "audio_device_"), ("SDL_UserEvent", "user_"),
]
EVENT_SKIP_MEMBERS = {"type", "reserved", "padding", "padding1", "padding2", "padding3", "padding4"}

NUM = {"Uint8": "u8", "Sint8": "i8", "Uint16": "u16", "Sint16": "i16", "Uint32": "u32",
       "Sint32": "i32", "Uint64": "u64", "Sint64": "i64", "int": "i32", "unsigned int": "u32",
       "short": "i16", "unsigned short": "u16", "long long": "i64", "unsigned long long": "u64",
       "size_t": "usize", "float": "f32", "double": "f64", "bool": "bool", "char": "u8",
       "unsigned char": "u8", "signed char": "i8", "SDL_Time": "i64", "Uint": "u32"}
SIZE = {"u8": 1, "i8": 1, "bool": 1, "u16": 2, "i16": 2, "u32": 4, "i32": 4, "f32": 4,
        "u64": 8, "i64": 8, "f64": 8, "usize": 8, "isize": 8}
KEYWORDS = set("""fn let mut set own if then else as loop while for in break continue return struct enum
error import pub extern arena and or not orelse true false int uint usize isize i8 i16 i32 i64
u8 u16 u32 u64 f32 f64 bool none some ok err copy forget panic fmt len min max""".split())

def broken_if_wide(text):
    """pomar fmt keeps a list written on one line there, however long: a generated line past 120 columns
    is written broken after its first (, past any #link("..."), so fmt gives it one item a line."""
    def one(line):
        start = line.index(") ") + 2 if line.startswith("#link(") else 0
        at = line.find("(", start)
        # fmt measures the line before it lines things up, so padding already in it does not count
        width = len(line) - len(line.lstrip()) + len(re.sub(r" {2,}", " ", line.strip()))
        if width <= 120 or line.lstrip().startswith("//") or at < 0 or line[at + 1] == ")":
            return line
        return line[:at + 1] + "\n" + line[at + 1:]
    return "\n".join(one(line) for line in text.split("\n"))


def strip_comments(s):
    s = re.sub(r"/\*.*?\*/", " ", s, flags=re.S)
    return re.sub(r"//[^\n]*", "", s)

def snake(name):
    s = re.sub(r"([a-z0-9])([A-Z])", r"\1_\2", name)
    s = re.sub(r"([A-Z]+)([A-Z][a-z])", r"\1_\2", s)
    return s.lower()

def ident(name):
    return name + "_" if name in KEYWORDS else name

class Headers:
    def __init__(self, inc):
        self.defines = {}      # name -> body, object-like only
        self.code = ""
        self.paths = []
        for h in HEADERS + ["stdinc"]:
            p = os.path.join(inc, "SDL_%s.h" % h)
            self.paths.append(p)
            raw = open(p).read().replace("\\\n", " ")
            raw = strip_comments(raw)
            code = []
            for line in raw.split("\n"):
                m = re.match(r"\s*#\s*define\s+(\w+)(\(?)\s*(.*)$", line)
                if m:
                    if not m.group(2) and h != "stdinc":
                        self.defines[m.group(1)] = m.group(3).strip()
                    continue
                if re.match(r"\s*#", line):
                    continue
                code.append(line)
            self.code += "\n".join(code) + "\n"

def parse_all(hd):
    code = hd.code
    T = {"opaque": set(), "enum": {}, "alias": {}, "callback": set(), "struct": {}, "enumerators": []}
    for m in re.finditer(r"typedef\s+(?:struct|union)\s+(\w+)\s+(\w+)\s*;", code):
        T["opaque"].add(m.group(2))
    for m in re.finditer(r"typedef\s+enum\s*\w*\s*\{(.*?)\}\s*(\w+)\s*;", code, flags=re.S):
        T["enum"][m.group(2)] = True
        for item in split_top(m.group(1)):
            em = re.match(r"\s*(\w+)", item)
            if em:
                T["enumerators"].append(em.group(1))
    for m in re.finditer(r"typedef\s+[^;{}()]*?\(\s*(?:SDLCALL\s*)?\*\s*(\w+)\s*\)", code):
        T["callback"].add(m.group(1))
    for m in re.finditer(r"typedef\s+([^;{}()]+?)\s*(\w+)\s*;", code):
        base, name = m.group(1).strip(), m.group(2)
        if re.match(r"(struct|union|enum)\s+\w+$", base):
            continue
        base = re.sub(r"^(struct|union)\s+", "", base)
        # keep the stars with the base
        T["alias"][name] = base
    for m in re.finditer(r"typedef\s+struct\s+(\w+)\s*\{([^{}]*)\}\s*(\w+)\s*;", code):
        T["struct"][m.group(3)] = m.group(2)
    return T

def split_top(s):
    out, depth, cur = [], 0, ""
    for ch in s:
        if ch in "([{": depth += 1
        if ch in ")]}": depth -= 1
        if ch == "," and depth == 0:
            out.append(cur); cur = ""
        else:
            cur += ch
    if cur.strip(): out.append(cur)
    return out

def parse_fields(body):
    fields = []
    for decl in body.split(";"):
        decl = decl.strip()
        if not decl: continue
        m = re.match(r"^(.*?)\s+(\**)\s*(\w+(?:\s*,\s*\**\s*\w+)*)\s*(\[(\w+)\])?$", decl, flags=re.S)
        if not m:
            raise SystemExit("cannot parse field: " + decl)
        base = m.group(1).strip()
        for n in m.group(3).split(","):
            n = n.strip()
            stars = m.group(2) + "".join("*" for c in n if c == "*")
            n = n.replace("*", "").strip()
            fields.append((n, (base + " " + stars).strip(), m.group(5)))
    return fields

class Resolver:
    def __init__(self, T):
        self.T = T
        self.skipped = []

    def split(self, ctype):
        ctype = re.sub(r"\bSDL_(?:OUT|IN|INOUT)\w*\([^)]*\)|\bSDL_(?:PRINTF|SCANF)_FORMAT_STRING", " ", ctype)
        toks = re.findall(r"\w+|\*", ctype)
        stars = toks.count("*")
        const_pointee = False
        seen_star = False
        words = []
        for t in toks:
            if t == "*": seen_star = True
            elif t == "const":
                if not seen_star: const_pointee = True
            elif t in ("struct", "enum", "union", "SDL_DECLSPEC", "SDLCALL", "extern"): pass
            else: words.append(t)
        return " ".join(words), stars, const_pointee

    def kind(self, base):
        """(kind, pomarlang name or None, extra stars from an alias)"""
        T = self.T
        if base in NUM: return ("num", NUM[base], 0)
        if base == "void": return ("void", None, 0)
        if base in T["callback"]: return ("callback", None, 0)
        if base in T["enum"]: return ("num", "i32", 0)
        if base == "SDL_Event": return ("struct", "Event", 0)
        if base in VALUE_STRUCTS: return ("struct", pom_type_name(base), 0)
        if base in HANDLE_STRUCTS: return ("handle", pom_type_name(base), 0)
        if base in T["opaque"]: return ("opaque", None, 0)
        if base in T["alias"]:
            b2, s2, c2 = self.split(T["alias"][base])
            k, n, extra = self.kind(b2)
            return (k, n, extra + s2)
        return ("unknown", None, 0)

    def resolve(self, ctype, ret=False):
        """-> pomarlang type string or None (void); raises ValueError if unsupported."""
        base, stars, const = self.split(ctype)
        k, n, extra = self.kind(base)
        stars += extra
        if k == "unknown" and stars and base.startswith("SDL_") and " " not in base:
            k = "opaque"   # a struct this binding does not define, used through a pointer
        if k == "unknown": raise ValueError("unknown type " + base)
        if k == "callback":
            if stars == 0:
                if ret: return "*u8"
                raise ValueError("callback " + base)
            raise ValueError("pointer to callback " + base)
        if stars == 0:
            if k == "void":
                if ret: return None
                raise ValueError("void value")
            if k in ("opaque", "handle"): raise ValueError("%s by value" % base)
            return n
        if stars >= 2: return "*mut *u8"
        if k in ("void", "opaque"): pointee = "u8"; mut = (k == "void" and not const and not ret)
        elif k == "handle": return "*" + n
        elif k == "struct" and n == "Event": pointee = n; mut = not const and not ret
        else: pointee = n; mut = not const and not ret
        return "*mut " + pointee if mut else "*" + pointee

def pom_type_name(cname):
    n = cname[4:] if cname.startswith("SDL_") else cname
    return {"GUID": "Guid"}.get(n, n)

def parse_functions(hd, R):
    code = hd.code
    funcs, skipped = [], []
    seen = set()
    for m in re.finditer(r"extern\s+SDL_DECLSPEC\s+([^;()]*?)\s*SDLCALL\s+(SDL_\w+)\s*\(", code):
        name = m.group(2)
        if name in seen: continue
        seen.add(name)
        # the matching paren
        i, depth = m.end(), 1
        while depth:
            depth += {"(": 1, ")": -1}.get(code[i], 0); i += 1
        params_src = code[m.end():i - 1]
        ret_src = re.sub(r"\bSDL_[A-Z_]+\b(?!\w)", lambda mm: "" if mm.group(0) in ("SDL_MALLOC", "SDL_NODISCARD") else mm.group(0), m.group(1))
        funcs.append((name, ret_src, params_src))
    out = []
    for name, ret_src, params_src in funcs:
        if name.startswith("SDL_Pen") or name.startswith("SDL_hid"): continue
        try:
            if "..." in params_src: raise ValueError("variadic")
            ret = R.resolve(ret_src, ret=True)
            if name in NULLABLE_RETURN: ret = "?" + ret
            params = []
            ps = params_src.strip()
            if ps and ps != "void":
                for p in split_top(ps):
                    pm = re.match(r"^(.*?)(\w+)\s*(\[[^\]]*\])?\s*$", p.strip(), flags=re.S)
                    ptype, pname, arr = pm.group(1), pm.group(2), pm.group(3)
                    if arr: ptype += " *"
                    if (name, pname) in PARAM_TYPE:
                        t = PARAM_TYPE[(name, pname)]
                    else:
                        base, stars, _ = R.split(ptype)
                        k, _n, extra = R.kind(base)
                        if k == "callback" and stars + extra == 0 and name in NULLABLE_CALLBACKS:
                            t = "?*u8"
                        else:
                            t = R.resolve(ptype)
                    params.append((ident(snake(pname)), t))
            # a struct by value cannot cross to a host import, so it would stop every program under --target wasm
            by_value = {pom_type_name(c) for c in VALUE_STRUCTS}
            if ret in by_value or any(t in by_value for _, t in params):
                raise ValueError("struct by value, which --target wasm rejects")
            out.append((name, ret, params))
        except ValueError as e:
            skipped.append((name, str(e)))
    return out, skipped

def cc_run(src, extra=()):
    with tempfile.TemporaryDirectory() as d:
        c = os.path.join(d, "p.c"); exe = os.path.join(d, "p")
        open(c, "w").write(src)
        for attempt in range(8):
            r = subprocess.run(["cc", "-w", "-o", exe, c] + list(extra), capture_output=True, text=True)
            if r.returncode == 0:
                return subprocess.run([exe], capture_output=True, text=True, check=True).stdout
            # drop the failing probe lines and retry
            bad = {int(x) for x in re.findall(r"p\.c:(\d+):\d+: error", r.stderr)}
            if not bad: raise SystemExit(r.stderr)
            lines = src.split("\n")
            src = "\n".join("" if i + 1 in bad and lines[i].startswith("P(") else l for i, l in enumerate(lines))
            open(c, "w").write(src)
        raise SystemExit("probe did not compile")

def numeric_candidates(hd, T):
    names = []
    for n, body in hd.defines.items():
        if not (n.startswith("SDL_") or n.startswith("SDLK_")): continue
        if re.search(r'"', body) or not body: continue
        if re.search(r"\b[a-z_]\w*\s*\(", body): continue
        names.append(n)
    names += T["enumerators"]
    return sorted(set(names))

def layout(R, fields):
    """(name, pom type, offset) for each field plus size and align, with natural alignment."""
    off, maxal, out = 0, 1, []
    for n, ctype, arr in fields:
        t, size, al = field_type(R, ctype, arr)
        off = (off + al - 1) // al * al
        out.append((n, t, off))
        off += size; maxal = max(maxal, al)
    return out, (off + maxal - 1) // maxal * maxal, maxal

STRUCT_INFO = {}
def type_size(R, t):
    if t in SIZE: return SIZE[t], SIZE[t]
    if t.startswith("*"): return 8, 8
    if t in STRUCT_INFO: return STRUCT_INFO[t][1], STRUCT_INFO[t][2]
    raise SystemExit("size of " + t)

def field_type(R, ctype, arr):
    base, stars, _ = R.split(ctype)
    if stars or (R.kind(base)[0] in ("callback",)):
        t = "*u8"
    else:
        t = R.resolve(ctype)
    size, al = type_size(R, t)
    if arr:
        n = int(arr)
        return "[%d]%s" % (n, t), size * n, al
    return t, size, al

def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--include", default="/usr/include/SDL3")
    ap.add_argument("--out", default=os.path.join(HERE, ".."), help="writes DIR/sdl3.pmr and DIR/sdl3/skipped.txt")
    a = ap.parse_args()
    os.makedirs(os.path.join(a.out, "sdl3"), exist_ok=True)
    a.o = os.path.join(a.out, "sdl3.pmr")
    hd = Headers(a.include)
    T = parse_all(hd)
    R = Resolver(T)

    # ---- structs, with layouts checked against cc
    ordered = []
    for cname in VALUE_STRUCTS + HANDLE_STRUCTS:
        if cname == "SDL_Surface":
            fields = parse_fields(re.search(r"struct SDL_Surface\s*\{([^{}]*)\}", hd.code).group(1))
        else:
            fields = parse_fields(T["struct"][cname])
        lay, size, al = layout(R, fields)
        STRUCT_INFO[pom_type_name(cname)] = (lay, size, al)
        ordered.append((cname, fields, lay, size, al))
    evt = []
    for cname, prefix in EVENT_STRUCTS:
        fields = parse_fields(T["struct"][cname])
        lay, size, al = layout(R, fields)
        evt.append((cname, prefix, lay, size))

    probes = ['#include <SDL3/SDL.h>', '#include <stddef.h>', '#include <stdio.h>', "int main(void){"]
    for cname, fields, lay, size, al in ordered:
        probes.append('printf("S %s %%zu\\n", sizeof(%s));' % (cname, cname))
        for n, ct, arr in fields:
            probes.append('printf("O %s %s %%zu\\n", offsetof(%s, %s));' % (cname, n, cname, n))
    for cname, prefix, lay, size in evt:
        probes.append('printf("S %s %%zu\\n", sizeof(%s));' % (cname, cname))
        for n, t, off in lay:
            probes.append('printf("O %s %s %%zu\\n", offsetof(%s, %s));' % (cname, n, cname, n))
    probes.append('printf("S SDL_Event %zu\\n", sizeof(SDL_Event));')
    probes.append("return 0;}")
    got = cc_run("\n".join(probes), subprocess.check_output(["pkg-config", "--cflags", "sdl3"], text=True).split())
    cs = {}
    for line in got.splitlines():
        p = line.split()
        if p[0] == "S": cs[(p[1],)] = int(p[2])
        else: cs[(p[1], p[2])] = int(p[3])
    for cname, fields, lay, size, al in ordered:
        assert cs[(cname,)] == size, (cname, cs[(cname,)], size)
        for n, t, off in lay: assert cs[(cname, n)] == off, (cname, n)
    for cname, prefix, lay, size in evt:
        assert cs[(cname,)] == size, (cname, cs[(cname,)], size)
        for n, t, off in lay: assert cs[(cname, n)] == off, (cname, n)
    assert cs[("SDL_Event",)] == 128

    # ---- constants
    cands = numeric_candidates(hd, T)
    src = ['#include <SDL3/SDL.h>', '#include <stdio.h>',
           '#define KIND(x) _Generic((x), int:"i", unsigned int:"u", long:"l", unsigned long:"ul", long long:"l", unsigned long long:"ul", default:"x")',
           '#define P(n) printf("%s %s %lld\\n", #n, KIND(n), (long long)(n));', "int main(void){"]
    src += ["P(%s)" % n for n in cands]
    src.append("return 0;}")
    consts = {}
    for line in cc_run("\n".join(src), subprocess.check_output(["pkg-config", "--cflags", "sdl3"], text=True).split()).splitlines():
        n, k, v = line.split(); v = int(v)
        if k == "x": continue
        ty = {"i": "i32", "u": "u32", "l": "i64", "ul": "u64"}[k]
        if k == "ul": v &= (1 << 64) - 1
        if k == "u" : v &= (1 << 32) - 1
        if n.startswith("SDL_EVENT_") and ty == "i32": ty = "u32"   # SDL_Event.type is Uint32
        consts[n] = (ty, v)
    strs = {n: b[1:-1] for n, b in hd.defines.items()
            if re.match(r'^"[^"\\]*"$', b) and (n.startswith("SDL_HINT_") or n.startswith("SDL_PROP_"))}

    def cname_to_pom(n):
        if n.startswith("SDLK_"): return "KEYCODE_" + n[5:]
        return n[4:]
    cp = {}
    for n, (ty, v) in consts.items():
        pn = cname_to_pom(n)
        if not re.match(r"^[A-Z][A-Z0-9_]*$", pn) or len(re.findall("[A-Z]", pn)) < 2: continue
        if pn in cp: continue
        cp[pn] = (ty, v)

    funcs, skipped = parse_functions(hd, R)
    # SDL_free is in stdinc: keep only wanted functions from there
    stdinc_only = set(re.findall(r"SDL_DECLSPEC[^;()]*?SDLCALL\s+(SDL_\w+)\s*\(", open(os.path.join(a.include, "SDL_stdinc.h")).read()))
    keep = []
    for f in funcs:
        if f[0] in stdinc_only and f[0] not in EXTRA_FUNCS: continue
        keep.append(f)
    funcs = keep

    # ---- emit
    o = []
    w = o.append
    w("// SDL3 for pomarlang. GENERATED by vendor/sdl3/gen.py from the SDL3 headers, version %s." % header_version(a.include))
    w("// Do not edit above the line 'Safe layer'. Call a raw function as #unsafe sdl3::name(...).")
    w("// A C bool is a bool, and a C handle is a *u8.")
    w('#library("SDL3")')
    w("")
    w("// ---- Constants: enums and #defines, C prefix SDL_ removed (SDLK_ becomes KEYCODE_).")
    for pn in sorted(cp, key=lambda k: (cp[k][1], k)) if False else sorted(cp):
        ty, v = cp[pn]
        w("pub let %s: %s = %s" % (pn, ty, "-%d" % -v if v < 0 else hex(v) if v > 255 else v))
    w("")
    w("// ---- Strings: hint names (for set_hint) and property names (for properties).")
    seen = set()
    for n in sorted(strs):
        pn = n[4:]
        if pn in seen: continue
        seen.add(pn)
        w('pub let %s: Str = "%s"' % (pn, strs[n]))
    w("")
    w("// ---- Structs, C layout.")
    w("")
    for cname, fields, lay, size, al in ordered:
        w("// " + STRUCT_DOC[cname])
        w("pub struct %s {" % pom_type_name(cname))
        for n, t, off in lay:
            w("    pub %s: %s" % (ident(snake(n)), t))
        w("}")
    w("")
    w("// SDL_Event is a 128 byte union, 8 aligned. Read it with the accessors below.")
    w("pub struct Event { pub raw: [16]u64 }")
    w("")
    w("// ---- Event accessors. Offsets come from the C headers (checked by gen.py).")
    w("fn ev_u64(event: *Event, off: int) -> u64 { return event.raw[off >> 3] >> #cast(u64, (off & 7) * 8) }")
    seen_acc = set()
    for cname, prefix, lay, size in evt:
        for n, t, off in lay:
            if n in EVENT_SKIP_MEMBERS: continue
            if cname == "SDL_CommonEvent" and n != "timestamp": continue
            an = prefix + snake(n)
            if cname == "SDL_CommonEvent": an = "event_timestamp"
            if an in seen_acc: continue
            seen_acc.add(an)
            w(event_accessor(an, t, off))
    w("pub fn event_type(event: *Event) -> u32 { return #cast(u32, event.raw[0]) }")
    w("")
    w("// ---- Functions.")
    for name, ret, params in funcs:
        fn = snake(name[4:])
        fn = ident(fn)
        ps = ", ".join("%s: %s" % p for p in params)
        w('#link("%s") pub %sextern fn %s(%s)%s' % (name, '#alloc ' if may_allocate(name) else '', fn, ps, " -> " + ret if ret else ""))
    w("")
    w("// ---- Safe layer (vendor/sdl3/helpers.pmr.part)")
    w(open(os.path.join(HERE, "helpers.pmr.part")).read())
    open(a.o, "w").write(broken_if_wide("\n".join(o)))
    # pomar fmt lines up the generated declarations, as the committed file has them
    pomar = os.path.join(HERE, "..", "..", "build", "pomar")
    if subprocess.run([pomar, "fmt", a.o], stdout=subprocess.DEVNULL).returncode != 0:
        sys.exit(f"{pomar} fmt failed on {a.o}")
    sys.stderr.write("%d constants, %d strings, %d functions, %d skipped\n" % (len(cp), len(seen), len(funcs), len(skipped)))
    with open(os.path.join(a.out, "sdl3", "skipped.txt"), "w") as f:
        for n, why in skipped:
            if n not in stdinc_only: f.write("%s: %s\n" % (n, why))

def header_version(inc):
    s = open(os.path.join(inc, "SDL_version.h")).read()
    g = lambda k: re.search(r"#define SDL_%s_VERSION\s+(\d+)" % k, s).group(1)
    return "%s.%s.%s" % (g("MAJOR"), g("MINOR"), g("MICRO"))

def event_accessor(an, t, off):
    word = "ev_u64(event, %d)" % off
    if t == "u64": expr = word
    elif t in ("u32", "u16", "u8"): expr = "#cast(%s, %s)" % (t, word)
    elif t == "i32": expr = "#bitcast(i32, #cast(u32, %s))" % word
    elif t == "i16": expr = "#bitcast(i16, #cast(u16, %s))" % word
    elif t == "i8": expr = "#bitcast(i8, #cast(u8, %s))" % word
    elif t == "f32": expr = "#bitcast(f32, #cast(u32, %s))" % word
    elif t == "bool": expr = "#cast(u8, %s) != 0" % word
    elif t == "i64": expr = "#bitcast(i64, %s)" % word
    elif t.startswith("*"): expr = "#bitcast(*u8, %s)" % word
    else: raise SystemExit("event field type " + t)
    rt = "bool" if t == "bool" else ("*u8" if t.startswith("*") else t)
    return "pub fn %s(event: *Event) -> %s { return %s }" % (an, rt, expr)

if __name__ == "__main__":
    main()
