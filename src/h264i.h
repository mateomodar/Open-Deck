#pragma once
// Small H.264 decoder for key frames only (I slices, CABAC, 8 bit 4:2:0, progressive), as the
// cameras of Bambu Lab X1 / H2 / P2S send them. A key frame needs no other picture, so nothing
// of the size of a picture is kept: every macroblock (16 x 16 pixels) goes straight to `out`.
// The deblocking filter is left out: it only smooths, and the picture is made smaller anyway.
#include <stdint.h>
#include <stddef.h>

#define H264_STRIDE 32

struct H264Mb;   // neighbour data of one macroblock

class H264Key {
 public:
  ~H264Key();
  // y: 16 x 16, u and v: 8 x 8 pixels, all with H264_STRIDE bytes per line. False: stop.
  typedef bool (*Out)(void* ctx, int mbX, int mbY, const uint8_t* y, const uint8_t* u, const uint8_t* v);

  // Parameter sets as received (with the NAL header byte). False: `err` says why.
  bool setup(const uint8_t* sps, size_t spsLen, const uint8_t* pps, size_t ppsLen);
  // au: slices, each with its length (4 bytes, big endian) in front. Changed while decoding.
  bool decode(uint8_t* au, size_t len, Out out, void* ctx);

  const char* err = "";
  int  width = 0, height = 0;   // visible part
  int  mbW = 0, mbH = 0;
  bool fullRange = false;

 private:
  struct Work;
  Work*    w = nullptr;
  H264Mb*  top = nullptr;          // row above, one per column
  uint8_t* topPx = nullptr;        // last pixel line of the row above: Y, U, V
  int      log2Fn = 4, pocType = 0, log2Poc = 4;
  bool     pocZero = false, pocPres = false, redundant = false, dbkCtrl = false, t8 = false;
  int      initQp = 26, cOff[2] = {};

  bool slice(uint8_t* p, size_t n, Out out, void* ctx, int& done, int id);
};
