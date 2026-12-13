// stb_truetype packs with stb_rect_pack; a static copy keeps this unit apart from rect_pack.pmr's.
#define STBRP_STATIC
#define STB_RECT_PACK_IMPLEMENTATION
#include "stb_rect_pack.h"
#define STB_TRUETYPE_IMPLEMENTATION
#include "stb_truetype.h"
