#pragma once
// RTSP over TLS (Bambu Lab X1 / H2 / P2S: port 322), video inside the same connection.
// Collects only complete key frames (IDR) of an H.264 stream; everything else is skipped.
#include <WiFiClientSecure.h>

struct RtspNal {              // for every NAL unit, also the skipped ones (measuring)
  uint8_t  type;
  uint32_t size, ts;
  uint8_t  head[4];
};

class RtspH264 {
 public:
  ~RtspH264() { close(); }
  bool (*alive)() = nullptr;                    // false: give up
  void (*onNal)(const RtspNal&) = nullptr;      // optional
  bool log = false;                             // print the answers of the server
  // Connects and starts the video. False: `err` says why.
  bool open(const char* ip, uint16_t port, const char* path, const char* user, const char* pass);
  // Waits for the next key frame: sps / pps / au are filled. False: connection lost or closed.
  bool nextKeyFrame();
  // The memory belongs to the caller: take() is asked for a place (and its size) when a key frame
  // starts; null: skip it. Bigger key frames are skipped too. No realloc() on purpose: it copies
  // with interrupts off, and then the display misses its data for a moment.
  uint8_t* (*take)(size_t& cap) = nullptr;
  uint8_t* release() { uint8_t* b = au; au = nullptr; auLen = 0; return b; }
  void close();

  const char* err = "";
  uint32_t gaps = 0;            // key frames lost because the printer left out packets
  bool retryable = false;       // transient startup failure
  const char* why = "";         // what ended the connection
  uint8_t  sps[128], pps[128];
  uint16_t spsLen = 0, ppsLen = 0;
  uint8_t* au = nullptr;       // slices of the key frame, each with its length (4 bytes, big endian) in front
  size_t   auLen = 0, auCap = 0;
  uint32_t auTs = 0;           // 90 kHz

 private:
  class VideoClient : public WiFiClientSecure {
   public:
    void waitReadable() {
      const int sock = sslclient->socket;
      if (sock < 0 || sock >= FD_SETSIZE) { vTaskDelay(1); return; }
      fd_set fds;
      FD_ZERO(&fds);
      FD_SET(sock, &fds);
      timeval tv = { 0, 25000 };
      select(sock + 1, &fds, nullptr, nullptr, &tv);
    }
    int receive(uint8_t* p, size_t n) {
      return mbedtls_ssl_read(&sslclient->ssl_ctx, p, n);
    }
  } c;
  uint32_t lastRest = 0;
  bool playing = false;
  uint8_t* rb = nullptr;
  int      rp = 0, rl = 0;
  char     uri[128], ctrl[160], session[64], realm[64], nonce[96], user_[16], pass_[40];
  bool     digest = false, auth = false;
  int      cseq = 0;
  uint32_t lastKeep = 0, keepMs = 25000;
  char     hdrBase[128];

  bool     ok() { return !alive || alive(); }
  bool     fill();
  bool     rd(uint8_t* dst, size_t n);
  bool     line(char* out, size_t n);
  void     send(const char* method, const char* url, const char* extra);
  int      answer(char* body, size_t n);
  int      ask(const char* method, const char* url, const char* extra, char* body, size_t n);
  bool     room(size_t n) const { return au && n <= auCap; }
  void     param(const uint8_t* nal, size_t n);
  void     sdp(char* s);
};
