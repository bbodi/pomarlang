#include <stddef.h>
#include <stdint.h>
typedef struct { float x, y; } Vec2;
typedef struct { int32_t a; uint16_t b, c; } Mixed;
typedef struct { uint8_t tag; double w; uint8_t t2; } Padded;
typedef struct { Vec2 pos; float m[4]; uint8_t on; } Big;

Vec2 c_vec_add(Vec2 a, Vec2 b) { Vec2 r = { a.x + b.x, a.y + b.y }; return r; }
Mixed c_mixed_bump(Mixed m, int32_t k) { Mixed r = { m.a + k, (uint16_t)(m.b + 1), (uint16_t)(m.c * 2) }; return r; }
Padded c_padded(Padded p) { p.w += p.tag; p.t2 = (uint8_t)(p.t2 + 1); return p; }
Big c_big(Big b) { b.pos.x += b.m[3]; b.m[0] = b.pos.y; b.on = !b.on; return b; }
/* the pomarlang layouts are C's: sizes and offsets of the structs it hands over by pointer */
int64_t c_layout(const void *p, int64_t which, int64_t size, int64_t o1, int64_t o2) {
	switch (which) {
	case 0: return size == sizeof(Padded) && o1 == offsetof(Padded, w) && o2 == offsetof(Padded, t2);
	case 1: return size == sizeof(Big) && o1 == offsetof(Big, m) && o2 == offsetof(Big, on);
	}
	return 0;
}
