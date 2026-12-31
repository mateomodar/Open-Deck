#pragma GCC optimize("O3")
#include "h264i.h"
#include <Arduino.h>
#include "h264_tables.h"
#include <esp_heap_caps.h>

#define S H264_STRIDE
static inline uint8_t clip8(int v) { return min(255, max(0, v)); }

// ---------------------------------------------------------------------
//  Header bits
// ---------------------------------------------------------------------
struct Bits {
  const uint8_t* p;
  size_t n, pos = 0;   // bytes, bits read
  Bits(const uint8_t* d, size_t len) : p(d), n(len) {}
  int one() {
    int b = pos >> 3 < n ? p[pos >> 3] >> (7 - (pos & 7)) & 1 : 0;
    pos++;
    return b;
  }
  uint32_t u(int k) { uint32_t v = 0; while (k--) v = v << 1 | one(); return v; }
  uint32_t ue() {
    int z = 0;
    while (z < 32 && !one()) z++;
    return z >= 32 ? 0 : (1u << z) - 1 + u(z);
  }
  int se() { uint32_t k = ue(); return k & 1 ? (int)(k + 1) / 2 : -(int)(k / 2); }
  bool over() const { return pos > n * 8; }
};

// takes out the "emulation prevention" bytes (00 00 03), returns the new length
static size_t unescape(uint8_t* d, size_t n) {
  size_t i = 0;
  while (i + 2 < n) {   // most of the data has none: do not move it before the first one
    if (d[i + 2] > 3) i += 3;
    else if (!d[i] && !d[i + 1] && d[i + 2] == 3) break;
    else i++;
  }
  if (i + 2 >= n) return n;
  size_t o = i;
  int z = 0;
  for (; i < n; i++) {
    if (z >= 2 && d[i] == 3) { z = 0; continue; }
    z = d[i] ? 0 : z + 1;
    d[o++] = d[i];
  }
  return o;
}

// ---------------------------------------------------------------------
//  Working data (internal RAM: used for every single bin)
// ---------------------------------------------------------------------
enum { MB_NXN, MB_16, MB_PCM };
struct H264Mb {
  int16_t  slice = -1;
  uint8_t  type, t8, cbp, chroma;   // cbp: luma bits 0-3, chroma bits 4-5; chroma: prediction mode
  uint8_t  dc;                      // coded DC blocks: 1 Y, 2 U, 4 V
  uint8_t  nzC[2];                  // coded chroma AC blocks (2 x 2 bits)
  uint16_t nz;                      // coded luma blocks (4 x 4 bits, line by line)
  uint8_t  modeB[4], modeR[4];      // prediction modes of the lower and the right edge
};

// tables, copied to fast memory
struct Fast {
  // LPS width, MPS successor, LPS successor and refill count.
  uint32_t step[128][4];
};

// arithmetic decoder: small, so that a local copy stays in the registers
struct Cabac {
  const uint8_t *p, *end;
  uint32_t range, value;
  int      need;
  bool     bad;

  void start(const uint8_t* d) {
    p = d;
    range = 510;
    value = byte() << 8;
    value |= byte();
    need = -8;
  }
  inline __attribute__((always_inline)) uint32_t byte() {
    if (p < end) return *p++;
    if (p++ > end + 8) bad = true;
    return 0;
  }
  // s: context, state << 1 | most probable value
  inline __attribute__((always_inline)) int bin(uint8_t& s, const Fast& f) {
    const uint32_t step = f.step[s][range >> 6 & 3];
    const uint32_t l = step & 255;
    range -= l;
    const uint32_t scaled = range << 7;
    int b = s & 1;
    if (value < scaled) {
      s = step >> 8;
      if (range < 256) {
        range <<= 1;
        value <<= 1;
        if (++need == 0) { need = -8; value |= byte(); }
      }
    } else {
      const int n = step >> 24;
      value = (value - scaled) << n;
      range = l << n;
      b ^= 1;
      s = step >> 16;
      need += n;
      if (need >= 0) { value |= byte() << need; need -= 8; }
    }
    return b;
  }
  inline __attribute__((always_inline)) int bypass() {
    value <<= 1;
    if (++need >= 0) { need = -8; value |= byte(); }
    const uint32_t scaled = range << 7;
    if (value >= scaled) { value -= scaled; return 1; }
    return 0;
  }
  int terminate() {
    range -= 2;
    if (value >= range << 7) return 1;
    if (range < 256) {
      range <<= 1;
      value <<= 1;
      if (++need == 0) { need = -8; value |= byte(); }
    }
    return 0;
  }
};

struct H264Key::Work : Cabac, Fast {
  uint8_t  ctx[436];             // state << 1 | most probable value
  int16_t  coef[64];
  int32_t  dc4[16];
  uint8_t  scale4[6][16];
  uint8_t  scale8[6][64];
  uint8_t  zig8[64];
  // pixels of the current macroblock with the line above and the column to the left
  alignas(4) uint8_t  y[S * 17 + 8], u[S * 9 + 8], v[S * 9 + 8];
  H264Mb   left, cur;
  int      qp, lastDelta;

  __attribute__((noinline)) int bin(int c);

  void tables();
  void contexts();
  int  residual(int cat, int cbfInc, int first, int count, const uint8_t* scan, const uint8_t* scale, int qpDiv);
};

static DRAM_ATTR const uint8_t ZIG4[16] = { 0, 1, 4, 8, 5, 2, 3, 6, 9, 12, 13, 10, 7, 11, 14, 15 };
static DRAM_ATTR const uint8_t BLKX[16] = { 0, 1, 0, 1, 2, 3, 2, 3, 0, 1, 0, 1, 2, 3, 2, 3 };
static DRAM_ATTR const uint8_t BLKY[16] = { 0, 0, 1, 1, 0, 0, 1, 1, 2, 2, 3, 3, 2, 2, 3, 3 };
static DRAM_ATTR const uint8_t QPC[22] = { 29, 30, 31, 32, 32, 33, 34, 34, 35, 35, 36, 36, 37, 37, 37, 38, 38, 38, 39, 39, 39, 39 };

int IRAM_ATTR H264Key::Work::bin(int c) { return Cabac::bin(ctx[c], *this); }

void H264Key::Work::tables() {
  for (unsigned i = 0; i < 128; ++i) {
    const unsigned s = i >> 1, m = i & 1;
    const unsigned hit = s < 62 ? i + 2 : i;
    const unsigned miss = LPS_NEXT[s] * 2 + (s ? m : m ^ 1);
    for (unsigned r = 0; r < 4; ++r) {
      const unsigned l = LPS_RANGE[4 * s + r];
      unsigned n = 0;
      while (n < 6 && (l << n) < 256) ++n;
      step[i][r] = l | (hit << 8) | (miss << 16) | (n << 24);
    }
  }
  static const uint8_t V4[6][3] = { { 10, 16, 13 }, { 11, 18, 14 }, { 13, 20, 16 }, { 14, 23, 18 }, { 16, 25, 20 }, { 18, 29, 23 } };
  static const uint8_t V8[6][6] = { { 20, 18, 32, 19, 25, 24 }, { 22, 19, 35, 21, 28, 26 }, { 26, 23, 42, 24, 33, 31 },
                                    { 28, 25, 45, 26, 35, 33 }, { 32, 28, 51, 30, 40, 38 }, { 36, 32, 58, 34, 46, 43 } };
  for (int q = 0; q < 6; q++) {
    for (int i = 0; i < 16; i++) {
      int x = i & 3, y = i >> 2;
      scale4[q][i] = V4[q][!(x & 1) && !(y & 1) ? 0 : (x & 1) && (y & 1) ? 1 : 2];
    }
    for (int i = 0; i < 64; i++) {
      int x = i & 7, y = i >> 3;
      int k = (x & 3) == 0 && (y & 3) == 0 ? 0 : (x & 1) && (y & 1) ? 1 : (x & 3) == 2 && (y & 3) == 2 ? 2
            : ((x & 3) == 0 && (y & 1)) || ((x & 1) && (y & 3) == 0) ? 3
            : ((x & 3) == 0 && (y & 3) == 2) || ((x & 3) == 2 && (y & 3) == 0) ? 4 : 5;
      scale8[q][i] = V8[q][k];
    }
  }
  int x = 0, y = 0;
  for (int i = 0; i < 64; i++) {   // zigzag
    zig8[i] = y << 3 | x;
    if ((x + y) & 1) { if (y == 7) x++; else if (!x) y++; else { x--; y++; } }
    else { if (x == 7) y++; else if (!y) x++; else { x++; y--; } }
  }
}

void H264Key::Work::contexts() {
  for (int i = 0; i < 436; i++) {
    int s = ((CTX_MN[i * 2] * constrain(qp, 0, 51)) >> 4) + CTX_MN[i * 2 + 1];
    s = constrain(s, 1, 126);
    ctx[i] = s <= 63 ? (63 - s) << 1 : (s - 64) << 1 | 1;
  }
}

// ---------------------------------------------------------------------
//  Coefficients
// ---------------------------------------------------------------------
// block kinds: 0 DC of 16x16, 1 AC of 16x16, 2 luma 4x4, 3 chroma DC, 4 chroma AC, 5 luma 8x8
static DRAM_ATTR const uint8_t  CBF_OFF[5] = { 0, 4, 8, 12, 16 };
static DRAM_ATTR const uint16_t SIG_OFF[6] = { 105, 120, 134, 149, 152, 402 };
static DRAM_ATTR const uint16_t LAST_OFF[6] = { 166, 181, 195, 210, 213, 417 };
static DRAM_ATTR const uint16_t ABS_OFF[6] = { 227, 237, 247, 257, 266, 426 };

// Reads one block into coef (already scaled). Returns the number of coefficients (0: not coded).
// cbfInc < 0: the "coded" flag is not sent. scale null: raw values (DC blocks).
int IRAM_ATTR H264Key::Work::residual(int cat, int cbfInc, int first, int count, const uint8_t* scan, const uint8_t* scale, int qpDiv) {
  if (cbfInc >= 0 && !bin(85 + CBF_OFF[cat] + cbfInc)) return 0;
  Cabac C = *this;
  const Fast& T = *this;
  uint8_t* const X = ctx;
#define CBIN(c) C.bin(X[c], T)
  uint8_t idx[64];
  int n = 0, i = 0;
  const int sig = SIG_OFF[cat], last = LAST_OFF[cat];
  if (cat == 5) {
    for (; i < 63; i++)
      if (CBIN(sig + SIG8[i])) {
        idx[n++] = i;
        if (CBIN(last + LAST8[i])) break;
      }
  } else if (cat == 3) {
    for (; i < 3; i++)
      if (CBIN(sig + i)) {
        idx[n++] = i;
        if (CBIN(last + i)) break;
      }
  } else {
    for (; i < count - 1; i++)
      if (CBIN(sig + i)) {
        idx[n++] = i;
        if (CBIN(last + i)) break;
      }
  }
  if (i == count - 1) idx[n++] = i;   // the last one is not signalled
  const int base = ABS_OFF[cat], maxGt = cat == 3 ? 3 : 4;
  int eq1 = 0, gt1 = 0;
  for (int k = n - 1; k >= 0; k--) {
    int a = 1;
    if (CBIN(base + (gt1 ? 0 : min(4, 1 + eq1)))) {
      const int c = base + 5 + min(maxGt, gt1);
      a = 2;
      while (a < 15 && CBIN(c)) a++;
      if (a == 15) {
        int j = 0;
        while (j < 16 && C.bypass()) j++;
        if (j == 16) { bad = true; return 0; }
        int e = 1;
        while (j--) e = e << 1 | C.bypass();
        a = e + 14;
      }
      gt1++;
    } else eq1++;
    if (C.bypass()) a = -a;
    const int pos = scan ? scan[idx[k] + first] : idx[k];
    if (!scale) dc4[pos] = a;
    else if (cat == 5) coef[pos] = qpDiv >= 2 ? (a * scale[pos]) << (qpDiv - 2) : (a * scale[pos] + (1 << (1 - qpDiv))) >> (2 - qpDiv);
    else coef[pos] = (a * scale[pos]) << qpDiv;
  }
#undef CBIN
  static_cast<Cabac&>(*this) = C;
  return n;
}

// ---------------------------------------------------------------------
//  Inverse transforms: add coef to the prediction and clear it
// ---------------------------------------------------------------------
static void IRAM_ATTR idct4(uint8_t* d, int16_t* c) {
  int t[16];
  for (int i = 0; i < 4; i++) {
    const int16_t* r = c + i * 4;
    int e = r[0] + r[2], f = r[0] - r[2], g = (r[1] >> 1) - r[3], h = r[1] + (r[3] >> 1);
    t[i * 4] = e + h; t[i * 4 + 1] = f + g; t[i * 4 + 2] = f - g; t[i * 4 + 3] = e - h;
  }
  for (int i = 0; i < 4; i++) {
    int e = t[i] + t[8 + i], f = t[i] - t[8 + i], g = (t[4 + i] >> 1) - t[12 + i], h = t[4 + i] + (t[12 + i] >> 1);
    d[i] = clip8(d[i] + ((e + h + 32) >> 6));
    d[S + i] = clip8(d[S + i] + ((f + g + 32) >> 6));
    d[2 * S + i] = clip8(d[2 * S + i] + ((f - g + 32) >> 6));
    d[3 * S + i] = clip8(d[3 * S + i] + ((e - h + 32) >> 6));
  }
  memset(c, 0, 32);
}

static __attribute__((noinline)) void IRAM_ATTR addDc(uint8_t* d, int dc, int n) {
  dc = (dc + 32) >> 6;
  if (!dc) return;
  for (int y = 0; y < n; y++, d += S)
    for (int x = 0; x < n; x++) d[x] = clip8(d[x] + dc);
}

static inline void row8(const int* in, int* out, int step) {
  const int i0 = in[0], i1 = in[step], i2 = in[2 * step], i3 = in[3 * step], i4 = in[4 * step], i5 = in[5 * step],
            i6 = in[6 * step], i7 = in[7 * step];
  const int a0 = i0 + i4, a2 = i0 - i4, a4 = (i2 >> 1) - i6, a6 = i2 + (i6 >> 1);
  const int b0 = a0 + a6, b2 = a2 + a4, b4 = a2 - a4, b6 = a0 - a6;
  const int a1 = i5 - i3 - i7 - (i7 >> 1), a3 = i1 + i7 - i3 - (i3 >> 1), a5 = i7 - i1 + i5 + (i5 >> 1),
            a7 = i3 + i5 + i1 + (i1 >> 1);
  const int b1 = a1 + (a7 >> 2), b7 = a7 - (a1 >> 2), b3 = a3 + (a5 >> 2), b5 = (a3 >> 2) - a5;
  out[0] = b0 + b7; out[step] = b2 + b5; out[2 * step] = b4 + b3; out[3 * step] = b6 + b1;
  out[4 * step] = b6 - b1; out[5 * step] = b4 - b3; out[6 * step] = b2 - b5; out[7 * step] = b0 - b7;
}

static __attribute__((noinline)) void IRAM_ATTR idct8(uint8_t* d, int16_t* c) {
  int t[64];
  for (int y = 0; y < 8; y++) {
    int r[8];
    const int16_t* s = c + y * 8;
    if (!(s[1] | s[2] | s[3] | s[4] | s[5] | s[6] | s[7])) {
      for (int x = 0; x < 8; x++) t[y * 8 + x] = s[0];
      continue;
    }
    for (int x = 0; x < 8; x++) r[x] = s[x];
    row8(r, t + y * 8, 1);
  }
  for (int x = 0; x < 8; x++) {
    row8(t + x, t + x, 8);
    uint8_t* q = d + x;
    for (int y = 0; y < 8; y++, q += S) *q = clip8(*q + ((t[y * 8 + x] + 32) >> 6));
  }
  memset(c, 0, 128);
}

// ---------------------------------------------------------------------
//  Prediction
// ---------------------------------------------------------------------
// N x N block (4 or 8). e: the edge as one line, e[-N] .. e[-1] left (from the bottom up), e[0] corner,
// e[1] .. e[2N] top and top right.
// All predicted rows start on a four-byte boundary. Write aligned
// groups of four identical luma or chroma samples at a time.
static inline __attribute__((always_inline)) void fillRow(uint8_t* d, int v, int w) {
  const uint32_t word = uint32_t(uint8_t(v)) * 0x01010101u;
  for (int x = 0; x < w; x += 4) __builtin_memcpy(__builtin_assume_aligned(d + x, 4), &word, 4);
}

template <int N>
static void IRAM_ATTR predict(uint8_t* d, int mode, const uint8_t* e, bool left, bool top) {
  uint8_t f2_[3 * N + 2], f3_[3 * N + 2];
  uint8_t *f2 = f2_ + N, *f3 = f3_ + N;   // smoothed edge: 2 and 3 points
  switch (mode) {
    case 0: for (int y = 0; y < N; y++) memcpy(d + y * S, e + 1, N); return;
    case 1: for (int y = 0; y < N; y++) fillRow(d + y * S, e[-1 - y], N); return;
    case 2: {
      int s = 0;
      if (top) for (int i = 1; i <= N; i++) s += e[i];
      if (left) for (int i = 1; i <= N; i++) s += e[-i];
      const int l2 = N == 4 ? 2 : 3;
      s = top && left ? (s + N) >> (l2 + 1) : top || left ? (s + N / 2) >> l2 : 128;
      for (int y = 0; y < N; y++) fillRow(d + y * S, s, N);
      return;
    }
  }
  const int lo = mode == 3 || mode == 7 ? 0 : -N, hi = mode == 3 || mode == 7 ? 2 * N : N;
  for (int i = lo; i < hi; i++) f2[i] = (e[i] + e[i + 1] + 1) >> 1;
  for (int i = lo + 1; i < hi; i++) f3[i] = (e[i - 1] + 2 * e[i] + e[i + 1] + 2) >> 2;
  switch (mode) {
    case 3:   // down left
      f3[2 * N] = (e[2 * N - 1] + 3 * e[2 * N] + 2) >> 2;
      for (int y = 0; y < N; y++) memcpy(d + y * S, f3 + y + 2, N);
      break;
    case 4:   // down right
      for (int y = 0; y < N; y++) memcpy(d + y * S, f3 - y, N);
      break;
    case 5:   // vertical right
      for (int y = 0; y < N; y++)
        for (int x = 0; x < N; x++) {
          const int z = 2 * x - y, i = x - (y >> 1);
          d[y * S + x] = z >= -1 ? (z & 1 ? f3[i] : f2[i]) : f3[-(y - 2 * x - 1)];
        }
      break;
    case 6:   // horizontal down
      for (int y = 0; y < N; y++)
        for (int x = 0; x < N; x++) {
          const int z = 2 * y - x, i = y - (x >> 1);
          d[y * S + x] = z >= -1 ? (z & 1 ? f3[-i] : f2[-i - 1]) : f3[x - 2 * y - 1];
        }
      break;
    case 7:   // vertical left
      for (int y = 0; y < N; y++) memcpy(d + y * S, (y & 1 ? f3 + 2 : f2 + 1) + (y >> 1), N);
      break;
    case 8:   // horizontal up
      for (int y = 0; y < N; y++)
        for (int x = 0; x < N; x++) {
          const int z = x + 2 * y, i = y + (x >> 1);
          d[y * S + x] = z > 2 * N - 3 ? e[-N] : z == 2 * N - 3 ? (e[-N + 1] + 3 * e[-N] + 2) >> 2 : z & 1 ? f3[-i - 2] : f2[-i - 2];
        }
      break;
  }
}

static void edge4(uint8_t* e, const uint8_t* d, bool top, bool right) {
  for (int i = 0; i < 4; i++) e[-1 - i] = d[i * S - 1];
  memcpy(e, d - S - 1, 5);
  if (right) memcpy(e + 5, d - S + 4, 4);
  else memset(e + 5, d[-S + 3], 4);
}

static __attribute__((noinline)) void IRAM_ATTR edge8(uint8_t* e, const uint8_t* d, bool left, bool top, bool corner, bool right) {
  uint8_t raw_[25], *r = raw_ + 8;
  for (int i = 0; i < 8; i++) r[-1 - i] = d[i * S - 1];
  memcpy(r, d - S - 1, 9);
  if (right) memcpy(r + 9, d - S + 8, 8);
  else memset(r + 9, d[-S + 7], 8);
  if (top) {
    e[1] = corner ? (r[0] + 2 * r[1] + r[2] + 2) >> 2 : (3 * r[1] + r[2] + 2) >> 2;
    for (int i = 2; i < 16; i++) e[i] = (r[i - 1] + 2 * r[i] + r[i + 1] + 2) >> 2;
    e[16] = (r[15] + 3 * r[16] + 2) >> 2;
  }
  if (corner) e[0] = !top ? (3 * r[0] + r[-1] + 2) >> 2 : !left ? (3 * r[0] + r[1] + 2) >> 2 : (r[-1] + 2 * r[0] + r[1] + 2) >> 2;
  if (left) {
    e[-1] = corner ? (r[0] + 2 * r[-1] + r[-2] + 2) >> 2 : (3 * r[-1] + r[-2] + 2) >> 2;
    for (int i = 2; i < 8; i++) e[-i] = (r[-i + 1] + 2 * r[-i] + r[-i - 1] + 2) >> 2;
    e[-8] = (r[-7] + 3 * r[-8] + 2) >> 2;
  }
}

// plane prediction, 16 x 16 (luma) or 8 x 8 (chroma)
static void plane(uint8_t* d, int N) {
  const uint8_t* t = d - S;
  const int h = N / 2;
  int H = 0, V = 0;
  for (int i = 0; i < h; i++) {
    H += (i + 1) * (t[h + i] - t[h - 2 - i]);
    V += (i + 1) * (d[(h + i) * S - 1] - d[(h - 2 - i) * S - 1]);
  }
  const int b = N == 16 ? (5 * H + 32) >> 6 : (34 * H + 32) >> 6, c = N == 16 ? (5 * V + 32) >> 6 : (34 * V + 32) >> 6;
  int a = 16 * (d[(N - 1) * S - 1] + t[N - 1]) + 16 - (h - 1) * (b + c);
  for (int y = 0; y < N; y++, d += S, a += c)
    for (int x = 0, k = a; x < N; x++, k += b) d[x] = clip8(k >> 5);
}

static inline __attribute__((always_inline)) void fill(uint8_t* d, int w, int h, int v) { for (int y = 0; y < h; y++) fillRow(d + y * S, v, w); }

static __attribute__((noinline)) void IRAM_ATTR predict16(uint8_t* d, int mode, bool left, bool top) {
  if (mode == 0) for (int y = 0; y < 16; y++) memcpy(d + y * S, d - S, 16);
  else if (mode == 1) for (int y = 0; y < 16; y++) fillRow(d + y * S, d[y * S - 1], 16);
  else if (mode == 3) plane(d, 16);
  else {
    int s = 0;
    if (top) for (int i = 0; i < 16; i++) s += d[i - S];
    if (left) for (int i = 0; i < 16; i++) s += d[i * S - 1];
    fill(d, 16, 16, top && left ? (s + 16) >> 5 : top || left ? (s + 8) >> 4 : 128);
  }
}

static __attribute__((noinline)) void IRAM_ATTR predictC(uint8_t* d, int mode, bool left, bool top) {
  if (mode == 2) for (int y = 0; y < 8; y++) memcpy(d + y * S, d - S, 8);
  else if (mode == 1) for (int y = 0; y < 8; y++) fillRow(d + y * S, d[y * S - 1], 8);
  else if (mode == 3) plane(d, 8);
  else {
    int t[2] = {}, l[2] = {};
    for (int i = 0; i < 8; i++) { t[i >> 2] += d[i - S]; l[i >> 2] += d[i * S - 1]; }
    for (int k = 0; k < 4; k++) {
      const int x = k & 1, y = k >> 1;
      int v;
      if (left && top && x == y) v = (t[x] + l[y] + 4) >> 3;
      else if (top && (x || !left)) v = (t[x] + 2) >> 2;
      else if (left) v = (l[y] + 2) >> 2;
      else v = top ? (t[x] + 2) >> 2 : 128;
      fill(d + y * 4 * S + x * 4, 4, 4, v);
    }
  }
}

// ---------------------------------------------------------------------
//  Parameter sets
// ---------------------------------------------------------------------
H264Key::~H264Key() {
  heap_caps_free(w);
  heap_caps_free(top);
  heap_caps_free(topPx);
}

static void* fastMem(size_t n) {
  void* p = heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT) > n + 17000 &&
            heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT) > n + 2048
              ? heap_caps_malloc(n, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT) : nullptr;
  return p ? p : heap_caps_malloc(n, MALLOC_CAP_SPIRAM);
}

bool H264Key::setup(const uint8_t* sps, size_t sn, const uint8_t* pps, size_t pn) {
  uint8_t tmp[256];
  err = "Unsupported camera video";
  if (sn < 4 || pn < 2 || sn > sizeof(tmp) || pn > sizeof(tmp)) return false;
  memcpy(tmp, sps + 1, sn - 1);
  Bits b(tmp, unescape(tmp, sn - 1));
  const int prof = b.u(8);
  b.u(16);
  b.ue();
  if (prof == 100 || prof == 110 || prof == 122 || prof == 244) {
    if (b.ue() != 1 || b.ue() || b.ue() || b.u(1) || b.u(1)) return false;   // only 4:2:0, 8 bit, no scaling lists
  }
  log2Fn = b.ue() + 4;
  pocType = b.ue();
  if (pocType == 0) log2Poc = b.ue() + 4;
  else if (pocType == 1) {
    pocZero = b.u(1);
    b.se(); b.se();
    for (uint32_t k = min(b.ue(), (uint32_t)255); k; k--) b.se();
  }
  b.ue();
  b.u(1);
  const uint32_t W = b.ue() + 1, H = b.ue() + 1;
  if (!b.u(1)) return false;   // interlaced
  b.u(1);
  uint32_t cr[4] = {};
  if (b.u(1)) for (auto& x : cr) x = b.ue();
  if (b.over() || W > 256 || H > 256 || (cr[0] + cr[1]) * 2 >= W * 16 || (cr[2] + cr[3]) * 2 >= H * 16) return false;
  if (cr[0] || cr[2]) return false;   // cut off on the left / top: never seen
  fullRange = false;
  if (b.u(1)) {
    if (b.u(1) && b.u(8) == 255) b.u(32);
    if (b.u(1)) b.u(1);
    if (b.u(1)) { b.u(3); fullRange = b.u(1); }
  }
  if ((int)W != mbW || !w) {
    heap_caps_free(w);
    heap_caps_free(top);
    heap_caps_free(topPx);
    w = (Work*)fastMem(sizeof(Work));
    top = (H264Mb*)fastMem(W * sizeof(H264Mb));
    topPx = (uint8_t*)fastMem(W * 32);
    if (!w || !top || !topPx) { mbW = 0; err = "Out of memory"; return false; }
    memset(w, 0, sizeof(Work));
    w->tables();
  }
  mbW = W;
  mbH = H;
  width = W * 16 - cr[1] * 2;
  height = H * 16 - cr[3] * 2;

  memcpy(tmp, pps + 1, pn - 1);
  size_t n = unescape(tmp, pn - 1);
  while (n && !tmp[n - 1]) n--;
  if (!n) return false;
  size_t bits = n * 8 - 1 - __builtin_ctz(tmp[n - 1]);   // without the stop bit
  Bits q(tmp, n);
  q.ue(); q.ue();
  if (!q.u(1)) { err = "Unsupported camera video (CAVLC)"; return false; }
  pocPres = q.u(1);
  if (q.ue()) return false;   // slice groups
  q.ue(); q.ue();
  q.u(3);
  initQp = 26 + q.se();
  q.se();
  cOff[0] = cOff[1] = q.se();
  dbkCtrl = q.u(1);
  q.u(1);
  redundant = q.u(1);
  t8 = false;
  if (q.pos < bits) {
    t8 = q.u(1);
    if (q.u(1)) return false;
    cOff[1] = q.se();
  }
  err = "";
  return true;
}

// ---------------------------------------------------------------------
//  Slices
// ---------------------------------------------------------------------
bool H264Key::decode(uint8_t* au, size_t len, Out out, void* ctx) {
  if (!w) return false;
  for (int i = 0; i < mbW; i++) top[i].slice = -1;
  int done = 0, id = 0;
  err = "Camera video is damaged";
  for (size_t p = 0; p + 4 < len;) {
    const size_t n = (size_t)au[p] << 24 | au[p + 1] << 16 | au[p + 2] << 8 | au[p + 3];
    p += 4;
    if (!n || n > len - p) return false;
    if (!slice(au + p + 1, n - 1, out, ctx, done, id++)) return false;
    p += n;
  }
  if (done != mbW * mbH) return false;
  err = "";
  return true;
}

__attribute__((optimize("O2"))) bool IRAM_ATTR H264Key::slice(uint8_t* d, size_t n, Out out, void* octx, int& done, int id) {
  Work& k = *w;
  n = unescape(d, n);
  Bits b(d, n);
  int mb = b.ue();
  const uint32_t type = b.ue();
  if (mb != done || type % 5 != 2) return false;
  b.ue();
  b.u(log2Fn);
  b.ue();
  if (pocType == 0) { b.u(log2Poc); if (pocPres) b.se(); }
  else if (pocType == 1 && !pocZero) { b.se(); if (pocPres) b.se(); }
  if (redundant && b.ue()) return true;   // a spare copy
  b.u(2);
  k.qp = initQp + b.se();
  if (dbkCtrl && b.ue() != 1) { b.se(); b.se(); }
  if (b.over() || k.qp < 0 || k.qp > 51) return false;
  k.contexts();
  k.end = d + n;
  k.bad = false;
  k.start(d + ((b.pos + 7) >> 3));
  k.lastDelta = 0;
  k.left.slice = -1;
  static_assert(S % 4 == 0, "aligned prediction rows");
  uint8_t* const Y = k.y + S + 8;
  uint8_t* const CP[2] = { k.u + S + 8, k.v + S + 8 };
  uint8_t* const topC[2] = { topPx + mbW * 16, topPx + mbW * 24 };
  H264Mb none;
  none.slice = -1;

  for (;; mb++) {
    if (mb >= mbW * mbH) return false;
    const int mx = mb % mbW, my = mb / mbW;
    if (!mx) k.left.slice = -1;
    H264Mb &A = k.left, &B = top[mx], &C = k.cur;
    const bool aL = A.slice == id, aT = B.slice == id;
    // corner: the macroblock above left belongs to this slice when it started at least that early
    const bool aTR = mx + 1 < mbW && top[mx + 1].slice == id;
    const bool aTL = mx && my && k.y[4] == 1;   // set below, when the line above was loaded

    C.slice = id;
    C.t8 = C.cbp = C.chroma = C.dc = 0;
    C.nzC[0] = C.nzC[1] = 0;
    C.nz = 0;
    memset(C.modeB, 2, 4);
    memset(C.modeR, 2, 4);

    int mode16 = 0;
    if (!k.bin(3 + (aL && A.type != MB_NXN) + (aT && B.type != MB_NXN))) C.type = MB_NXN;
    else if (k.terminate()) C.type = MB_PCM;
    else {
      C.type = MB_16;
      if (k.bin(6)) C.cbp = 15;
      if (k.bin(7)) C.cbp |= k.bin(8) ? 0x20 : 0x10;
      mode16 = k.bin(9) << 1;
      mode16 |= k.bin(10);
    }

    if (C.type == MB_PCM) {
      const uint8_t* s = k.need == -8 ? k.p : k.p + 1;   // aligned to the next byte
      if (s + 384 > k.end) return false;
      for (int y = 0; y < 16; y++, s += 16) memcpy(Y + y * S, s, 16);
      for (int c = 0; c < 2; c++) for (int y = 0; y < 8; y++, s += 8) memcpy(CP[c] + y * S, s, 8);
      k.start(s);
      C.cbp = 0x2F;
      C.dc = 7;
      C.nz = 0xFFFF;
      C.nzC[0] = C.nzC[1] = 15;
      k.lastDelta = 0;
    } else {
      uint8_t modes[16];
      if (C.type == MB_NXN) {
        if (t8) C.t8 = k.bin(399 + (aL && A.t8) + (aT && B.t8));
        const int step = C.t8 ? 4 : 1;
        for (int i = 0; i < 16; i += step) {
          const int x = BLKX[i], y = BLKY[i];
          const int ma = x ? modes[y * 4 + x - 1] : aL ? A.modeR[y] : 9, mb_ = y ? modes[y * 4 - 4 + x] : aT ? B.modeB[x] : 9;
          int m = ma == 9 || mb_ == 9 ? 2 : min(ma, mb_);
          if (!k.bin(68)) {
            int r = k.bin(69);
            r |= k.bin(69) << 1;
            r |= k.bin(69) << 2;
            m = r + (r >= m);
          }
          modes[y * 4 + x] = m;
          if (C.t8) modes[y * 4 + x + 1] = modes[y * 4 + x + 4] = modes[y * 4 + x + 5] = m;
        }
        for (int i = 0; i < 4; i++) { C.modeB[i] = modes[12 + i]; C.modeR[i] = modes[i * 4 + 3]; }
      }
      if (k.bin(64 + (aL && A.chroma) + (aT && B.chroma))) C.chroma = !k.bin(67) ? 1 : !k.bin(67) ? 2 : 3;
      if (C.type == MB_NXN) {
        int l = 0;
        l |= k.bin(73 + (aL && !(A.cbp & 2)) + 2 * (aT && !(B.cbp & 4)));
        l |= k.bin(73 + !(l & 1) + 2 * (aT && !(B.cbp & 8))) << 1;
        l |= k.bin(73 + (aL && !(A.cbp & 8)) + 2 * !(l & 1)) << 2;
        l |= k.bin(73 + !(l & 4) + 2 * !(l & 2)) << 3;
        C.cbp = l;
        const int ca = aL ? A.cbp >> 4 : 0, cb = aT ? B.cbp >> 4 : 0;
        if (k.bin(77 + !!ca + 2 * !!cb)) C.cbp |= k.bin(81 + (ca == 2) + 2 * (cb == 2)) ? 0x20 : 0x10;
      }
      if (C.cbp || C.type == MB_16) {
        int v = 0, c = k.lastDelta != 0;
        while (k.bin(60 + c)) {
          c = 2 + (c >> 1);
          if (++v > 104) return false;
        }
        k.lastDelta = v & 1 ? (v + 1) >> 1 : -(v >> 1);
        k.qp = (k.qp + k.lastDelta + 52) % 52;
      } else k.lastDelta = 0;

      // edges from the row above
      if (aT) {
        memcpy(Y - S, topPx + mx * 16, 16);
        for (int c = 0; c < 2; c++) memcpy(CP[c] - S, topC[c] + mx * 8, 8);
      }
      if (aTR) memcpy(Y - S + 16, topPx + mx * 16 + 16, 8);

      // luma: "coded" flags of the neighbours, line by line with the current block
      const int q6 = k.qp % 6, qd = k.qp / 6;
      auto cbfL = [&](int x, int y) {
        const int a = x ? C.nz >> (y * 4 + x - 1) & 1 : aL ? A.nz >> (y * 4 + 3) & 1 : 1;
        const int t = y ? C.nz >> (y * 4 - 4 + x) & 1 : aT ? B.nz >> (12 + x) & 1 : 1;
        return a + 2 * t;
      };
      if (C.type == MB_16) {
        predict16(Y, mode16, aL, aT);
        int32_t dc[16] = {};
        memset(k.dc4, 0, sizeof(k.dc4));
        if (k.residual(0, (aL ? A.dc & 1 : 1) + 2 * (aT ? B.dc & 1 : 1), 0, 16, ZIG4, nullptr, 0)) {
          C.dc |= 1;
          int32_t t[16];
          const int32_t* s = k.dc4;
          for (int i = 0; i < 4; i++, s += 4) {
            const int a = s[0] + s[1], b2 = s[0] - s[1], c = s[2] + s[3], e = s[2] - s[3];
            t[i * 4] = a + c; t[i * 4 + 1] = a - c; t[i * 4 + 2] = b2 - e; t[i * 4 + 3] = b2 + e;
          }
          const int sc = 16 * k.scale4[q6][0];
          for (int i = 0; i < 4; i++) {
            const int a = t[i] + t[4 + i], b2 = t[i] - t[4 + i], c = t[8 + i] + t[12 + i], e = t[8 + i] - t[12 + i];
            const int f[4] = { a + c, a - c, b2 - e, b2 + e };
            for (int y = 0; y < 4; y++)
              dc[y * 4 + i] = k.qp >= 36 ? (f[y] * sc) << (qd - 6) : (f[y] * sc + (1 << (5 - qd))) >> (6 - qd);
          }
        }
        for (int i = 0; i < 16; i++) {
          const int x = BLKX[i], y = BLKY[i];
          uint8_t* p = Y + y * 4 * S + x * 4;
          if ((C.cbp & 15) && k.residual(1, cbfL(x, y), 1, 15, ZIG4, k.scale4[q6], qd)) {
            C.nz |= 1 << (y * 4 + x);
            k.coef[0] = dc[y * 4 + x];
            idct4(p, k.coef);
          } else if (dc[y * 4 + x]) addDc(p, dc[y * 4 + x], 4);
        }
      } else if (C.t8) {
        uint8_t e_[25], *e = e_ + 8;
        for (int i = 0; i < 4; i++) {
          const int x = i & 1, y = i >> 1;
          uint8_t* p = Y + y * 8 * S + x * 8;
          const bool l = x || aL, t = y || aT;
          edge8(e, p, l, t, x ? t : y ? aL : aTL, i == 0 ? aT : i == 1 ? aTR : i == 2);
          predict<8>(p, modes[y * 8 + x * 2], e, l, t);
          if (C.cbp >> i & 1) {
            C.nz |= 0x33 << (y * 8 + x * 2);
            const int m = k.residual(5, -1, 0, 64, k.zig8, k.scale8[q6], qd);
            if (m == 1 && k.coef[0]) { addDc(p, k.coef[0], 8); k.coef[0] = 0; }
            else if (m) idct8(p, k.coef);
          }
        }
      } else {
        uint8_t e_[13], *e = e_ + 4;
        for (int i = 0; i < 16; i++) {
          const int x = BLKX[i], y = BLKY[i];
          uint8_t* p = Y + y * 4 * S + x * 4;
          const bool l = x || aL, t = y || aT;
          edge4(e, p, t, y ? !(x == 3 || (x == 1 && (y & 1))) : x < 3 ? aT : aTR);
          predict<4>(p, modes[y * 4 + x], e, l, t);
          if (C.cbp >> (i >> 2) & 1) {
            const int m = k.residual(2, cbfL(x, y), 0, 16, ZIG4, k.scale4[q6], qd);
            if (m) {
              C.nz |= 1 << (y * 4 + x);
              if (m == 1 && k.coef[0]) { addDc(p, k.coef[0], 4); k.coef[0] = 0; }
              else idct4(p, k.coef);
            }
          }
        }
      }

      // chroma: first the DC blocks of both colours, then the others
      int32_t dcC[2][4] = {};
      int qc[2];
      for (int c = 0; c < 2; c++) {
        predictC(CP[c], C.chroma, aL, aT);
        const int q = constrain(k.qp + cOff[c], 0, 51);
        qc[c] = q < 30 ? q : QPC[q - 30];
      }
      if (C.cbp >> 4)
        for (int c = 0; c < 2; c++) {
          const int bit = 2 << c;
          memset(k.dc4, 0, 16);
          if (!k.residual(3, (aL ? !!(A.dc & bit) : 1) + 2 * (aT ? !!(B.dc & bit) : 1), 0, 4, nullptr, nullptr, 0)) continue;
          C.dc |= bit;
          const int32_t* s = k.dc4;
          const int f[4] = { (int)(s[0] + s[1] + s[2] + s[3]), (int)(s[0] - s[1] + s[2] - s[3]), (int)(s[0] + s[1] - s[2] - s[3]),
                             (int)(s[0] - s[1] - s[2] + s[3]) };
          for (int i = 0; i < 4; i++) dcC[c][i] = ((f[i] * 16 * k.scale4[qc[c] % 6][0]) << (qc[c] / 6)) >> 5;
        }
      for (int c = 0; c < 2; c++)
        for (int i = 0; i < 4; i++) {
          const int x = i & 1, y = i >> 1;
          uint8_t* p = CP[c] + y * 4 * S + x * 4;
          int m = 0;
          if (C.cbp & 0x20) {
            const int a = x ? C.nzC[c] >> (i - 1) & 1 : aL ? A.nzC[c] >> (i + 1) & 1 : 1;
            const int t = y ? C.nzC[c] >> (i - 2) & 1 : aT ? B.nzC[c] >> (i + 2) & 1 : 1;
            m = k.residual(4, a + 2 * t, 1, 15, ZIG4, k.scale4[qc[c] % 6], qc[c] / 6);
          }
          if (m) {
            C.nzC[c] |= 1 << i;
            k.coef[0] = dcC[c][i];
            idct4(p, k.coef);
          } else if (dcC[c][i]) addDc(p, dcC[c][i], 4);
        }
    }
    if (k.bad) return false;
    if (!out(octx, mx, my, Y, CP[0], CP[1])) return false;
    done = mb + 1;

    // for the next one: the corner first, it is overwritten now
    k.y[4] = B.slice == id;
    Y[-S - 1] = topPx[mx * 16 + 15];
    memcpy(topPx + mx * 16, Y + 15 * S, 16);
    for (int y = 0; y < 16; y++) Y[y * S - 1] = Y[y * S + 15];
    for (int c = 0; c < 2; c++) {
      CP[c][-S - 1] = topC[c][mx * 8 + 7];
      memcpy(topC[c] + mx * 8, CP[c] + 7 * S, 8);
      for (int y = 0; y < 8; y++) CP[c][y * S - 1] = CP[c][y * S + 7];
    }
    A = C;
    top[mx] = C;
    if (k.terminate()) return true;
  }
}
