#include "fonts.h"
#include "board.h"

extern "C" {
extern const uint8_t ttf_icons[];
extern const size_t  ttf_icons_size;
// text fonts: pre-rendered with hinting (tools/make_fonts.sh), sizes of the 7 and of the 7B
#define FONT_DECL(n) extern const lv_font_t n;
FONT_DECL(inter_m_11) FONT_DECL(inter_m_12) FONT_DECL(inter_m_14) FONT_DECL(inter_m_15) FONT_DECL(inter_m_16) FONT_DECL(inter_m_18) FONT_DECL(inter_m_20)
FONT_DECL(inter_s_12) FONT_DECL(inter_s_14) FONT_DECL(inter_s_15) FONT_DECL(inter_s_16) FONT_DECL(inter_s_18) FONT_DECL(inter_s_20) FONT_DECL(inter_s_23)
FONT_DECL(inter_b_14) FONT_DECL(inter_b_16) FONT_DECL(inter_b_18) FONT_DECL(inter_b_20) FONT_DECL(inter_b_23) FONT_DECL(inter_b_24) FONT_DECL(inter_b_25)
FONT_DECL(inter_b_28) FONT_DECL(inter_b_30) FONT_DECL(inter_b_35) FONT_DECL(inter_b_36) FONT_DECL(inter_b_45) FONT_DECL(inter_b_120) FONT_DECL(inter_b_150)
#undef FONT_DECL
}

const lv_font_t *F11, *F12, *F14, *F16;
const lv_font_t *S12, *S14, *S16, *S18;
const lv_font_t *B14, *B16, *B18, *B20, *B24, *B28, *B36, *B120;
const lv_font_t *I16, *I20, *I24, *I28, *I32, *I48;

// icons: rendered from the TTF at runtime; size in pixels of the 7 design (PX, board.h)
static lv_font_t* mk(const uint8_t* d, size_t n, int size, size_t cache, const lv_font_t* fallback) {
  lv_font_t* f = lv_tiny_ttf_create_data_ex(d, n, PX(size), LV_FONT_KERNING_NONE, cache);
  if (f) f->fallback = fallback;
  return f;
}

// text: the bitmap font of the 7 or of the 7B, with the icon font as fallback (icons inside text)
static const lv_font_t* bm(const lv_font_t& f7, const lv_font_t& f7b, const lv_font_t* fallback) {
  const lv_font_t& src = board_is_7b() ? f7b : f7;
  lv_font_t* f = (lv_font_t*)malloc(sizeof(lv_font_t));
  if (!f) return &src;   // no icons inside text, but text works
  *f = src;
  f->fallback = fallback;
  return f;
}

void fonts_init() {
  I16 = mk(ttf_icons, ttf_icons_size, 16, 32, nullptr);
  I20 = mk(ttf_icons, ttf_icons_size, 20, 32, nullptr);
  I24 = mk(ttf_icons, ttf_icons_size, 24, 32, nullptr);
  I28 = mk(ttf_icons, ttf_icons_size, 28, 24, nullptr);
  I32 = mk(ttf_icons, ttf_icons_size, 32, 16, nullptr);
  I48 = mk(ttf_icons, ttf_icons_size, 48, 8, nullptr);

  F11 = bm(inter_m_11, inter_m_14, I16);
  F12 = bm(inter_m_12, inter_m_15, I16);
  F14 = bm(inter_m_14, inter_m_18, I16);
  F16 = bm(inter_m_16, inter_m_20, I20);

  S12 = bm(inter_s_12, inter_s_15, I16);
  S14 = bm(inter_s_14, inter_s_18, I16);
  S16 = bm(inter_s_16, inter_s_20, I20);
  S18 = bm(inter_s_18, inter_s_23, I20);

  B14  = bm(inter_b_14, inter_b_18, I16);
  B16  = bm(inter_b_16, inter_b_20, I20);
  B18  = bm(inter_b_18, inter_b_23, I20);
  B20  = bm(inter_b_20, inter_b_25, I24);
  B24  = bm(inter_b_24, inter_b_30, I24);
  B28  = bm(inter_b_28, inter_b_35, I32);
  B36  = bm(inter_b_36, inter_b_45, I32);
  B120 = bm(inter_b_120, inter_b_150, nullptr);   // clock: digits and ":" only
}
