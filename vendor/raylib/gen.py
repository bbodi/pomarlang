#!/usr/bin/env python3
"""Generates vendor/raylib.pmr, vendor/raylib/raymath.pmr and vendor/raylib/raymath_glue.c
from raylib.h and raymath.h.   usage: gen.py [include-dir]   (default /usr/include)"""
import os, re, sys

inc = sys.argv[1] if len(sys.argv) > 1 else "/usr/include"
here = os.path.dirname(os.path.abspath(__file__))
vendor = os.path.dirname(here)
hdr = open(os.path.join(inc, "raylib.h")).read()
rmh = open(os.path.join(inc, "raymath.h")).read()

KEYWORDS = {"fn", "let", "mut", "set", "own", "if", "then", "else", "as", "loop", "while", "for", "in",
            "break", "continue", "return", "struct", "union", "error", "import", "pub", "static", "extern",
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
        mm = re.match(r"^(.*?[\s\*])(\w+(?:\s*,\s*\w+)*)$", decl.replace("*", "* "), re.S)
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
enum_names = set()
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

defines = []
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

def rt(t):
    return "" if t is None else " -> " + t

def gen_main():
    o = []
    w = o.append
    w("// raylib 6.2: the whole of raylib.h as plain bindings (structs cross by value), plus Str-taking helpers.")
    w("// Generated by vendor/raylib/gen.py, do not edit. Functions are CamelCase -> snake_case, enums and")
    w("// defines keep their names without a prefix change, typedef aliases (Texture2D, Camera, Quaternion) are")
    w("// their target type. Pointer fields are *T: #cast(*mut T, p) to write through them.")
    w("// Not bound: variadic functions and the ones taking C callbacks (listed at the bottom).")
    w('#library("raylib")')
    w("")
    w("// Pi and the factors from degrees to radians and back.")
    w("pub static PI: f32 = 3.14159265358979323846")
    w("pub static DEG2RAD: f32 = 0.017453292519943295")
    w("pub static RAD2DEG: f32 = 57.29577951308232")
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
        w("pub static %s: %s = %s" % (n, ty, v))
    w("")
    w("// raylib's predefined colors.")
    for n, (r, g, b, a) in colors:
        w("pub static %s: Color = Color(r = %s, g = %s, b = %s, a = %s)" % (n, r, g, b, a))
    w("")
    skipped = []
    wrapped = []
    for name, sig, why in funcs:
        if sig is None:
            skipped.append((name, why))
            continue
        ret, ps = sig
        sn = snake(name)
        if name in WRAP:
            sn += "_c"
            wrapped.append((name, sig))
        w('#link("%s") pub extern fn %s(%s)%s' % (name, sn, ", ".join("%s: %s" % (a, b) for a, b, _ in ps), rt(ret)))
    w("")
    w("// ---- helpers over Str")
    w("")
    w("// A NUL-terminated copy of s for C.")
    w("pub fn cstr(s: Str) -> *u8 {")
    w("    let mut b = Array(u8).with_cap(s.len() + 1)")
    w("    for c in s.as_bytes() { push(&mut b, c) }")
    w("    push(&mut b, 0)")
    w("    return b.ptr()")
    w("}")
    w("")
    for name, (ret, ps) in wrapped:
        params = ", ".join("%s: %s" % (a, "Str" if b == "*u8" and "text" in a or b == "*u8" and a in
                                       ("title", "file_name", "dir_path", "url", "vs_file_name", "fs_file_name", "dir", "file_type") else b)
                           for a, b, _ in ps)
        call = ", ".join("cstr(%s)" % a if (b == "*u8" and (a in ("text", "title", "file_name", "dir_path", "url", "vs_file_name", "fs_file_name", "dir", "file_type"))) else a for a, b, _ in ps)
        for a, b, _ in ps:
            if b == "*u8" and a not in ("text", "title", "file_name", "dir_path", "url", "vs_file_name", "fs_file_name", "dir", "file_type"):
                raise SystemExit("wrapper %s: unhandled *u8 param %s" % (name, a))
        sn = snake(name)
        w("// %s_c with Str in place of the C strings." % sn)
        w("// cost: a NUL-terminated copy of each Str, in the current arena")
        w("pub fn %s(%s)%s {" % (sn, params, rt(ret)))
        w("    %s#unsafe %s_c(%s)" % ("return " if ret else "", sn, call))
        w("}")
        w("")
    w("// Bytes of a C string as a Str, no copy. Valid while the C memory is.")
    w("pub #unsafe fn str_from_c(p: *u8) -> Str {")
    w("    return #unsafe Str.from_cstr(p, 1 << 30)")
    w("}")
    w("")
    w("// Left out:")
    for n, why in skipped:
        w("//   %s (%s)" % (n, why))
    return "\n".join(o) + "\n"

def gen_math():
    o = []
    w = o.append
    w("// raymath.h: vectors, matrices and quaternions. The header's functions are static inline, so they are")
    w("// reached through raymath_glue.c. Generated by vendor/raylib/gen.py, do not edit.")
    w('#library("raylib")')
    w('#c_source("raymath_glue.c")')
    w("")
    w('import "vendor/raylib"')
    w("")
    w("// The tolerance of raymath's float comparisons.")
    w("pub static EPSILON: f32 = 0.000001")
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
        def q(t):
            return t.replace("Vector2", "raylib::Vector2") if False else t
        def mod(t):
            return re.sub(r"\b(Vector[234]|Matrix|Color|Rectangle|Quaternion)\b", lambda k: "raylib::" + ALIAS.get(k.group(1), k.group(1)), t)
        w('#link("pm_%s") pub extern fn %s(%s)%s' % (name, snake(name), ", ".join("%s: %s" % (a, mod(b)) for a, b, _ in ps),
                                                       rt(mod(ret) if ret else None)))
    w("")
    w("// Left out:")
    for n, why in left:
        w("//   %s (%s)" % (n, why))
    return "\n".join(o) + "\n", "\n".join(g) + "\n"

open(os.path.join(vendor, "raylib.pmr"), "w").write(gen_main())
pm, glue = gen_math()
open(os.path.join(here, "raymath.pmr"), "w").write(pm)
open(os.path.join(here, "raymath_glue.c"), "w").write(glue)
