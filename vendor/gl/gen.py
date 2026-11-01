#!/usr/bin/env python3
"""Generates vendor/gl.pmr and vendor/gl/loader.c from Khronos gl.xml (GL 1.0 - 4.6, core profile).

    python3 -I vendor/gl/gen.py [path/to/gl.xml]

Without an argument the pinned gl.xml is downloaded (and checked) into the system temp dir.
Hand-written parts: base.pmr (the original binding's names and types, win over generated ones)
and helpers.pmr (safe wrappers).
"""
import hashlib, os, re, sys, tempfile, urllib.request
import xml.etree.ElementTree as ET

COMMIT = "1cdd228e34966dd6b95bd203e9f84faba0f371a1"
SHA256 = "b9ca2cfa5c676e901c20d34af3407f1687cde0f1336a5ff7a8974d04c7494ad3"
URL = f"https://raw.githubusercontent.com/KhronosGroup/OpenGL-Registry/{COMMIT}/xml/gl.xml"
HERE = os.path.dirname(os.path.abspath(__file__))
MAX_VERSION = (4, 6)

def without_module_doc(src):
    """The source minus its module doc: the top comment block when a blank line follows it."""
    return re.sub(r"\A(?://[^\n]*\n)+\n", "", src)

def fetch():
    if len(sys.argv) > 1:
        return sys.argv[1]
    path = os.path.join(tempfile.gettempdir(), f"gl-{COMMIT[:8]}.xml")
    if not os.path.exists(path):
        urllib.request.urlretrieve(URL, path)
    if hashlib.sha256(open(path, "rb").read()).hexdigest() != SHA256:
        sys.exit(f"{path}: not the pinned gl.xml")
    return path

# C type -> (pomarlang type, C type)
SCALARS = {
    "GLenum": "u32", "GLboolean": "u8", "GLbitfield": "u32", "GLbyte": "i8", "GLubyte": "u8",
    "GLshort": "i16", "GLushort": "u16", "GLint": "i32", "GLuint": "u32", "GLsizei": "i32",
    "GLfloat": "f32", "GLclampf": "f32", "GLdouble": "f64", "GLclampd": "f64", "GLchar": "u8",
    "GLhalf": "u16", "GLint64": "i64", "GLuint64": "u64", "GLintptr": "i64", "GLsizeiptr": "i64",
    "GLfixed": "i32", "void": "u8",
}
HANDLES = {"GLsync": "*u8"}       # opaque pointers by value
CALLBACKS = {"GLDEBUGPROC"}       # no function pointers in pomarlang: C glue only
KEYWORDS = set("""fn let mut set own if then else as loop while for in break continue return struct union error
import pub static extern arena and or not orelse true false int uint usize isize i8 i16 i32 i64 u8 u16 u32 u64
f32 f64 bool""".split())

# WebGL2 is GLES 3.0 without these, plus a few desktop calls it has under its own name
WEBGL_LACKS = {"glMapBufferRange", "glFlushMappedBufferRange", "glUnmapBuffer", "glGetBufferPointerv",
               "glReleaseShaderCompiler", "glShaderBinary", "glGetProgramBinary", "glProgramBinary",
               "glProgramParameteri"}
WEBGL_EXTRA = {"glClearDepth", "glDepthRange", "glGetBufferSubData"}
WEBGL_IN_C = {"glGetString", "glGetStringi"}   # their strings must live in wasm memory

# one capital letter plus digits reads as a type name in pomarlang
RENAMED = {"R8": "RED8", "R16": "RED16"}

def snake(cname):
    n = cname[2:]                                   # glTexImage2D -> TexImage2D
    n = re.sub(r"([a-z])([123])D", r"\1_\2d_", n)   # 2D is a word of its own
    n = re.sub(r"([a-z0-9])([A-Z])", r"\1_\2", n)
    n = re.sub(r"([A-Z]+)([A-Z][a-z])", r"\1_\2", n)
    return re.sub(r"_+", "_", n).strip("_").lower()

def parse_type(el, name_el):
    """Decl text of a proto/param without its name: (base type, pointer depth, const-before-first-star)."""
    parts = [el.text or ""]
    for c in el:
        if c is name_el:
            parts.append(c.tail or "")
            continue
        parts.append(c.text or "")
        parts.append(c.tail or "")
    decl = " ".join(parts)
    base = re.search(r"\b(GL\w+|void)\b", decl).group(1)
    depth = decl.count("*")
    first_const = "const" in decl.split("*")[0]
    return base, depth, first_const, decl

def pomar_type(base, depth, first_const):
    """The pomarlang type, or None when it cannot cross."""
    if base in CALLBACKS:
        return None
    if base in HANDLES:
        if depth == 0: return HANDLES[base]
        return "*mut " * 1 + HANDLES[base]
    t = SCALARS[base]
    if depth == 0: return t
    if depth == 1: return ("*" if first_const else "*mut ") + t
    return "*mut " + "*" + ("" if first_const else "mut ") + t

def c_decl(base, decl):
    return re.sub(r"\s+", " ", decl).strip()

def main():
    root = ET.parse(fetch()).getroot()

    # --- what the core profile of GL 1.0 - 4.6 contains
    cmds, enums = [], []
    for f in root.findall("feature"):
        if f.get("api") != "gl": continue
        v = tuple(int(x) for x in f.get("number").split("."))
        if v > MAX_VERSION: continue
        for r in f:
            if r.tag == "require" and r.get("profile") in (None, "core"):
                for c in r:
                    if c.tag == "command" and c.get("name") not in cmds: cmds.append(c.get("name"))
                    if c.tag == "enum" and c.get("name") not in enums: enums.append(c.get("name"))
            elif r.tag == "remove" and r.get("profile") == "core":
                for c in r:
                    if c.tag == "command" and c.get("name") in cmds: cmds.remove(c.get("name"))
                    if c.tag == "enum" and c.get("name") in enums: enums.remove(c.get("name"))

    # --- what WebGL2 offers (GLES 3.0 is a subset of core 4.6)
    gles3 = set()
    for f in root.findall("feature"):
        if f.get("api") == "gles2" and tuple(int(x) for x in f.get("number").split(".")) <= (3, 0):
            for r in f.findall("require"):
                gles3.update(c.get("name") for c in r if c.tag == "command")
    webgl = [n for n in cmds if (n in gles3 or n in WEBGL_EXTRA) and n not in WEBGL_LACKS | WEBGL_IN_C]

    # --- enum values
    values = {}
    for e in root.iter("enum"):
        if e.get("value") is None or e.get("api") in ("gles1", "gles2", "glsc2"): continue
        values.setdefault(e.get("name"), (e.get("value"), e.get("type")))

    # --- commands
    defs = {}
    for c in root.find("commands"):
        proto = c.find("proto")
        name_el = proto.find("name")
        defs[name_el.text] = (c, proto, name_el)

    # --- hand-written names win
    base_src = without_module_doc(open(os.path.join(HERE, "base.pmr")).read())
    taken_consts = set(re.findall(r"^pub static (\w+)", base_src, re.M))
    taken_fns = set(re.findall(r"extern fn (\w+)", base_src))
    base_links = set(re.findall(r'#link\("(gl\w+)"\)', base_src))
    base_src = re.sub(r'#link\("(gl\w+)"\)', r'#link("pomar_\1")', base_src)
    for l in base_links:
        if l not in cmds: sys.exit(f"base.pmr links {l}, which is not in core GL")

    consts = []
    for n in enums:
        if n not in values: sys.exit(f"no value for {n}")
        short = RENAMED.get(n[3:], n[3:].upper())
        if short[0].isdigit(): sys.exit(f"{n}: name starts with a digit")
        if short in taken_consts: continue
        val, ty = values[n]
        consts.append((short, "u64" if ty == "ull" else "u32", val))

    fns, skipped, cwrap = [], [], []
    seen = set(taken_fns)
    for n in cmds:
        c, proto, name_el = defs[n]
        rbase, rdepth, rconst, rdecl = parse_type(proto, name_el)
        params = []
        for p in c.findall("param"):
            pn = p.find("name")
            base, depth, const, decl = parse_type(p, pn)
            params.append((pn.text, base, depth, const, decl))
        # C side: every command gets a wrapper
        cret = c_decl(rbase, rdecl)
        cparams = [c_decl(b, d) + " " + (nm if nm not in ("near", "far") else nm + "_") for nm, b, _, _, d in params]
        cwrap.append((n, cret, [c_decl(b, d) for _, b, _, _, d in params], [nm if nm not in ("near", "far") else nm + "_" for nm, *_ in params]))
        # pomarlang side
        pname = snake(n)
        types = [pomar_type(b, d, k) for _, b, d, k, _ in params]
        ret = pomar_type(rbase, rdepth, rconst)
        if None in types or (ret is None):
            skipped.append(n); continue
        if pname in seen: 
            if pname not in taken_fns: sys.exit(f"duplicate name {pname}")
            continue
        seen.add(pname)
        args = ", ".join(f"{(nm + '_') if nm in KEYWORDS else nm}: {t}" for (nm, *_), t in zip(params, types))
        r = "" if rbase == "void" and rdepth == 0 else f" -> {ret}"
        fns.append(f'#link("pomar_{n}") pub extern fn {pname}({args}){r}')

    # --- vendor/gl.pmr
    out = []
    out.append("// OpenGL 1.0 - 4.6, core profile. Generated by vendor/gl/gen.py from Khronos gl.xml; do not edit.")
    out.append("// Functions are loaded on first use (vendor/gl/loader.c), so nothing needs calling after the context exists.")
    out.append("// Names: gl prefix dropped and snake_case (glDrawArrays -> draw_arrays), GL_ dropped from constants.")
    out.append("// GL_R8 and GL_R16 are RED8 and RED16: one capital letter and digits would read as a type name.")
    out.append("// Constants are u32 (u64 for TIMEOUT_IGNORED); to a GLint parameter write #cast(i32, X), the few")
    out.append("// the original binding typed i32 (NEAREST, LINEAR, REPEAT, CLAMP_TO_EDGE, RGBA8, ...) stay as they were.")
    out.append("// Callback functions (glDebugMessageCallback) are left out; see debug_output.")
    out.append('#library("GL", only = linux)')
    out.append('#library("dl", only = linux)')
    out.append('#framework("OpenGL", only = macos)')
    out.append('#c_source("gl/loader.c")')
    out.append("")
    out.append(base_src.rstrip())
    out.append("")
    out.append(f"// --- constants: {len(consts)} more from gl.xml")
    for n, t, v in consts: out.append(f"pub static {n}: {t} = {v}")
    out.append("")
    out.append(f"// --- functions: {len(fns)} more from gl.xml")
    out.extend(fns)
    out.append("")
    out.append(without_module_doc(open(os.path.join(HERE, "helpers.pmr")).read()).rstrip())
    out.append("")
    open(os.path.join(HERE, "..", "gl.pmr"), "w").write("\n".join(out))

    # --- vendor/gl/loader.c
    L = []
    L.append("// Generated by vendor/gl/gen.py from Khronos gl.xml; do not edit.")
    L.append("// One wrapper per GL 1.0 - 4.6 core function, pomar_glFoo, that finds glFoo on its first call.")
    L.append("// Under wasm32 the WebGL2 subset is imported from the host instead, and the rest stops the program.")
    L.append(LOADER_HEAD)
    L.append("/* imported from the host as pomar_glFoo, see rt/wasm/webgl.mjs:")
    for i in range(0, len(webgl), 8): L.append("   " + " ".join(webgl[i:i + 8]))
    L.append("*/")
    for n, ret, ptypes, pnames in cwrap:
        if n in webgl or n in WEBGL_IN_C: continue
        plist = ", ".join(f"{t} {nm}" for t, nm in zip(ptypes, pnames)) or "void"
        L.append(f"{ret} pomar_{n}({plist}) {{ PMR_GL_LACKS(\"{n}\"); }}")
    L.append(LOADER_NATIVE)
    for n, ret, ptypes, pnames in cwrap:
        plist = ", ".join(f"{t} {nm}" for t, nm in zip(ptypes, pnames)) or "void"
        tlist = ", ".join(ptypes) or "void"
        call = f"p_{n}(" + ", ".join(pnames) + ")"
        body = call + ";" if ret == "void" else "return " + call + ";"
        L.append(f"static {ret} (APIENTRY *p_{n})({tlist});")
        L.append(f"{ret} pomar_{n}({plist}) {{ if (!p_{n}) p_{n} = pomar_gl_need(\"{n}\"); {body} }}")
    L.append(LOADER_TAIL)
    open(os.path.join(HERE, "loader.c"), "w").write("\n".join(L))
    print(f"{len(consts)} constants, {len(fns)} functions, {len(cwrap)} wrappers, {len(webgl)} from WebGL2; skipped for pomarlang: {skipped}")

LOADER_HEAD = r'''
#ifdef __wasm__
#define APIENTRY
#else
#include <stdio.h>
#include <stdlib.h>
#ifdef _WIN32
#include <windows.h>
#else
#include <dlfcn.h>
#define APIENTRY
#endif
#endif

typedef unsigned int GLenum;
typedef unsigned char GLboolean;
typedef unsigned int GLbitfield;
typedef signed char GLbyte;
typedef unsigned char GLubyte;
typedef short GLshort;
typedef unsigned short GLushort;
typedef int GLint;
typedef unsigned int GLuint;
typedef int GLsizei;
typedef float GLfloat;
typedef float GLclampf;
typedef double GLdouble;
typedef double GLclampd;
typedef char GLchar;
typedef unsigned short GLhalf;
typedef long long GLint64;
typedef unsigned long long GLuint64;
typedef long long GLintptr;
typedef long long GLsizeiptr;
typedef int GLfixed;
typedef struct __GLsync *GLsync;
typedef void (APIENTRY *GLDEBUGPROC)(GLenum source, GLenum type, GLuint id, GLenum severity, GLsizei length, const GLchar *message, const void *userParam);

#ifdef __wasm__
/* host imports from rt/wasm/webgl.mjs */
__attribute__((noreturn)) void pmr_gl_unavailable(const char *name, int len);
int pmr_gl_string(GLenum name, int index, char *buf, int cap);
#define PMR_GL_LACKS(f) pmr_gl_unavailable(f, sizeof f - 1)

/* GL hands out strings that stay valid, so each one is copied into wasm memory once. */
static char pmr_gl_strs[16384];
static int pmr_gl_used, pmr_gl_nseen;
static struct { GLenum name; int index, at; } pmr_gl_seen[256];
static const GLubyte *pmr_gl_string_of(GLenum name, int index) {
	for (int i = 0; i < pmr_gl_nseen; i++)
		if (pmr_gl_seen[i].name == name && pmr_gl_seen[i].index == index) return (const GLubyte *)pmr_gl_strs + pmr_gl_seen[i].at;
	if (pmr_gl_nseen == 256) return 0;
	int n = pmr_gl_string(name, index, pmr_gl_strs + pmr_gl_used, (int)sizeof pmr_gl_strs - pmr_gl_used - 1);
	if (n < 0) return 0;
	int at = pmr_gl_used;
	pmr_gl_strs[at + n] = 0;
	pmr_gl_used += n + 1;
	pmr_gl_seen[pmr_gl_nseen].name = name; pmr_gl_seen[pmr_gl_nseen].index = index; pmr_gl_seen[pmr_gl_nseen++].at = at;
	return (const GLubyte *)pmr_gl_strs + at;
}
const GLubyte *pomar_glGetString(GLenum name) { return pmr_gl_string_of(name, -1); }
const GLubyte *pomar_glGetStringi(GLenum name, GLuint index) { return pmr_gl_string_of(name, (int)index); }
void pomar_gl_debug_output(void) { PMR_GL_LACKS("glDebugMessageCallback (gl::debug_output)"); }
'''

LOADER_NATIVE = r'''#else
/* The platform's way to a GL function by name. Needs a current context for anything past GL 1.1. */
#if defined(_WIN32)
static void *pomar_gl_proc(const char *name) {
	static HMODULE lib;
	static void *(WINAPI *wgl)(const char *);
	void *p = 0;
	if (!lib) {
		lib = LoadLibraryA("opengl32.dll");
		if (lib) wgl = (void *(WINAPI *)(const char *))GetProcAddress(lib, "wglGetProcAddress");
	}
	if (!lib) return 0;
	if (wgl) p = wgl(name);
	/* wglGetProcAddress signals failure with 0, 1, 2, 3 or -1; GL 1.1 lives in opengl32 itself */
	if (p == 0 || p == (void *)1 || p == (void *)2 || p == (void *)3 || p == (void *)-1) p = (void *)GetProcAddress(lib, name);
	return p;
}
#elif defined(__APPLE__)
static void *pomar_gl_proc(const char *name) {
	static void *lib;
	if (!lib) lib = dlopen("/System/Library/Frameworks/OpenGL.framework/OpenGL", RTLD_LAZY);
	return lib ? dlsym(lib, name) : 0;
}
#else
static void *pomar_gl_proc(const char *name) {
	static void *lib;
	static void *(*glx)(const unsigned char *);
	void *p = 0;
	if (!lib) {
		lib = dlopen("libGL.so.1", RTLD_LAZY | RTLD_GLOBAL);
		if (!lib) lib = dlopen("libGL.so", RTLD_LAZY | RTLD_GLOBAL);
		if (!lib) lib = dlopen("libOpenGL.so.0", RTLD_LAZY | RTLD_GLOBAL);
		if (!lib) return 0;
		*(void **)&glx = dlsym(lib, "glXGetProcAddressARB");
		if (!glx) *(void **)&glx = dlsym(lib, "glXGetProcAddress");
	}
	if (glx) p = glx((const unsigned char *)name);
	if (!p) p = dlsym(lib, name);
	return p;
}
#endif

static void *pomar_gl_need(const char *name) {
	void *p = pomar_gl_proc(name);
	if (!p) {
		fprintf(stderr, "OpenGL: %s is not available (no context, or the driver is too old)\n", name);
		exit(1);
	}
	return p;
}
'''

LOADER_TAIL = r'''
static void APIENTRY pomar_gl_debug_print(GLenum source, GLenum type, GLuint id, GLenum severity, GLsizei length, const GLchar *message, const void *user) {
	(void)source; (void)type; (void)id; (void)length; (void)user;
	fprintf(stderr, "GL %s: %s\n", severity == 0x9146 ? "high" : severity == 0x9147 ? "medium" : severity == 0x9148 ? "low" : "note", message);
}

/* Prints driver messages to stderr (GL 4.3, or a debug context for best results). */
void pomar_gl_debug_output(void) {
	pomar_glEnable(0x92E0);   /* GL_DEBUG_OUTPUT */
	pomar_glEnable(0x8242);   /* GL_DEBUG_OUTPUT_SYNCHRONOUS */
	pomar_glDebugMessageCallback(pomar_gl_debug_print, 0);
}
#endif
'''

main()
