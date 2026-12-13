#!/usr/bin/env python3
"""Generates vendor/raylib.pmr, vendor/raylib/raymath.pmr and vendor/raylib/raymath_glue.c
from raylib.h and raymath.h.   usage: gen.py [include-dir] [--out DIR]   (default /usr/include)
--out writes DIR/raylib.pmr and DIR/raylib/... instead of the vendor folder's (test/vendor_gen.sh compares them)."""
import argparse, os, re, subprocess, sys
sys.path.insert(0, os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
from alloc_effects import raylib_may_allocate as may_allocate

here = os.path.dirname(os.path.abspath(__file__))
vendor = os.path.dirname(here)
_args = argparse.ArgumentParser()
_args.add_argument("include", nargs="?", default="/usr/include")
_args.add_argument("--out", default=vendor)
_args = _args.parse_args()
inc = _args.include
out_dir = _args.out
os.makedirs(os.path.join(out_dir, "raylib"), exist_ok=True)
hdr = open(os.path.join(inc, "raylib.h")).read()
rmh = open(os.path.join(inc, "raymath.h")).read()

KEYWORDS = {"fn", "let", "mut", "set", "own", "if", "then", "else", "as", "loop", "while", "for", "in",
            "break", "continue", "return", "struct", "enum", "error", "import", "pub", "extern",
            "arena", "and", "or", "not", "orelse", "true", "false", "int", "uint", "usize", "isize", "i8",
            "i16", "i32", "i64", "u8", "u16", "u32", "u64", "f32", "f64", "bool", "none", "some", "ok", "err",
            "copy", "forget", "panic", "fmt", "len", "mem"}

# C typedef aliases the language has no syntax for: use the target type.
ALIAS = {"Texture2D": "Texture", "TextureCubemap": "Texture", "RenderTexture2D": "RenderTexture",
         "Quaternion": "Vector4", "Camera": "Camera3D", "ModelAnimPose": "Transform *",
         "rAudioBuffer": "void", "rAudioProcessor": "void"}
PRIM = {"void": "u8", "char": "u8", "unsigned char": "u8", "signed char": "i8", "short": "i16",
        "unsigned short": "u16", "int": "i32", "unsigned int": "u32", "unsigned": "u32", "long": "i64",
        "unsigned long": "u64", "long long": "i64", "unsigned long long": "u64", "float": "f32",
        "double": "f64", "bool": "bool", "size_t": "usize"}

# one-line docs for the generated declarations
STRUCT_DOC = {
    "Vector2": "A 2D vector, raylib's Vector2.",
    "Vector3": "A 3D vector, raylib's Vector3.",
    "Vector4": "A 4D vector, raylib's Vector4; also its Quaternion.",
    "Matrix": "A 4x4 float matrix, column major, OpenGL style, right-handed.",
    "Color": "An RGBA color, 8 bits per channel.",
    "Rectangle": "A rectangle: top-left corner x, y and its width and height.",
    "Image": "Pixel data in CPU memory.",
    "Texture": "A texture in GPU memory; also raylib's Texture2D and TextureCubemap.",
    "RenderTexture": "A framebuffer with a color and a depth texture, to draw into; also RenderTexture2D.",
    "NPatchInfo": "How to stretch a texture region as a 9-patch or 3-patch.",
    "GlyphInfo": "One font character: its code point, offsets, advance and image.",
    "Font": "A font: its texture atlas and the GlyphInfo of each character.",
    "Camera3D": "A 3D camera: position, target, up vector, fovy and projection; also raylib's Camera.",
    "Camera2D": "A 2D camera: offset, target, rotation and zoom.",
    "Mesh": "Vertex data in CPU memory and its vao/vbo ids on the GPU.",
    "Shader": "A shader program id and its uniform locations.",
    "MaterialMap": "One map of a Material: texture, color and value.",
    "Material": "A shader with its maps and parameters.",
    "Transform": "A translation, rotation and scale.",
    "BoneInfo": "A skeleton bone: its name and parent index.",
    "ModelSkeleton": "A model's bones and their bind pose.",
    "Model": "Meshes, materials, a transform and the skeleton for animation.",
    "ModelAnimation": "A named animation: one pose of bone transforms per keyframe.",
    "Ray": "A ray for raycasting: position and direction.",
    "RayCollision": "Where a ray hit: whether it did, distance, point and normal.",
    "BoundingBox": "An axis-aligned box: min and max corners.",
    "Wave": "Audio samples in CPU memory.",
    "AudioStream": "A stream of audio fed to the device.",
    "Sound": "A short sound, loaded whole into an AudioStream.",
    "Music": "Streamed audio, for anything longer than about 10 seconds.",
    "VrDeviceInfo": "A head-mounted display's parameters, for the VR simulator.",
    "VrStereoConfig": "The VR simulator's stereo rendering configuration.",
    "FilePathList": "A list of file paths, from load_directory_files or load_dropped_files.",
    "AutomationEvent": "One recorded input event: frame, type and parameters.",
    "AutomationEventList": "A list of recorded input events, for replay.",
}
ENUM_DOC = {
    "ConfigFlags": "Window config flags, bits for set_config_flags and set_window_state.",
    "TraceLogLevel": "Log levels, for set_trace_log_level, from most to least verbose.",
    "KeyboardKey": "Keyboard keys, US layout, for is_key_down and friends.",
    "MouseButton": "Mouse buttons, for is_mouse_button_down and friends.",
    "MouseCursor": "Mouse cursor shapes, for set_mouse_cursor.",
    "GamepadButton": "Gamepad buttons, for is_gamepad_button_down and friends.",
    "GamepadAxis": "Gamepad axes, for get_gamepad_axis_movement.",
    "MaterialMapIndex": "Indexes into Material.maps.",
    "ShaderLocationIndex": "Indexes into Shader.locs.",
    "ShaderUniformDataType": "Uniform types, for set_shader_value.",
    "ShaderAttributeDataType": "Vertex attribute types.",
    "PixelFormat": "Pixel formats of Image and Texture.",
    "TextureFilter": "Texture filter modes, for set_texture_filter.",
    "TextureWrap": "Texture wrap modes, for set_texture_wrap.",
    "CubemapLayout": "Cubemap image layouts, for load_texture_cubemap.",
    "FontType": "Font generation methods.",
    "BlendMode": "Color blending modes, for begin_blend_mode.",
    "Gesture": "Touch gestures, bits for set_gestures_enabled.",
    "CameraMode": "Camera modes, for update_camera.",
    "CameraProjection": "Camera projections, for Camera3D.projection.",
    "NPatchLayout": "N-patch layouts, for NPatchInfo.layout.",
    "#version": "raylib's version as numbers.",
    "#alias": "Old names raylib.h keeps for some of the constants above.",
}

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


def snake(n):
    n = re.sub(r"([a-z])([A-Z])", r"\1_\2", n)
    n = re.sub(r"([0-9])([A-Z][a-z])", r"\1_\2", n)
    n = re.sub(r"([A-Z]+)([A-Z][a-z])", r"\1_\2", n)
    return n.lower()

def ident(n):
    n = snake(n)
    return n + "_" if n in KEYWORDS else n

def strip_comments(s):
    return re.sub(r"//[^\n]*", "", s)

class Skip(Exception):
    pass

structs = {}

def ctype(t, field=False):
    """C type text -> pomarlang type text. Pointers in struct fields are *T, in params *T or *mut T."""
    t = t.strip()
    const = bool(re.search(r"\bconst\b", t))
    stars = t.count("*")
    base = re.sub(r"\bconst\b|\*", "", t).strip()
    base = re.sub(r"\s+", " ", base)
    if base.endswith("Callback") or base == "va_list":
        raise Skip(base)
    if base in ALIAS:
        a = ALIAS[base]
        stars += a.count("*")
        base = a.replace("*", "").strip()
    if base in PRIM:
        out = PRIM[base]
        if base == "void" and stars == 0:
            return None
    elif base in structs:
        out = base
    else:
        raise Skip("unknown type " + base)
    for i in range(stars):
        mut = (not field) and not (const and i == 0)
        out = ("*mut " if mut else "*") + out
    return out

# ---- structs
for m in re.finditer(r"typedef struct (\w+) \{(.*?)\n\} (\w+);", hdr, re.S):
    structs[m.group(1)] = None
struct_out = []
for m in re.finditer(r"typedef struct (\w+) \{(.*?)\n\} (\w+);", hdr, re.S):
    name, body = m.group(1), strip_comments(m.group(2))
    fields = []
    for decl in body.split(";"):
        decl = decl.strip()
        if not decl:
            continue
        # split "float m0, m4" / "char name[32]" / "Rectangle *recs"
        decl2 = re.sub(r"\s+", " ", decl)
        mm = re.match(r"^((?:const )?[A-Za-z_][\w ]*?(?: ?\*+)?) ?\b(\w+(?:\[\d+\])?(?:, ?\w+(?:\[\d+\])?)*)$", decl2)
        if not mm:
            raise SystemExit("cannot parse field: " + decl2)
        ty, names = mm.group(1), mm.group(2)
        for fn in [x.strip() for x in names.split(",")]:
            arr = re.match(r"(\w+)\[(\d+)\]", fn)
            fty = ctype(ty, field=True)
            if arr:
                fty, fn = "[%s]%s" % (arr.group(2), fty), arr.group(1)
            fields.append((ident(fn), fty))
    struct_out.append((name, fields))

# ---- enums and defines
consts = []      # (NAME, type, value text, group)
known = {}       # NAME -> (type, value)
def add_const(name, ty, val, group):
    if name in known:
        raise SystemExit("duplicate constant " + name)
    known[name] = (ty, val)
    consts.append((name, ty, val, group))

for m in re.finditer(r"typedef enum \{(.*?)\} (\w+);", hdr, re.S):
    ename = m.group(2)
    ty = "u32" if ename in ("ConfigFlags", "Gesture") else "i32"
    nxt = 0
    for line in strip_comments(m.group(1)).split("\n"):
        for ent in line.split(","):
            ent = ent.strip()
            if not ent:
                continue
            if "=" in ent:
                n, v = [x.strip() for x in ent.split("=", 1)]
                v = re.sub(r"\b([A-Z_][A-Z0-9_]*)\b", lambda k: str(known[k.group(1)][1]), v)
                nxt = eval(v)
            else:
                n = ent
            add_const(n.upper() if re.search(r'[0-9]x[0-9]', n) else n, ty, nxt, ename)
            nxt += 1

for m in re.finditer(r"^#define (\w+)\s+(\S+)\s*(?://.*)?$", hdr, re.M):
    n, v = m.groups()
    if n.startswith(("RL_", "RAYLIB_H")) or n in ("PI", "DEG2RAD", "RAD2DEG") or not re.fullmatch(r"[A-Z][A-Z0-9_]+", n):
        continue
    if re.fullmatch(r"\d+", v):
        add_const(n, "i32", int(v), "#version")
    elif v in known:
        add_const(n, known[v][0], known[v][1], "#alias")

colors = []
for m in re.finditer(r"^#define (\w+)\s+CLITERAL\(Color\)\{ (\d+), (\d+), (\d+), (\d+) \}", hdr, re.M):
    colors.append((m.group(1), m.groups()[1:]))

# ---- functions
def parse_funcs(text, api, strip=False):
    out = []
    for m in re.finditer(r"^%s\s+([\w\s\*]+?)(\w+)\(([^)]*)\)\s*(?:;|\n\{)" % api, text, re.M):
        rtype, name, params = m.groups()
        if "..." in params:
            out.append((name, None, "variadic"))
            continue
        try:
            ret = ctype(rtype)
            ps = []
            if params.strip() != "void":
                for p in params.split(","):
                    p = re.sub(r"\s+", " ", p.strip())
                    pm = re.match(r"^(.*?)(\w+)((?:\[\d*\])?)$", p.replace("*", "* "))
                    ty, pn, arr = pm.group(1), pm.group(2), pm.group(3)
                    t = ctype(ty)
                    if arr:
                        t = "*mut " + t if "const" not in ty else "*" + t
                    ps.append((ident(pn), t, pn))
            out.append((name, (ret, ps), None))
        except Skip as e:
            out.append((name, None, str(e)))
    return out

funcs = parse_funcs(hdr, "RLAPI")
mfuncs = [f for f in parse_funcs(rmh, "RMAPI")]

# functions that also get a Str-taking wrapper: the raw one becomes <name>_c
WRAP = ["InitWindow", "SetWindowTitle", "SetClipboardText", "DrawText", "DrawTextEx", "DrawTextPro",
        "MeasureText", "MeasureTextEx", "LoadImage", "LoadTexture", "LoadFont", "LoadSound", "LoadMusicStream",
        "LoadModel", "LoadWave", "ExportImage", "TakeScreenshot", "FileExists", "DirectoryExists",
        "LoadShader", "OpenURL", "ChangeDirectory"]

# wrappers that make a value are named on the type they make
WRAP_NAME = {"LoadShader": "Shader.load", "LoadImage": "Image.load", "LoadTexture": "Texture.load",
             "LoadFont": "Font.load", "LoadModel": "Model.load", "LoadWave": "Wave.load", "LoadSound": "Sound.load",
             "LoadMusicStream": "Music.load_music_stream", "MeasureTextEx": "Vector2.measure_text_ex"}
# parameters of the wrapped functions that are C strings, so the wrapper takes a Str
STR_PARAMS = ("text", "title", "file_name", "dir_path", "url", "vs_file_name", "fs_file_name", "dir", "file_type")

# Functions that return NULL on failure (a file not read, bad input, no memory), so the pomarlang side is ?*T.
NULLABLE_RETURN = {"LoadFileData", "LoadFileText", "LoadImageColors", "LoadImagePalette", "CompressData",
                   "DecompressData", "EncodeDataBase64", "DecodeDataBase64", "LoadWaveSamples", "LoadMaterials",
                   "LoadModelAnimations", "LoadFontData", "LoadCodepoints", "LoadUTF8", "LoadRandomSequence",
                   "MemAlloc", "MemRealloc", "GetClipboardText", "GetWindowHandle", "TextReplaceAlloc",
                   "TextInsertAlloc"}
# (function, C parameter) that raylib takes as NULL: a default shader stage, the default character set, no file.
NULLABLE_PARAM = {("LoadShader", "vsFileName"), ("LoadShader", "fsFileName"),
                  ("LoadShaderFromMemory", "vsCode"), ("LoadShaderFromMemory", "fsCode"),
                  ("LoadFontEx", "codepoints"), ("LoadFontFromMemory", "codepoints"), ("LoadFontData", "codepoints"),
                  ("LoadAutomationEventList", "fileName"), ("MemFree", "ptr")}

def nullable(name, sig):
    """sig with ?*T where raylib returns or takes NULL."""
    ret, ps = sig
    if name in NULLABLE_RETURN:
        if not (ret or "").startswith("*"): raise SystemExit("%s: NULLABLE_RETURN on a non-pointer" % name)
        ret = "?" + ret
    out = []
    for a, b, c in ps:
        if (name, c) in NULLABLE_PARAM:
            if not b.startswith("*"): raise SystemExit("%s.%s: NULLABLE_PARAM on a non-pointer" % (name, c))
            b = "?" + b
        out.append((a, b, c))
    return ret, out

def rt(t):
    return "" if t is None else " -> " + t

def gen_main():
    o = []
    w = o.append
    w("// raylib 6.2: all of raylib.h as plain bindings (structs pass by value), plus helpers that take Str.")
    w("// Generated by vendor/raylib/gen.py, so do not edit it. Function names go from CamelCase to snake_case.")
    w("// Enum values and defines keep their C names. A typedef alias (Texture2D, Camera, Quaternion) is its target type.")
    w("// Pointer fields are *T: to write through one, use #cast(*mut T, p).")
    w("// Variadic functions and functions that take C callbacks are not bound. The list at the bottom names them.")
    w('#library("raylib")')
    w("")
    w("// Pi and the factors from degrees to radians and back.")
    w("pub let PI: f32 = 3.14159265358979323846")
    w("pub let DEG2RAD: f32 = 0.017453292519943295")
    w("pub let RAD2DEG: f32 = 57.29577951308232")
    w("")
    for n, f in struct_out:
        w("// " + STRUCT_DOC[n])
        w("pub struct %s {" % n)
        for fn, ft in f:
            w("    pub %s: %s" % (fn, ft))
        w("}")
        w("")
    last = None
    for n, ty, v, group in consts:
        if group != last:
            if last is not None:
                w("")
            w("// " + ENUM_DOC[group])
            last = group
        w("pub let %s: %s = %s" % (n, ty, v))
    w("")
    w("// raylib's predefined colors.")
    for n, (r, g, b, a) in colors:
        w("pub let %s: Color = Color(r = %s, g = %s, b = %s, a = %s)" % (n, r, g, b, a))
    w("")
    skipped = []
    wrapped = []
    for name, sig, why in funcs:
        if sig is None:
            skipped.append((name, why))
            continue
        sig = nullable(name, sig)
        ret, ps = sig
        sn = snake(name)
        if name in WRAP:
            sn += "_c"
            wrapped.append((name, sig))
        w('#link("%s") pub %sextern fn %s(%s)%s' % (name, '#alloc ' if may_allocate(name) else '', sn, ", ".join("%s: %s" % (a, b) for a, b, _ in ps), rt(ret)))
    w("")
    w("// ---- helpers over Str")
    w("")
    w("// text with a NUL byte at the end, for passing to C; none for none.")
    w("fn cstr_or_none(allocator: *mut mem::Allocator, text: ?Str) -> ?*u8 {")
    w("    let present = text orelse return none")
    w("    return present.to_cstr(mut allocator).ptr()")
    w("}")
    w("")
    for name, (ret, ps) in wrapped:
        for a, b, _ in ps:
            if b in ("*u8", "?*u8") and a not in STR_PARAMS:
                raise SystemExit("wrapper %s: unhandled *u8 param %s" % (name, a))
        is_str = lambda a, b: b in ("*u8", "?*u8") and a in STR_PARAMS
        str_type = lambda b: "?Str" if b.startswith("?") else "Str"
        to_c = lambda a, b: ("cstr_or_none(mut allocator, %s)" if b.startswith("?") else "%s.to_cstr(mut allocator).ptr()") % a
        params = ", ".join(["allocator: *mut mem::Allocator"] + ["%s: %s" % (a, str_type(b) if is_str(a, b) else b) for a, b, _ in ps])
        call = ", ".join(to_c(a, b) if is_str(a, b) else a for a, b, _ in ps)
        sn = snake(name)
        alloc = "#alloc " if may_allocate(name) else ""
        w("// Calls %s_c with Str arguments in place of its C strings%s." % (sn, ", none for NULL" if any(b == "?*u8" for _, b, _ in ps) else ""))
        w("// cost: allocates a NUL-terminated copy of each Str in allocator")
        w("pub %sfn %s(%s)%s {" % (alloc, WRAP_NAME.get(name, sn), params, rt(ret)))
        w("    %s%s#unsafe %s_c(%s)" % ("return " if ret else "", alloc, sn, call))
        w("}")
        w("")
    w("// Views the bytes of a C string as a Str, without copying them. The Str is valid only as long as the C memory is.")
    w("// Unsafe: c_string must point at a nul-terminated string. It reads at most 2^30 bytes.")
    w("pub #unsafe fn str_from_c(c_string: *u8) -> Str {")
    w("    return #unsafe Str.from_cstr(c_string, 1 << 30)")
    w("}")
    w("")
    w("// Left out:")
    for n, why in skipped:
        w("//   %s (%s)" % (n, why))
    return "\n".join(o) + "\n"

def gen_math():
    o = []
    w = o.append
    w("// raymath.h: vectors, matrices and quaternions. The header's functions are static inline, so C cannot link")
    w("// them directly. raymath_glue.c wraps each one in a plain function.")
    w("// Generated by vendor/raylib/gen.py, do not edit.")
    w('#library("raylib")')
    w('#c_source("raymath_glue.c")')
    w("")
    w('import "vendor/raylib"')
    w("")
    w("// The tolerance of raymath's float comparisons.")
    w("pub let EPSILON: f32 = 0.000001")
    w("")
    g = []
    gw = g.append
    gw("// Generated by vendor/raylib/gen.py, do not edit. Plain wrappers for raymath.h's static inline functions.")
    gw("#include <raylib.h>")
    gw("#include <raymath.h>")
    gw("")
    left = []
    for name, sig, why in mfuncs:
        if sig is None:
            left.append((name, why))
            continue
        ret, ps = sig
        # pomarlang type -> C type text for the glue is the original one: rebuild from the header line
        m = re.search(r"^RMAPI ([\w\s\*]+?)%s\(([^)]*)\)" % name, rmh, re.M)
        cret, cps = m.group(1).strip(), m.group(2).strip()
        pn = ", ".join(x for _, _, x in ps)
        gw("%s pm_%s(%s) { %s%s(%s); }" % (cret, name, cps, "" if cret == "void" else "return ", name, pn))
        def mod(t):
            return re.sub(r"\b(Vector[234]|Matrix|Color|Rectangle|Quaternion)\b", lambda k: "raylib::" + ALIAS.get(k.group(1), k.group(1)), t)
        w('#link("pm_%s") pub extern fn %s(%s)%s' % (name, snake(name), ", ".join("%s: %s" % (a, mod(b)) for a, b, _ in ps),
                                                       rt(mod(ret) if ret else None)))
    w("")
    w("// Left out:")
    for n, why in left:
        w("//   %s (%s)" % (n, why))
    return "\n".join(o) + "\n", "\n".join(g) + "\n"

open(os.path.join(out_dir, "raylib.pmr"), "w").write(broken_if_wide(gen_main()))
pm, glue = gen_math()
open(os.path.join(out_dir, "raylib", "raymath.pmr"), "w").write(broken_if_wide(pm))
open(os.path.join(out_dir, "raylib", "raymath_glue.c"), "w").write(glue)
# pomar fmt lines up the generated declarations, as the committed files have them
pomar = os.path.join(vendor, "..", "build", "pomar")
for out in (os.path.join(out_dir, "raylib.pmr"), os.path.join(out_dir, "raylib", "raymath.pmr")):
    if subprocess.run([pomar, "fmt", out], stdout=subprocess.DEVNULL).returncode != 0:
        sys.exit("%s fmt failed on %s" % (pomar, out))
