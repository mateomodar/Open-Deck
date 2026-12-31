// Live camera view of one printer (opened from the detail page). Cameras that send JPEG
// pictures are supported, and the H.264 video of Bambu Lab X1 / H2 / P2S: whole video is too
// heavy for this chip, but its key frames (about one per second) are complete pictures.
// Not supported: Creality K2 / SparkX (WebRTC), Elegoo resin, Anycubic.
//   Bambu Lab X1 / H2 / P2S  RTSP over TLS on port 322 ("LAN Only Liveview" on the printer),
//                      see rtsp.cpp and h264i.cpp
//   Bambu Lab A1 / P1  port 6000, TLS, LAN access code: after an 80-byte login the printer
//                      keeps sending JPEG pictures, each with a 16-byte header
//   Creality K1        MJPEG streamer on port 8080
//   Klipper            the webcam's stream (MJPEG) or snapshot address, asked from Moonraker
//   Elegoo Centauri    MJPEG on port 3031, switched on with an SDCP command
//   Prusa              PrusaLink snapshots, again and again
// One task (core 0, away from the UI) reads the pictures, decodes them with TJpgDec (from LVGL)
// and scales them while decoding to the requested size, corrected for the panel's non-square
// pixels. Pictures the display is too slow for wait at the printer: there is always only one
// on its way to the UI.
#include "model.h"
#include "board.h"
#include "http_util.h"
#include "rtsp.h"
#include <new>
#include "h264i.h"
#include <WiFiClientSecure.h>
#include <ArduinoJson.h>
#include <esp_heap_caps.h>
#include <freertos/idf_additions.h>
#include <lvgl.h>
#include <libs/tjpgd/tjpgd.h>

#define JPG_MAX      (2 * 1024 * 1024)
#define PSRAM_SPARE  (256 * 1024)   // stays free for the printer connections and previews
#define VIDEO_SPARE  (96 * 1024)    // the same for video in full screen (previews wait, see camera_full)
// Separate decoding, pending and incoming frames. Keep only the newest pending IDR.
#define VIDEO_SLOT   (240 * 1024)
#define IDLE_MS      10000    // no data for this long: connection lost
#define SNAP_MS      700      // snapshot cameras: one picture every ... ms
#define RETRY_MS     2000     // connection lost: next attempt
#define MAX_RETRIES  5

// ---------------------------------------------------------------------
//  Shared with the UI (LOCK / UNLOCK)
// ---------------------------------------------------------------------
static volatile uint32_t camGen = 0;   // changes when a view is opened or closed: the task gives up the old one
static bool       camWorking = false;  // includes cleanup after camera_stop
static int        camSlot = -1;        // -1: no view open
static int        camMaxW, camMaxH;
static CamState   camState = CAM_LOADING;
static char       camMsg[64];
static uint16_t*  camPx = nullptr;     // newest picture (RGB565), not yet taken by the UI
static int        camW, camH;
static uint16_t*  camDrop = nullptr;   // retiring video buffer offered to the UI
static bool       camRetained;
static bool       camKeep;             // camPx stays ours (video): the UI must not free it
static TaskHandle_t camTaskH = nullptr;

// ---------------------------------------------------------------------
//  The view the task is working on (only used by the task)
// ---------------------------------------------------------------------
struct Picture { uint16_t* px; size_t capacity; };
struct CamUrl { char host[64]; uint16_t port; char path[128]; };
static struct {
  uint32_t      gen;
  uint8_t       slot, brand;
  PrinterConfig pc;
  char          secret[48];
  char          msg[64];        // why it does not work
  uint8_t*      jpg;            // the picture being received
  size_t        cap;
  // Keep both display buffers until the view ends, even across reconnects.
  Picture       pictures[2];
  uint8_t       back;
  bool          retryStartup;
  uint32_t      frames;         // pictures shown so far
  uint8_t       bad;            // pictures in a row that could not be decoded
  int           halfFor;        // memory was too short for pictures of this width: half the size
  CamUrl        url[4];         // HTTP cameras: addresses to try
  uint8_t       urls;
  uint32_t      logAt, logFrames, logDecode;
} job;

static bool alive() { return camGen == job.gen; }
static void setMsg(const char* m) { strlcpy(job.msg, m, sizeof(job.msg)); }

// waits; false when the view was closed meanwhile
static bool pauseMs(uint32_t ms) {
  uint32_t t0 = millis();
  while (alive() && millis() - t0 < ms) vTaskDelay(pdMS_TO_TICKS(5));
  return alive();
}

static void report(CamState st) {
  LOCK();
  if (alive()) {
    camState = st;
    strlcpy(camMsg, job.msg, sizeof(camMsg));
  }
  UNLOCK();
}

static bool reserve(size_t n) {
  if (n <= job.cap) return true;
  size_t cap = max(n + n / 4, (size_t)65536);
  uint8_t* p = n <= JPG_MAX ? (uint8_t*)heap_caps_realloc(job.jpg, cap, MALLOC_CAP_SPIRAM) : nullptr;
  if (!p) { setMsg("Out of memory"); return false; }
  job.jpg = p;
  job.cap = cap;
  return true;
}

// ---------------------------------------------------------------------
//  JPEG decode, scaled on the fly (up or down) to the size of the view
// ---------------------------------------------------------------------
struct Dec {
  const uint8_t* src;
  size_t len, pos;
  int srcW, srcH, outW, outH;
  int boxW, boxH;         // source pixels averaged into one output pixel
  uint16_t* px;
  uint16_t* xmap;         // output column -> source column
  uint32_t rested;        // millis() of the last break
};

static size_t jpgIn(JDEC* jd, uint8_t* buf, size_t n) {
  Dec* d = (Dec*)jd->device;
  size_t left = d->len - d->pos;
  if (n > left) n = left;
  if (buf) memcpy(buf, d->src + d->pos, n);
  d->pos += n;
  return n;
}

// one block (8 x 8 .. 16 x 16 pixels) of the picture: fill the output pixels that lie in it
static int jpgOut(JDEC* jd, void* bmp, JRECT* r) {
  Dec* d = (Dec*)jd->device;
  if (!alive()) return 0;
  // A big picture takes seconds. Without breaks the core's idle task would starve, and the
  // task watchdog restarts the display after 5 s.
  if (!r->left && millis() - d->rested > 200) {
    vTaskDelay(pdMS_TO_TICKS(2));
    d->rested = millis();
  }
  const uint8_t* px = (const uint8_t*)bmp;   // blue, green, red
  const int w = r->right - r->left + 1, h = r->bottom - r->top + 1;
  const int x0 = (r->left * d->outW + d->srcW - 1) / d->srcW;
  for (int oy = (r->top * d->outH + d->srcH - 1) / d->srcH; oy < d->outH; oy++) {
    int sy = oy * d->srcH / d->outH - r->top;
    if (sy >= h) break;
    const int y1 = min(sy + d->boxH, h);
    uint16_t* out = d->px + (size_t)oy * d->outW;
    for (int ox = x0; ox < d->outW; ox++) {
      int sx = d->xmap[ox] - r->left;
      if (sx >= w) break;
      const int x1 = min(sx + d->boxW, w);
      uint32_t sr = 0, sg = 0, sb = 0;
      for (int y = sy; y < y1; y++) {
        const uint8_t* p = px + (y * w + sx) * 3;
        for (int x = sx; x < x1; x++, p += 3) { sb += p[0]; sg += p[1]; sr += p[2]; }
      }
      const uint32_t n = (y1 - sy) * (x1 - sx);
      if (n > 1) { sr /= n; sg /= n; sb /= n; }
      out[ox] = ((sr & 0xF8) << 8) | ((sg & 0xFC) << 3) | (sb >> 3);
    }
  }
  return 1;
}

// size of a picture that fits into maxW x maxH with the right proportions on the glass
static void fitSize(Dec& d, int maxW, int maxH) {
  float hFromW = (float)maxW * d.srcH / (d.srcW * PIX_ASPECT);
  if (hFromW <= maxH) { d.outW = maxW; d.outH = (int)hFromW; }
  else { d.outH = maxH; d.outW = (int)((float)maxH * d.srcW * PIX_ASPECT / d.srcH); }
  d.outW = constrain(d.outW, 1, SCREEN_W);
  d.outH = constrain(d.outH, 1, SCREEN_H);
}

static void scaleSetup(Dec& d) {
  d.boxW = max(1, d.srcW / d.outW);
  d.boxH = max(1, d.srcH / d.outH);
  for (int x = 0; x < d.outW; x++) d.xmap[x] = x * d.srcW / d.outW;
}

// buffer for the picture (d.px) and its scaling; srcW, srcH and xmap are set
static bool allocPicture(Dec& d, int maxW, int maxH) {
  fitSize(d, maxW, maxH);
  const size_t need = (size_t)d.outW * d.outH * 2;
  if (job.halfFor != maxW && heap_caps_get_free_size(MALLOC_CAP_SPIRAM) > need + PSRAM_SPARE)
    d.px = (uint16_t*)heap_caps_malloc(need, MALLOC_CAP_SPIRAM);
  if (!d.px) {   // memory is short (8 printers with previews): half the size, the UI enlarges it
    job.halfFor = maxW;
    fitSize(d, maxW / 2, maxH / 2);
    d.px = (uint16_t*)heap_caps_malloc((size_t)d.outW * d.outH * 2, MALLOC_CAP_SPIRAM);
  }
  if (d.px) scaleSetup(d);
  return d.px != nullptr;
}

// picture into a new buffer (d.px, RGB565)
static bool decodeJpeg(Dec& d, int maxW, int maxH) {
  const size_t POOL = 8192;
  uint8_t* pool = (uint8_t*)heap_caps_malloc(POOL + SCREEN_W * sizeof(uint16_t), MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
  if (!pool) { setMsg("Out of memory"); return false; }
  d.xmap = (uint16_t*)(pool + POOL);
  JDEC jd;
  JRESULT rc = jd_prepare(&jd, jpgIn, pool, POOL, &d);
  if (rc == JDR_OK) {
    d.srcW = jd.width;
    d.srcH = jd.height;
    if (allocPicture(d, maxW, maxH)) rc = jd_decomp(&jd, jpgOut, 0);
  }
  heap_caps_free(pool);
  if (rc == JDR_OK && d.px) return true;
  if (rc == JDR_OK) setMsg("Out of memory");
  else snprintf(job.msg, sizeof(job.msg), "Unsupported camera picture (%d)", (int)rc);
  free(d.px);
  d.px = nullptr;
  return false;
}

// waits until the UI has taken the previous picture, then: size of the view. False: view closed
static bool nextSize(int& maxW, int& maxH) {
  for (;;) {
    LOCK();
    bool waiting = camPx != nullptr;
    maxW = camMaxW;
    maxH = camMaxH;
    UNLOCK();
    if (!waiting) return alive();
    if (!pauseMs(5)) return false;
  }
}

// Hands a decoded picture to the UI (took: ms for decoding; keep: the buffer stays ours).
// False: view closed
static bool publish(Dec& d, size_t len, uint32_t took, bool keep = false) {
  const uint32_t t1 = millis();
  job.bad = 0;
  LOCK();
  bool ok = alive();
  if (ok) {
    camPx = d.px;
    camKeep = keep;
    camW = d.outW;
    camH = d.outH;
    camState = CAM_LIVE;
  }
  UNLOCK();
  if (!ok) { if (!keep) free(d.px); return false; }
  job.logDecode += took;
  if (!job.frames++ || t1 - job.logAt > 10000) {
    uint32_t n = job.frames - job.logFrames;
    Serial.printf("[%s] camera: %d x %d (%u KB) shown as %d x %d, %.1f pictures/s, decoding %lu ms\n", job.pc.name, d.srcW,
                  d.srcH, (unsigned)(len / 1024), d.outW, d.outH, job.frames > 1 ? n * 1000.0f / (t1 - job.logAt) : 0.0f,
                  (unsigned long)(job.logDecode / n));
    job.logAt = t1;
    job.logFrames = job.frames;
    job.logDecode = 0;
  }
  return true;
}

// Decodes one received picture and hands it to the UI. False: stop reading from this camera.
static bool showFrame(const uint8_t* jpg, size_t len) {
  int maxW, maxH;
  if (!nextSize(maxW, maxH)) return false;
  Dec d = {};
  d.src = jpg;
  d.len = len;
  uint32_t t0 = millis();
  d.rested = t0;
  if (!decodeJpeg(d, maxW, maxH)) return alive() && ++job.bad < 3;   // one may be incomplete: try the next
  if (!publish(d, len, millis() - t0)) return false;
  return pauseMs(20);   // time for the other tasks on this core
}

// ---------------------------------------------------------------------
//  Bambu Lab A1 / P1: port 6000
// ---------------------------------------------------------------------
static bool readN(WiFiClientSecure& c, uint8_t* buf, size_t n) {
  size_t got = 0;
  uint32_t t0 = millis();
  while (got < n && alive()) {
    int av = c.available();
    if (av > 0) {
      int r = c.read(buf + got, min((size_t)av, n - got));
      if (r > 0) { got += r; t0 = millis(); }
    } else {
      if (!c.connected() || millis() - t0 > IDLE_MS) return false;
      vTaskDelay(pdMS_TO_TICKS(5));
    }
  }
  return got == n;
}

static void bambuJpeg() {
  IPAddress ip;
  if (!ip.fromString(job.pc.ip)) { setMsg("Invalid IP address"); return; }
  WiFiClientSecure c;
  c.setInsecure();   // self-signed printer certificate
  c.setHandshakeTimeout(8);
  if (!c.connect(ip, 6000, 5000)) { setMsg("Camera not reachable"); return; }
  uint8_t auth[80] = {};
  auth[0] = 0x40;          // payload size
  auth[5] = 0x30;          // 0x3000: login
  strlcpy((char*)auth + 16, "bblp", 32);
  strlcpy((char*)auth + 48, job.pc.code, 32);
  c.write(auth, sizeof(auth));
  for (;;) {
    uint8_t hdr[16];
    if (!readN(c, hdr, 16)) { setMsg("No picture from the camera"); break; }
    uint32_t size = hdr[0] | (hdr[1] << 8) | (hdr[2] << 16) | ((uint32_t)hdr[3] << 24);
    if (size < 100 || size > JPG_MAX) {
      setMsg("No picture from the camera");   // X1 / H2 series answer with an error here
      break;
    }
    if (!reserve(size)) break;
    if (!readN(c, job.jpg, size)) { setMsg("No picture from the camera"); break; }
    if (!showFrame(job.jpg, size)) break;
  }
  c.stop();
}

// ---------------------------------------------------------------------
//  Bambu Lab X1 / H2 / P2S: H.264 video, only the key frames
//  One task receives, another one decodes, so that no key frame is missed meanwhile.
// ---------------------------------------------------------------------
struct Video {
  RtspH264      rtsp;
  TaskHandle_t  decoder;              // told when there is something new
  // The receiver, pending keyframe and decoder each use a separate slot.
  uint8_t*      in[3];
  size_t        incoming;
  size_t        workAt, workLen, nextAt, nextLen;   // length 0: none
  uint8_t       sps[128], pps[128];
  uint16_t      spsLen, ppsLen;
  volatile bool connected, stop, ended;
};
static Video* vid;

static void videoTask(void*) {
  Video& v = *vid;
  v.rtsp.alive = [] { return alive() && !vid->stop; };
  v.rtsp.take = [](size_t& cap) -> uint8_t* {
    LOCK();
    size_t at = 0;
    while ((vid->workLen && at == vid->workAt) || (vid->nextLen && at == vid->nextAt))
      ++at;
    vid->incoming = at;
    UNLOCK();
    cap = VIDEO_SLOT;
    return vid->in[at];
  };
  if (v.rtsp.open(job.pc.ip, 322, "/streaming/live/1", "bblp", job.pc.code)) {
    v.connected = true;
    // Drain incoming bursts ahead of background MQTT work. The socket wait
    // blocks when idle. Yield periodically even on continuous backlog.
    vTaskPrioritySet(nullptr, 3);
    while (v.rtsp.nextKeyFrame()) {
      LOCK();
      v.nextLen = v.rtsp.auLen;
      v.nextAt = v.incoming;
      v.rtsp.release();
      memcpy(v.sps, v.rtsp.sps, v.spsLen = v.rtsp.spsLen);
      memcpy(v.pps, v.rtsp.pps, v.ppsLen = v.rtsp.ppsLen);
      UNLOCK();
      xTaskNotifyGive(v.decoder);
    }
    vTaskPrioritySet(nullptr, 2);
  }
  v.rtsp.close();
  v.rtsp.release();
  TaskHandle_t d = v.decoder;
  v.ended = true;   // v may be gone from here on
  xTaskNotifyGive(d);
  vTaskSuspend(nullptr);
}

struct VideoOut { Dec d; bool full; };

// one macroblock: fill the output pixels that lie in it
static bool IRAM_ATTR __attribute__((optimize("O3"))) videoOut(void* ctx, int mx, int my, const uint8_t* Y, const uint8_t* U, const uint8_t* V) {
  VideoOut& o = *(VideoOut*)ctx;
  Dec& d = o.d;
  if (!mx) {
    if (!alive()) return false;
    if (millis() - d.rested > 200) {   // see jpgOut
      vTaskDelay(pdMS_TO_TICKS(2));
      d.rested = millis();
    }
  }
  const int left = mx * 16, top = my * 16;
  const int x0 = (left * d.outW + d.srcW - 1) / d.srcW;
  for (int oy = (top * d.outH + d.srcH - 1) / d.srcH; oy < d.outH; oy++) {
    const int sy = oy * d.srcH / d.outH - top;
    if (sy >= 16) break;
    const int y1 = min(sy + d.boxH, 16), cy = ((sy + y1 - 1) >> 2) * H264_STRIDE;
    uint16_t* out = d.px + (size_t)oy * d.outW;
    const int y = (sy + y1 - 1) / 2;
    const int dy = y + 1 < y1 ? H264_STRIDE : 0;
    const uint8_t* row = Y + y * H264_STRIDE;
    for (int ox = x0; ox < d.outW; ox++) {
      const unsigned col = d.xmap[ox] - left * 2;
      if (col >= 32) break;
      const int cx = col >> 2, dx = col & 1;
      const uint8_t* p = row + (col >> 1);
      const int s = (p[0] + p[dx] + p[dy] + p[dy + dx] + 2) >> 2;
      const int u = U[cy + cx] - 128, v = V[cy + cx] - 128;
      int r, g, b;   // ITU-R BT.709, x 1024
      if (o.full) {
        const int l = s * 1024;
        r = l + 1613 * v; g = l - 192 * u - 479 * v; b = l + 1900 * u;
      } else {
        const int l = (s - 16) * 1192;
        r = l + 1836 * v; g = l - 218 * u - 546 * v; b = l + 2163 * u;
      }
      r = constrain(r >> 10, 0, 255);
      g = constrain(g >> 10, 0, 255);
      b = constrain(b >> 10, 0, 255);
      out[ox] = (r & 0xF8) << 8 | (g & 0xFC) << 3 | b >> 3;
    }
  }
  return true;
}

// The UI may take ownership of the last displayed buffer across reconnects.
static void dropPicture(uint16_t* p) {
  if (!p) return;
  LOCK();
  if (camPx == p) {
    // A completed frame is still queued. Hand it over like a JPEG.
    camKeep = false;
    UNLOCK();
    return;
  }
  camRetained = false;
  camDrop = p;
  bool wait = alive();
  UNLOCK();
  while (wait && alive()) {   // view closed: the UI has already dropped it
    LOCK();
    wait = camDrop != nullptr;
    UNLOCK();
    if (wait) vTaskDelay(pdMS_TO_TICKS(5));
  }
  LOCK();
  if (camDrop == p) camDrop = nullptr;
  bool retained = camRetained;
  UNLOCK();
  if (!retained) free(p);
}

// Two pictures take turns: the UI shows one while the next is decoded into the other. They
// change over only when the new one is complete, so half a picture is never on screen.

// Reserve the largest blocks before the three smaller input slots and TLS.
// Both frames share the same capacity even when the heap is fragmented.
static bool reserveVideo(Picture* pic) {
  if (pic[0].px && pic[1].px) return true;
  const size_t available = heap_caps_get_free_size(MALLOC_CAP_SPIRAM);
  for (unsigned percent : {100u, 90u, 75u, 50u, 40u}) {
    const size_t bytes = size_t(SCREEN_W * percent / 100) * (SCREEN_H * percent / 100) * 2;
    if (available < 2 * bytes + 3 * VIDEO_SLOT + VIDEO_SPARE) continue;
    for (int i = 0; i < 2; ++i) {
      if (heap_caps_get_largest_free_block(MALLOC_CAP_SPIRAM) < bytes) break;
      pic[i].px = (uint16_t*)heap_caps_malloc(bytes, MALLOC_CAP_SPIRAM);
      if (!pic[i].px) break;
      pic[i].capacity = bytes;
    }
    if (pic[1].px) {
      return true;
    }
    free(pic[0].px);
    pic[0] = {};
  }
  return false;
}

static bool videoPicture(Picture& p, Dec& d, int maxW, int maxH) {
  for (unsigned percent : {100u, 90u, 75u, 50u, 40u}) {
    fitSize(d, maxW * percent / 100, maxH * percent / 100);
    if (size_t(d.outW) * d.outH * 2 <= p.capacity) break;
  }
  if (d.outW > 480) d.outW &= ~3;
  if (size_t(d.outW) * d.outH * 2 > p.capacity) return false;
  d.px = p.px;
  if (d.px) {
    scaleSetup(d);
    // Pack source macroblock, center and neighbor flag once per column.
    for (int i = 0; i < d.outW; ++i) {
      const int start = d.xmap[i] & 15;
      const int end = min(start + d.boxW, 16);
      const int x = (start + end - 1) / 2;
      d.xmap[i] = (d.xmap[i] & ~15) * 2 + (x << 1) + (x + 1 < end);
    }
  }
  return d.px != nullptr;
}

static void decodeVideo() {
  vid = new (std::nothrow) Video();
  H264Key* dec = new (std::nothrow) H264Key();
  if (!vid || !dec) {
    delete dec;
    delete vid;
    vid = nullptr;
    setMsg("Out of memory");
    return;
  }
  uint16_t* xmap = (uint16_t*)heap_caps_malloc(SCREEN_W * sizeof(uint16_t), MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
  if (!xmap) xmap = (uint16_t*)heap_caps_malloc(SCREEN_W * sizeof(uint16_t), MALLOC_CAP_SPIRAM);
  Video& v = *vid;
  v.decoder = xTaskGetCurrentTaskHandle();
  Picture* pic = job.pictures;
  uint8_t& back = job.back;                // the one that is not on screen
  bool reserved = reserveVideo(pic);
  if (reserved) {
    for (auto& slot : v.in) slot = (uint8_t*)heap_caps_malloc(VIDEO_SLOT, MALLOC_CAP_SPIRAM);
  }
  setMsg("Out of memory");
  TaskHandle_t receiver = nullptr;
  if (reserved && xmap && v.in[0] && v.in[1] && v.in[2] && xTaskCreatePinnedToCoreWithCaps(videoTask, "camrx", 10240, nullptr, 2, &receiver, 0, MALLOC_CAP_SPIRAM) == pdPASS) {
    setMsg("No picture from the camera");
    for (;;) {
      LOCK();
      const bool ready = v.nextLen != 0;
      const bool ended = v.ended;
      UNLOCK();
      if (!alive() || (ended && !ready)) break;
      if (!ready) { ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(500)); continue; }
      int maxW, maxH;
      if (!nextSize(maxW, maxH)) break;   // the UI shows pic[back ^ 1] now
      LOCK();
      v.workAt = v.nextAt;
      v.workLen = v.nextLen;
      v.nextLen = 0;
      uint8_t sps[sizeof(v.sps)], pps[sizeof(v.pps)];
      const auto ns = v.spsLen, np = v.ppsLen;
      memcpy(sps, v.sps, ns);
      memcpy(pps, v.pps, np);
      UNLOCK();
      bool ok = dec->setup(sps, ns, pps, np);
      if (!ok) { setMsg(dec->err); break; }
      VideoOut o = {};
      o.d.srcW = dec->width;
      o.d.srcH = dec->height;
      o.d.xmap = xmap;
      o.full = dec->fullRange;
      const uint32_t t0 = o.d.rested = millis();
      if (!videoPicture(pic[back], o.d, maxW, maxH)) { setMsg("Out of memory"); break; }
      const size_t len = v.workLen;
      ok = dec->decode(v.in[v.workAt], len, videoOut, &o);
      LOCK();
      v.workLen = 0;
      UNLOCK();
      if (!ok) {
        if (!alive()) break;
        setMsg(dec->err);
        if (++job.bad < 3) continue;   // one may be incomplete: try the next
        break;
      }
      if (!publish(o.d, len, millis() - t0, true)) break;
      back ^= 1;
    }
    if (v.ended && !v.connected) setMsg(v.rtsp.err);
    job.retryStartup = v.ended && !job.frames && v.rtsp.retryable;
    if (alive()) Serial.printf("[%s] camera video ended: %s %s, %lu incomplete\n", job.pc.name, v.rtsp.why, v.rtsp.err, (unsigned long)v.rtsp.gaps);
    v.stop = true;
    while (!v.ended) vTaskDelay(pdMS_TO_TICKS(10));
    // Reap the suspended worker here. Self-deletion spawns a tiny IDF cleanup task.
    while (eTaskGetState(receiver) != eSuspended) vTaskDelay(1);
    vTaskDeleteWithCaps(receiver);
  }
  for (auto slot : v.in) free(slot);
  free(xmap);
  delete dec;
  delete vid;
  vid = nullptr;
}

// Decoding needs most of a core. Core 0 has the network and the encryption, so it runs beside
// the UI on core 1. The UI goes first (camera_start), so that every tap is noticed.
static void bambuVideo() {
  static volatile bool done;
  done = false;
  auto run = [](void*) {
    decodeVideo();
    done = true;
    vTaskSuspend(nullptr);
  };
  TaskHandle_t decoder = nullptr;
  const uint32_t caps = heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT) > 36000 &&
      heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT) >= 10240
      ? MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT : MALLOC_CAP_SPIRAM;
  if (xTaskCreatePinnedToCoreWithCaps(run, "camdec", 8192, nullptr, 1, &decoder, 1, caps) != pdPASS) {
    setMsg("Out of memory");
    return;
  }
  while (!done || eTaskGetState(decoder) != eSuspended) vTaskDelay(pdMS_TO_TICKS(20));
  vTaskDeleteWithCaps(decoder);
}

static void bambuCamera() {
  static const char* const JPEG[] = { "C11", "C12", "N1", "N2S" };   // P1P, P1S, A1 mini, A1
  for (const char* m : JPEG) if (!strcmp(job.pc.model, m)) { bambuJpeg(); return; }
  if (!job.pc.model[0]) {   // unknown model
    bambuJpeg();
    if (job.frames || !alive()) return;
  }
  bambuVideo();
}

// ---------------------------------------------------------------------
//  HTTP cameras: MJPEG stream (multipart) or a single JPEG that is asked for again and again
// ---------------------------------------------------------------------
struct BodyReader {
  HttpAnswer& a;
  uint8_t buf[512];
  int pos = 0, len = 0;
  BodyReader(HttpAnswer& ans) : a(ans) {}

  // some bytes of the body; 0: the stream ended, stalled or the view was closed
  int some(uint8_t* dst, size_t n) {
    uint32_t t0 = millis();
    while (alive() && millis() - t0 < IDLE_MS) {
      int r = http_read(a, dst, n);
      if (r > 0) return r;
      if (r < 0) return 0;
      vTaskDelay(pdMS_TO_TICKS(3));
    }
    return 0;
  }
  int get() {
    if (pos >= len) { pos = 0; len = some(buf, sizeof(buf)); }
    return pos < len ? buf[pos++] : -1;
  }
  bool bytes(uint8_t* dst, size_t n) {
    size_t k = min((size_t)(len - pos), n);   // what is already here
    memcpy(dst, buf + pos, k);
    pos += k;
    while (k < n) {
      int r = some(dst + k, n - k);
      if (!r) return false;
      k += r;
    }
    return true;
  }
  bool line(char* out, size_t n) {
    size_t k = 0;
    for (int ch; (ch = get()) >= 0;) {
      if (ch == '\n') { out[k] = 0; return true; }
      if (ch != '\r' && k < n - 1) out[k++] = (char)ch;
    }
    return false;
  }
};

// "--boundary", header lines, empty line, JPEG, and so on
static void readMjpeg(HttpAnswer& a) {
  BodyReader r(a);
  setMsg("No picture from the camera");   // if it ends before the first one
  for (;;) {
    char line[100];
    long len = -1;
    bool head = false;
    for (;;) {
      if (!r.line(line, sizeof(line))) return;
      if (!line[0]) { if (head) break; continue; }   // an empty line also ends the picture before
      head = true;
      if (!strncasecmp(line, "Content-Length:", 15)) len = atol(line + 15);
    }
    if (len > 0) {
      if (!reserve(len) || !r.bytes(job.jpg, len)) return;
    } else {   // no length given: from the start mark (FF D8) to the end mark (FF D9)
      int ch, prev = -1;
      for (len = 0; (ch = r.get()) >= 0; prev = ch) {
        if (!len) {
          if (prev != 0xFF || ch != 0xD8) continue;
          if (!reserve(2)) return;
          job.jpg[len++] = 0xFF;
        }
        if (!reserve(len + 1)) return;
        job.jpg[len++] = (uint8_t)ch;
        if (prev == 0xFF && ch == 0xD9) break;
      }
      if (ch < 0) return;
    }
    if (!showFrame(job.jpg, len)) return;
  }
}

// Reads from one address as long as it works. Returns the last HTTP status (< 0: not reachable).
static int httpCamera(const CamUrl& u, const char* user, const char* pass) {
  int st = 0;
  while (alive()) {
    HttpAnswer a;
    uint32_t t0 = millis();
    st = http_open(a, u.host, u.port, "GET", u.path, user, pass, 8000);
    if (st != 200 || !alive()) break;
    if (strcasestr(a.ctype, "multipart/")) { readMjpeg(a); break; }
    BodyReader r(a);
    size_t n = 0;
    while (millis() < a.deadline && reserve(n + 4096)) {
      int k = r.some(job.jpg + n, job.cap - n);
      if (!k) break;
      n += k;
      if (n >= 2 && (job.jpg[0] != 0xFF || job.jpg[1] != 0xD8)) break;   // not a JPEG: a web page, a video ...
    }
    a.c.stop();
    if (n < 100 || job.jpg[0] != 0xFF || job.jpg[1] != 0xD8) { setMsg("Camera picture format not supported"); break; }
    if (!showFrame(job.jpg, n)) break;
    uint32_t took = millis() - t0;
    if (took < SNAP_MS && !pauseMs(SNAP_MS - took)) break;
  }
  Serial.printf("[%s] camera: http://%s:%u%s -> %d\n", job.pc.name, u.host, u.port, u.path, st);
  return st;
}

static void addUrl(const char* host, uint16_t port, const char* path) {
  if (job.urls >= sizeof(job.url) / sizeof(job.url[0])) return;
  CamUrl& u = job.url[job.urls++];
  strlcpy(u.host, host, sizeof(u.host));
  u.port = port;
  snprintf(u.path, sizeof(u.path), "%s%s", path[0] == '/' ? "" : "/", path);
}

// a webcam address from Moonraker: "http://host:port/path" or "/path" (same host, web server on port 80)
static void addWebcamUrl(const char* url) {
  if (!url[0]) return;
  if (strncmp(url, "http://", 7)) {
    if (!strstr(url, "://")) addUrl(job.pc.ip, 80, url);   // https, rtsp, webrtc: cannot be shown
    return;
  }
  const char* h = url + 7;
  const char* sl = strchr(h, '/');
  char host[64];
  strlcpy(host, h, sl ? min(sizeof(host), (size_t)(sl - h) + 1) : sizeof(host));
  uint16_t port = 80;
  char* col = strchr(host, ':');
  if (col) { *col = 0; port = (uint16_t)atoi(col + 1); }
  bool self = !host[0] || !strcmp(host, "localhost") || !strcmp(host, "127.0.0.1");
  addUrl(self ? job.pc.ip : host, port, sl ? sl : "/");
}

// Klipper: Moonraker knows the addresses of the (first) webcam
static void findWebcam(uint16_t mport) {
  const size_t N = 16384;
  if (!reserve(N)) return;
  size_t n = 0;
  if (http_request(job.pc.ip, mport, "GET", "/server/webcams/list", "", job.secret, job.jpg, N, &n, nullptr, 0, 4000) == 200) {
    JsonDocument doc;
    if (!deserializeJson(doc, (const char*)job.jpg, n))
      for (JsonObjectConst w : doc["result"]["webcams"].as<JsonArrayConst>()) {
        if (!(w["enabled"] | true)) continue;
        addWebcamUrl(w["stream_url"] | "");
        addWebcamUrl(w["snapshot_url"] | "");
        if (job.urls) return;
      }
  }
  addUrl(job.pc.ip, 80, "/webcam/?action=stream");   // the usual place
  addUrl(job.pc.ip, 80, "/webcam/?action=snapshot");
}

static void httpCameras() {
  const char *user = "", *pass = "";
  const bool sdcp = job.brand == BRAND_ELEGOO && !uses_moonraker(job.brand, job.pc.model);
  if (job.brand == BRAND_ANYCUBIC) { setMsg("Camera of Anycubic printers: not supported yet"); return; }
  if (sdcp && elegoo_is_resin(job.pc.model)) { setMsg("This printer's camera sends H.264 video - not supported"); return; }
  if (sdcp) {
    elegoo_command(job.slot, "video 1");   // the camera has to be switched on first
    if (!pauseMs(1000)) return;
  }
  if (job.brand == BRAND_PRUSA) { user = job.pc.serial; pass = job.secret; }
  if (!job.urls) {
    if (sdcp) addUrl(job.pc.ip, 3031, "/video");
    else if (job.brand == BRAND_CREALITY) {
      addUrl(job.pc.ip, 8080, "/?action=stream");
      addUrl(job.pc.ip, 8080, "/?action=snapshot");
    } else if (job.brand == BRAND_PRUSA) addUrl(job.pc.ip, 80, "/api/v1/cameras/snap");
    else {
      uint16_t mport = moonraker_port(job.slot);
      if (!mport) { setMsg("Printer not connected yet"); return; }
      findWebcam(mport);
    }
  }
  for (uint8_t i = 0; i < job.urls && alive(); i++) {
    uint32_t before = job.frames;
    job.bad = 0;
    int st = httpCamera(job.url[i], user, pass);
    if (job.frames > before) {   // this one works: the only one from now on
      if (i) job.url[0] = job.url[i];
      job.urls = 1;
      return;
    }
    if (st < 0 && job.brand == BRAND_CREALITY) {   // K2, SparkX: only WebRTC
      setMsg("This printer's camera sends H.264 video - not supported");
      return;
    }
    if (st != 200) setMsg("No camera found on this printer");
  }
}

// ---------------------------------------------------------------------
//  Task
// ---------------------------------------------------------------------
static void runView() {
  int fails = 0;
  while (alive()) {
    uint32_t before = job.frames;
    job.retryStartup = false;
    job.bad = 0;
    if (g_demo) setMsg("Not available in test mode");
    else if (WiFi.status() != WL_CONNECTED) setMsg("No WiFi connection");
    else if (job.brand == BRAND_BAMBU) bambuCamera();
    else httpCameras();
    if (!alive()) break;
    // It never worked: say why. It worked before: connect again a few times.
    fails = job.frames > before ? 0 : fails + 1;
    if (!job.frames && job.retryStartup && fails < 3) {
      pauseMs(600 * fails);
      continue;
    }
    if (!job.frames) { report(CAM_FAILED); break; }
    if (fails >= MAX_RETRIES) { setMsg("Camera connection lost"); report(CAM_FAILED); break; }
    report(CAM_LOST);
    pauseMs(job.pictures[0].px && job.frames > before ? 200 : RETRY_MS);
  }
  for (auto& pic : job.pictures) dropPicture(pic.px);
  Serial.printf("[%s] camera closed after %lu pictures%s%s\n", job.pc.name, (unsigned long)job.frames, alive() ? ": " : "",
                alive() ? job.msg : "");
  free(job.jpg);
  job.jpg = nullptr;
  job.cap = 0;
}

static void camTask(void*) {
  uint32_t done = 0;
  for (;;) {
    ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
    LOCK();
    int slot = camSlot;
    memset(&job, 0, sizeof(job));
    job.gen = camGen;
    if (slot >= 0 && job.gen != done) {
      camWorking = true;
      job.slot = slot;
      job.pc = g_slots[slot].cfg;
      job.brand = g_slots[slot].brand;
      strlcpy(job.secret, g_slots[slot].secret, sizeof(job.secret));
    }
    UNLOCK();
    if (slot < 0 || job.gen == done) continue;
    done = job.gen;
    runView();
    LOCK();
    camWorking = false;
    UNLOCK();
  }
}

// ---------------------------------------------------------------------
//  UI side
// ---------------------------------------------------------------------
static void newView(int slot) {   // locked
  camGen = camGen + 1;
  camSlot = slot;
  if (!camKeep) free(camPx);
  camPx = nullptr;
  camKeep = false;
  camState = CAM_LOADING;
  camMsg[0] = 0;
}

void camera_start(uint8_t slot, int maxW, int maxH) {
  if (!camTaskH &&
      xTaskCreatePinnedToCoreWithCaps(camTask, "cam", 12288, nullptr, 1, &camTaskH, 0, MALLOC_CAP_SPIRAM) != pdPASS &&
      xTaskCreatePinnedToCore(camTask, "cam", 12288, nullptr, 1, &camTaskH, 0) != pdPASS)
    camTaskH = nullptr;
  vTaskPrioritySet(nullptr, 2);   // the caller is the UI task, see bambuVideo
  LOCK();
  newView(slot);
  camMaxW = maxW;
  camMaxH = maxH;
  if (!camTaskH) {
    camState = CAM_FAILED;
    strlcpy(camMsg, "Out of memory", sizeof(camMsg));
  }
  UNLOCK();
  if (camTaskH) xTaskNotifyGive(camTaskH);
}

void camera_resize(int maxW, int maxH) {
  LOCK();
  camMaxW = maxW;
  camMaxH = maxH;
  UNLOCK();
}

void camera_stop() {
  vTaskPrioritySet(nullptr, 1);
  LOCK();
  newView(-1);
  UNLOCK();
}

CamState camera_poll(uint16_t*& px, bool& keep, uint16_t*& drop, int& w, int& h, char* msg, size_t n) {
  LOCK();
  CamState st = camState;
  px = camPx;
  keep = camKeep;
  drop = camDrop;
  w = camW;
  h = camH;
  camPx = nullptr;
  strlcpy(msg, camMsg, n);
  UNLOCK();
  return st;
}

bool camera_busy() {
  LOCK();
  bool busy = camSlot >= 0 || camWorking;
  UNLOCK();
  return busy;
}

bool camera_full() { return camSlot >= 0 && camMaxW > SCREEN_W / 2; }

void camera_dropped(bool retained) {
  LOCK();
  camRetained = retained;
  camDrop = nullptr;
  UNLOCK();
}
