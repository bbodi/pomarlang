#!/usr/bin/env python3
"""Generates test/ok/ffi_abi.pmr, test/ok/c/abi.c and test/ok/ffi_abi.out (the ABI matrix).
Run from the repo root: python3 test/abi/gen.py. The generated files are committed; this is how
they are made. Every struct has values 1, 2, 3 (a deterministic pattern with negative numbers and
high bits set); C and pomarlang both build and check them, so a mismatch shows on both sides."""
import struct as pystruct

# ---- types: name -> (pomar type, C type, kind) ----
SC = {
    'i8': ('i8', 'int8_t', 'i'), 'u8': ('u8', 'uint8_t', 'i'), 'i16': ('i16', 'int16_t', 'i'),
    'u16': ('u16', 'uint16_t', 'i'), 'i32': ('i32', 'int32_t', 'i'), 'u32': ('u32', 'uint32_t', 'i'),
    'i64': ('i64', 'int64_t', 'i'), 'f32': ('f32', 'float', 'f'), 'f64': ('f64', 'double', 'f'),
    'bool': ('bool', 'bool', 'b'),
}
RANGE = {'i8': (-128, 127), 'u8': (0, 255), 'i16': (-32768, 32767), 'u16': (0, 65535),
         'i32': (-2**31, 2**31 - 1), 'u32': (0, 2**32 - 1), 'i64': (-2**63, 2**63 - 1)}
HI = {'i8': [-100, 77, -3], 'u8': [0xF0, 0x81, 0x0E], 'i16': [-30000, 12345, -2],
      'u16': [0xFFF1, 0x8001, 300], 'i32': [-2000000000, 1999999999, -77],
      'u32': [4000000000, 0x80000001, 70000],
      'i64': [-1234567890123456789, 0x7EDCBA9876543210, -0x0123456789ABCDEF]}

def scalar_val(t, seed):
    """seed is any int; picks one of three patterns per type, shifted a little by the seed"""
    k = seed % 3
    if SC[t][2] == 'i':
        lo, hi = RANGE[t]
        v = HI[t][k]
        if seed >= 3:  # nudge, staying in range
            v = v - 1 if v > lo else v + 1
        return v
    if SC[t][2] == 'f':
        return [-1.5, 1234.25, 0.0078125 * (3 + seed % 7)][k] * (1 if seed < 3 else -1)
    return (seed // 2) % 2 == 0 if t == 'bool' else seed % 2 == 0

def lit_p(t, v):
    if SC[t][2] == 'b': return 'true' if v else 'false'
    if SC[t][2] == 'f': return repr(float(v))
    if SC[t][2] == 'i':
        if v == -2**63: return '(-9223372036854775807 - 1)'
        return str(v)
def lit_c(t, v):
    if SC[t][2] == 'b': return 'true' if v else 'false'
    if SC[t][2] == 'f': return repr(float(v)) + ('f' if t == 'f32' else '')
    if t == 'i64': return '%dLL' % v
    if t == 'u32': return '%dU' % v
    return str(v)

# ---- structs: name -> fields [(fname, type)], type is a scalar, a struct name, or ('arr', elem, n) ----
S = {}
def add(name, fields): S[name] = [(chr(97 + i), t) for i, t in enumerate(fields)]
add('Vec2', ['f32', 'f32']); add('Vec3', ['f32'] * 3); add('Vec4', ['f32'] * 4)
add('Dbl2', ['f64'] * 2); add('Dbl3', ['f64'] * 3); add('Dbl4', ['f64'] * 4)
add('Mixed', ['i32', 'u16', 'u16'])
add('Byte1', ['u8']); add('Byte3', ['u8'] * 3); add('Byte5', ['u8'] * 5); add('Half1', ['u16']); add('Short3', ['i16'] * 3)
add('Pad18', ['i8', 'i64']); add('Pad81', ['i64', 'i8'])
add('FltInt', ['f32', 'i32']); add('IntFlt', ['i32', 'f32']); add('DblLong', ['f64', 'i64']); add('LongDbl', ['i64', 'f64'])
add('Long2', ['i64', 'i64']); add('Long3', ['i64'] * 3); add('Int3', ['i32'] * 3)
add('FltDbl', ['f32', 'f64']); add('DblFlt', ['f64', 'f32']); add('Flt5', ['f32'] * 5)
add('IntIntFltFlt', ['i32', 'i32', 'f32', 'f32']); add('FltFltIntInt', ['f32', 'f32', 'i32', 'i32'])
add('FltFltLong', ['f32', 'f32', 'i64']); add('LongFltFlt', ['i64', 'f32', 'f32']); add('LongLongDbl', ['i64', 'i64', 'f64'])
add('FltFltDbl', ['f32', 'f32', 'f64']); add('ByteFltByteFlt', ['u8', 'f32', 'u8', 'f32']); add('Uint2', ['u32', 'u32'])
add('Bools', ['bool', 'i32', 'bool']); add('Bool2', ['bool', 'bool']); add('Bool1', ['bool'])
add('Nest', ['Vec2', 'Mixed', 'u8']); add('Nest2', ['Nest', 'f64']); add('NestL', ['Long2', 'Long2', 'u8'])
add('Mat', [('arr', 'f32', 16)]); add('Quad', [('arr', 'f32', 16), 'u16'])
add('Arr3', [('arr', 'u8', 3)]); add('ArrFlt', [('arr', 'f32', 2), 'i32']); add('ArrShort', [('arr', 'i16', 5)])
add('ArrVec', [('arr', 'Vec2', 3)]); add('ArrDbl2', [('arr', 'f64', 2)]); add('ArrLong1', [('arr', 'i64', 1)])
BASE = list(S)
SEEDS = (1, 2, 3, 4, 5, 6, 7, 9)

def leaves(t, seed):
    """flattened (path, scalar type, value) of struct/type t with a seed; paths are lists of access steps"""
    out = []
    def walk(ty, path, s):
        if isinstance(ty, tuple):
            _, el, n = ty
            for i in range(n): walk(el, path + [('i', i)], s * 7 + i + 1)
        elif ty in SC:
            out.append((path, ty, scalar_val(ty, s)))
        else:
            for k, (fn, ft) in enumerate(S[ty]): walk(ft, path + [('f', fn)], s * 3 + k + 1)
    walk(t, [], seed)
    return out

def acc(path):
    return ''.join('.' + p if k == 'f' else '[%d]' % p for k, p in path)

def ptype(t):
    if isinstance(t, tuple): return '[%d]%s' % (t[2], ptype(t[1]))
    return SC[t][0] if t in SC else t

def pexpr(t, seed):
    """pomarlang constructor expression of type t with the values for seed"""
    if isinstance(t, tuple):
        _, el, n = t
        return '[' + ', '.join(pexpr(el, seed * 7 + i + 1) for i in range(n)) + ']'
    if t in SC: return lit_p(t, scalar_val(t, seed))
    return t + '(' + ', '.join('%s = %s' % (fn, pexpr(ft, seed * 3 + k + 1)) for k, (fn, ft) in enumerate(S[t])) + ')'

def cinit(t, seed):
    if isinstance(t, tuple):
        _, el, n = t
        return '{' + ', '.join(cinit(el, seed * 7 + i + 1) for i in range(n)) + '}'
    if t in SC: return lit_c(t, scalar_val(t, seed))
    return '{' + ', '.join(cinit(ft, seed * 3 + k + 1) for k, (fn, ft) in enumerate(S[t])) + '}'

def echo_c(path, t):
    a = acc(path)
    if SC[t][2] == 'b': return 'r%s = !r%s;' % (a, a)
    if SC[t][2] == 'f': return 'r%s = r%s + 0.5%s;' % (a, a, 'f' if t == 'f32' else '')
    return 'r%s = (%s)(r%s + 1);' % (a, SC[t][1], a)
def echo_p(path, t):
    a = acc(path)
    if SC[t][2] == 'b': return 'set r%s = not r%s' % (a, a)
    if SC[t][2] == 'f': return 'set r%s = r%s + 0.5' % (a, a)
    # wrapping add: go through i64 and back with a mask for the unsigned, a plain cast otherwise
    return 'set r%s = #cast(%s, #cast(i64, r%s) + 1)' % (a, SC[t][0], a)

# the echo of value-1 data; compute expected value for pomar's mk(3)-style checks by applying echo in python
def echo_val(t, v):
    if SC[t][2] == 'b': return not v
    if SC[t][2] == 'f': return v + 0.5
    lo, hi = RANGE[t]
    v += 1
    return lo if v > hi else v

def cfield(ft, fn):
    if isinstance(ft, tuple): return '%s %s[%d];' % (ctype(ft[1]), fn, ft[2])
    return '%s %s;' % (ctype(ft), fn)
def ctype(t): return SC[t][1] if t in SC else t

# wrapper structs: the struct as a field of a bigger one, surrounded so alignment matters
for n in BASE:
    S['Wrap' + n] = [('a', 'u8'), ('b', n), ('c', 'i64')]
    S['Frame' + n] = [('a', 'f32'), ('b', n), ('c', 'u8')]
ALL = list(S)

CH = ['#include <stdbool.h>', '#include <stdint.h>', '#include <stddef.h>',
      '/* generated by test/abi/gen.py; the C side of ffi_abi.pmr */', '']
for n in S: CH.append('typedef struct { ' + ' '.join(cfield(ft, fn) for fn, ft in S[n]) + ' } %s;' % n)
CH.append('')
CH.append('int64_t c_last_mask;')
# C-side helpers: mk_T(seed), mask_T(a, b) (bit k = leaf k differs), and the per-struct entry points
for n in ALL:
    CH.append('static %s mk_%s(int seed) {' % (n, n))
    CH.append('\tswitch (seed) {')
    for sd in SEEDS:
        CH.append('\tcase %d: { %s r = %s; return r; }' % (sd, n, cinit(n, sd)))
    CH.append('\t}')
    CH.append('\t{ %s r = %s; return r; }' % (n, cinit(n, 1)))
    CH.append('}')
    lv = leaves(n, 1)
    CH.append('static int64_t mask_%s(%s x, %s y) {' % (n, n, n))
    CH.append('\tint64_t m = 0;')
    for i, (path, t, v) in enumerate(lv):
        a = acc(path)
        CH.append('\tif (x%s != y%s) m |= (int64_t)1 << %d;' % (a, a, i % 62))
    CH.append('\treturn m;')
    CH.append('}')
    CH.append('%s c_make_%s(int64_t seed) { return mk_%s((int)seed); }' % (n, n, n))
    CH.append('int64_t c_check_%s(%s s, int64_t seed) { return mask_%s(s, mk_%s((int)seed)); }' % (n, n, n, n))
    CH.append('%s c_echo_%s(%s s) {' % (n, n, n))
    CH.append('\t%s r = s;' % n)
    for path, t, v in lv:
        CH.append('\t' + echo_c(path, t))
    CH.append('\treturn r;')
    CH.append('}')
    CH.append('int64_t c_size_%s(void) { return (int64_t)sizeof(%s); }' % (n, n))
    CH.append('int64_t c_off_%s(int64_t k) {' % n)
    CH.append('\tswitch (k) {')
    for k, (fn, ft) in enumerate(S[n]):
        CH.append('\tcase %d: return (int64_t)offsetof(%s, %s);' % (k, n, fn))
    CH.append('\t}')
    CH.append('\treturn -1;')
    CH.append('}')
    CH.append('int64_t c_echo_mask_%s(%s s) { %s e = c_echo_%s(mk_%s(1)); return mask_%s(s, e); }' % (n, n, n, n, n, n))

PH = ['// generated by test/abi/gen.py: the matrix of structs by value across the C ABI.',
      '// Each struct S is made by C (c_make_S), checked by C when it arrives (c_check_S), echoed back',
      '// changed (c_echo_S), alone and as a field of a bigger struct. Masks are 0 when all fields match.',
      '#c_source("c/abi.c")', '']
for n in ALL:
    PH.append('struct %s { %s }' % (n, ', '.join('%s: %s' % (fn, ptype(ft)) for fn, ft in S[n])))
PH.append('')
for n in ALL:
    PH.append('#link("c_make_%s") extern fn c_make_%s(seed: i64) -> %s' % (n, n, n))
    PH.append('#link("c_check_%s") extern fn c_check_%s(s: %s, seed: i64) -> i64' % (n, n, n))
    PH.append('#link("c_echo_%s") extern fn c_echo_%s(s: %s) -> %s' % (n, n, n, n))
    PH.append('#link("c_echo_mask_%s") extern fn c_echo_mask_%s(s: %s) -> i64' % (n, n, n))
    PH.append('#link("c_size_%s") extern fn c_size_%s() -> i64' % (n, n))
    PH.append('#link("c_off_%s") extern fn c_off_%s(k: i64) -> i64' % (n, n))
PH.append('')
for n in ALL:
    lv = leaves(n, 1)
    PH.append('fn mk_%s(seed: int) -> %s {' % (n, n))
    for sd in SEEDS:
        PH.append('    if seed == %d { return %s }' % (sd, pexpr(n, sd)))
    PH.append('    return %s' % pexpr(n, 1))
    PH.append('}')
    PH.append('fn mask_%s(x: %s, y: %s) -> i64 {' % (n, n, n))
    PH.append('    let mut m: i64 = 0')
    for i, (path, t, v) in enumerate(lv):
        a = acc(path)
        PH.append('    if x%s != y%s { set m = m | (1 << %d) }' % (a, a, i % 62))
    PH.append('    return m')
    PH.append('}')
    PH.append('fn echo_%s(s: %s) -> %s {' % (n, n, n))
    PH.append('    let mut r = s')
    for path, t, v in lv:
        PH.append('    ' + echo_p(path, t))
    PH.append('    return r')
    PH.append('}')
PH.append('')
PH.append('static mut bad: int = 0')
PH.append('fn note(what: Str, m: i64) {')
PH.append('    if m != 0 { println("MISMATCH {} mask {}", what, m); set bad += 1 }')
PH.append('}')
PH.append('')

main = ['fn main() {']
for n in ALL:
    main.append('    // %s' % n)
    main.append('    note("%s size", #unsafe c_size_%s() - (#sizeof(%s)))' % (n, n, n))
    main.append('    {')
    main.append('        let lay = mk_%s(1)' % n)
    for k, (fn, ft) in enumerate(S[n]):
        main.append('        note("%s offset of %s", #unsafe c_off_%s(%d) - (#cast(i64, &lay.%s) - #cast(i64, &lay)))' % (n, fn, n, k, fn))
    main.append('    }')
    main.append('    note("%s result", mask_%s(#unsafe c_make_%s(1), mk_%s(1)))' % (n, n, n, n))
    main.append('    note("%s arg", #unsafe c_check_%s(mk_%s(2), 2))' % (n, n, n))
    main.append('    note("%s echo result", mask_%s(#unsafe c_echo_%s(mk_%s(1)), echo_%s(mk_%s(1))))' % (n, n, n, n, n, n))
    main.append('    note("%s echo arg", #unsafe c_echo_mask_%s(echo_%s(mk_%s(1))))' % (n, n, n, n))
    main.append('    note("%s result 3", mask_%s(#unsafe c_make_%s(3), mk_%s(3)))' % (n, n, n, n))

# ---- register pressure: specs of (arg kinds), optional struct result ----
SCAL = {'i64': ('i64', 'int64_t'), 'i32': ('i32', 'int32_t'), 'u8': ('u8', 'uint8_t'), 'f64': ('f64', 'double'), 'f32': ('f32', 'float'), 'bool': ('bool', 'bool'), 'i16': ('i16', 'int16_t')}
def sval(t, i):
    if t in ('f64', 'f32'): return (-1) ** i * (i + 0.25)
    if t == 'bool': return i % 2 == 0
    return {'i64': -(i + 1) * 1000000007 - 5 if i % 2 else (i + 3) * 998244353 * 1000, 'i32': -(i * 77777777) - 11, 'u8': 250 - i, 'i16': -((i * 3001) % 30000) - 7}[t]

PRESS = [
    # all categories at once, eight struct args
    ('eight_mixed', ['Vec2', 'Long2', 'Mixed', 'Dbl2', 'Vec4', 'Long3', 'Byte3', 'Pad18'], None),
    ('eight_small', ['Vec2', 'Vec2', 'Vec2', 'Vec2', 'Vec2', 'Vec2', 'Vec2', 'Vec2', 'Vec2', 'Vec2'], None),
    ('ten_l2', ['Long2'] * 10, None),
    ('ten_d2', ['Dbl2'] * 10, None),
    ('ten_u1', ['Byte1'] * 10, None),
    ('twelve_mixed', ['Byte1', 'FltInt', 'Long2', 'Vec3', 'Dbl4', 'IntFlt', 'DblLong', 'LongDbl', 'Mixed', 'Bools', 'Byte5', 'Short3'], None),
    # SysV: 5 ints used, L2 needs two registers and one is left, so it goes to memory whole; the next int takes the last register
    ('five_ints_l2_int', ['i64'] * 5 + ['Long2', 'i64', 'i64'], None),
    ('five_ints_l2_int_l2', ['i64'] * 5 + ['Long2', 'i64', 'Long2', 'i32'], None),
    ('five_ints_dl', ['i64'] * 5 + ['DblLong', 'f64', 'i64'], None),
    ('six_ints_then', ['i64'] * 6 + ['Byte1', 'Vec2', 'Long2', 'i64'], None),
    ('five_ints_mi', ['i64'] * 5 + ['Mixed', 'Mixed', 'i32'], None),
    # SSE: 7 doubles used, D2 needs two registers and one is left
    ('seven_f64_d2_f64', ['f64'] * 7 + ['Dbl2', 'f64', 'f64'], None),
    ('seven_f64_v4_f64', ['f64'] * 7 + ['Vec4', 'f32', 'Vec2'], None),
    ('seven_f64_v2_f64', ['f64'] * 7 + ['Vec2', 'f64', 'Vec2'], None),
    ('seven_f64_dl', ['f64'] * 7 + ['DblLong', 'i64', 'f64'], None),
    ('seven_f64_ld', ['f64'] * 7 + ['LongDbl', 'i64', 'f64'], None),
    ('eight_f64_dl', ['f64'] * 8 + ['DblLong', 'i64'], None),
    ('six_ints_ld', ['i64'] * 6 + ['LongDbl', 'f64'], None),
    ('six_ints_dl', ['i64'] * 6 + ['DblLong', 'f64'], None),
    ('five_ints_ld', ['i64'] * 5 + ['LongDbl', 'LongDbl', 'f64', 'i64'], None),
    ('mixed_run', ['i32', 'f32', 'Byte3', 'f64', 'FltInt', 'i16', 'Dbl2', 'u8', 'Long2', 'f32', 'IntIntFltFlt', 'i64', 'FltFltIntInt', 'bool', 'DblLong', 'f64', 'LongDbl', 'i64'], None),
    ('memory_between', ['i64', 'Long3', 'i64', 'Dbl4', 'f64', 'Mat', 'i32', 'Quad', 'f32'], None),
    ('all_memory', ['Long3', 'Dbl4', 'Mat', 'Quad', 'Flt5', 'LongLongDbl', 'Long3', 'Dbl3'], None),
    ('nested_run', ['i64', 'Nest', 'WrapVec2', 'i64', 'FrameLong2', 'Nest2', 'NestL', 'f64', 'WrapDbl2', 'FrameVec4'], None),
    ('many_scalars', ['i64', 'i32', 'i16', 'u8', 'bool', 'f64', 'f32', 'i64', 'i32', 'i16', 'u8', 'bool', 'f64', 'f32', 'i64', 'i32', 'i16', 'u8', 'bool', 'f64', 'f32'], None),
    # a struct result with many arguments: the hidden return pointer takes the first integer register
    ('ret_l3_args', ['i64'] * 6 + ['Long2', 'i64'], 'Long3'),
    ('ret_d4_args', ['f64'] * 8 + ['Dbl2', 'i64', 'Vec4'], 'Dbl4'),
    ('ret_mat_args', ['i64', 'Mat', 'i32', 'Vec2', 'Long2', 'f64'], 'Mat'),
    ('ret_quad_five', ['i64'] * 5 + ['Long2', 'i64'], 'Quad'),
    ('ret_v2_args', ['i64'] * 6 + ['f64'] * 8 + ['Vec2', 'Long2'], 'Vec2'),
    ('ret_l2_args', ['i64'] * 6 + ['Long2', 'Dbl2'], 'Long2'),
    ('ret_dl_args', ['i64'] * 5 + ['DblLong', 'f64'], 'DblLong'),
    ('ret_nest2_args', ['WrapVec2', 'i64', 'Nest', 'Dbl4', 'i32'], 'Nest2'),
    ('ret_u3_none', [], 'Byte3'),
    ('ret_bl_args', ['bool', 'Bools', 'Bool2', 'Bool1', 'i32'], 'Bools'),
    ('ret_x_l3', ['FrameLong3', 'WrapDbl4'], 'FrameLong3'),
]
def lit_scalar_c(t, i):
    v = sval(t, i)
    if t == 'bool': return 'true' if v else 'false'
    if t in ('f64', 'f32'): return repr(float(v)) + ('f' if t == 'f32' else '')
    return ('%dLL' % v) if t == 'i64' else str(v)
def lit_scalar_p(t, i):
    v = sval(t, i)
    if t == 'bool': return 'true' if v else 'false'
    if t in ('f64', 'f32'): return repr(float(v))
    return str(v)

CH2 = []; PH2 = []; MAIN2 = []
for name, args, ret in PRESS:
    cps = []; pps = []; chk = []; call = []
    for i, a in enumerate(args):
        if a in SCAL:
            cps.append('%s a%d' % (SCAL[a][1], i)); pps.append('a%d: %s' % (i, SCAL[a][0]))
            chk.append('\tif (a%d != %s) m |= (int64_t)1 << %d;' % (i, lit_scalar_c(a, i), i))
            call.append(lit_scalar_p(a, i))
        else:
            cps.append('%s a%d' % (a, i)); pps.append('a%d: %s' % (i, a))
            chk.append('\tif (mask_%s(a%d, mk_%s(%d))) m |= (int64_t)1 << %d;' % (a, i, a, 4 + i % 4, i))
            call.append('mk_%s(%d)' % (a, 4 + i % 4))
    if ret:
        CH2.append('%s c_p_%s(%s) {' % (ret, name, ', '.join(cps) if cps else 'void'))
        CH2 += ['\tint64_t m = 0;'] + chk + ['\tc_last_mask = m;', '\treturn mk_%s(9);' % ret, '}']
        PH2.append('#link("c_p_%s") extern fn p_%s(%s) -> %s' % (name, name, ', '.join(pps), ret))
        MAIN2.append('    let r_%s = #unsafe p_%s(%s)' % (name, name, ', '.join(call)))
        MAIN2.append('    note("%s result", mask_%s(r_%s, mk_%s(9)))' % (name, ret, name, ret))
        MAIN2.append('    note("%s args", #unsafe c_get_mask())' % name)
    else:
        CH2.append('int64_t c_p_%s(%s) {' % (name, ', '.join(cps) if cps else 'void'))
        CH2 += ['\tint64_t m = 0;'] + chk + ['\treturn m;', '}']
        PH2.append('#link("c_p_%s") extern fn p_%s(%s) -> i64' % (name, name, ', '.join(pps)))
        MAIN2.append('    note("%s args", #unsafe p_%s(%s))' % (name, name, ', '.join(call)))
CH2.append('int64_t c_get_mask(void) { return c_last_mask; }')
PH2.append('#link("c_get_mask") extern fn c_get_mask() -> i64')

# C calls into itself too: a reference where C passes the same values to its own functions, so a
# wrong test (not a wrong compiler) shows up as a failure here
CREF = ['int64_t c_selftest(void) {', '\tint64_t bad = 0;']
for name, args, ret in PRESS:
    call = []
    for i, a in enumerate(args):
        call.append(lit_scalar_c(a, i) if a in SCAL else 'mk_%s(%d)' % (a, 4 + i % 4))
    if ret:
        CREF.append('\t{ %s r = c_p_%s(%s); if (mask_%s(r, mk_%s(9)) || c_last_mask) bad++; }' % (ret, name, ', '.join(call), ret, ret))
    else:
        CREF.append('\tif (c_p_%s(%s)) bad++;' % (name, ', '.join(call)))
for n in ALL:
    CREF.append('\tif (mask_%s(c_make_%s(1), mk_%s(1)) || c_check_%s(mk_%s(2), 2) || mask_%s(c_echo_%s(mk_%s(1)), mk_%s(1)) == 0 || c_echo_mask_%s(c_echo_%s(mk_%s(1)))) bad++;' % ((n,) * 12))
CREF += ['\treturn bad;', '}']

open('test/ok/c/abi.c', 'w').write('\n'.join(CH + CH2 + CREF) + '\n')
PH_all = PH + PH2 + ['#link("c_selftest") extern fn c_selftest() -> i64', '']
tail = ['    note("C against itself", #unsafe c_selftest())',
        '    println("{} structs, {} pressure cases, {} mismatches", %d, %d, bad)' % (len(ALL), len(PRESS)), '}']
open('test/ok/ffi_abi.pmr', 'w').write('\n'.join(PH_all) + '\n' + '\n'.join(main + MAIN2 + tail) + '\n')
open('test/ok/ffi_abi.out', 'w').write('%d structs, %d pressure cases, 0 mismatches\n' % (len(ALL), len(PRESS)))
print(len(ALL), 'structs', len(PRESS), 'pressure cases')
