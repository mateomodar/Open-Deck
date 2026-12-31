#include "rtsp.h"
#include <esp_heap_caps.h>
#include <mbedtls/base64.h>
#include <mbedtls/md5.h>

#define RBUF     4096
#define IDLE_MS  5000

static void md5hex(const char* s, char out[33]) {
  unsigned char d[16];
  mbedtls_md5((const unsigned char*)s, strlen(s), d);
  for (int i = 0; i < 16; i++) snprintf(out + i * 2, 3, "%02x", d[i]);
}

// value of name="..." in a login header
static void quoted(const char* s, const char* name, char* out, size_t n) {
  out[0] = 0;
  const char* p = strcasestr(s, name);
  if (!p || !(p = strchr(p, '"'))) return;
  size_t k = 0;
  for (p++; *p && *p != '"' && k < n - 1;) out[k++] = *p++;
  out[k] = 0;
}

// ---------------------------------------------------------------------
//  Bytes
// ---------------------------------------------------------------------
bool RtspH264::fill() {
  uint32_t t0 = millis();
  for (;;) {
    if (!ok()) return false;
    if (playing && millis() - lastRest > 40) {
      vTaskDelay(1);
      lastRest = millis();
    }
    int r = c.receive(rb, RBUF);
    if (r > 0) { rp = 0; rl = r; return true; }
    else {
      if (r != MBEDTLS_ERR_SSL_WANT_READ && r != MBEDTLS_ERR_SSL_WANT_WRITE) {
        why = "TLS ended";
        return false;
      }
      if (millis() - t0 > (playing && auTs ? 3000U : IDLE_MS)) { retryable = true; why = "no data"; return false; }
      if (r == MBEDTLS_ERR_SSL_WANT_READ) c.waitReadable();
      else vTaskDelay(1);
      lastRest = millis();
    }
  }
}

bool RtspH264::rd(uint8_t* dst, size_t n) {   // dst null: skip
  while (n) {
    if (rp >= rl && !fill()) return false;
    size_t k = min(n, (size_t)(rl - rp));
    if (dst) { memcpy(dst, rb + rp, k); dst += k; }
    rp += k;
    n -= k;
  }
  return true;
}

bool RtspH264::line(char* out, size_t n) {
  size_t k = 0;
  for (;;) {
    uint8_t ch;
    if (!rd(&ch, 1)) return false;
    if (ch == '\n') { out[k] = 0; return true; }
    if (ch != '\r' && k < n - 1) out[k++] = (char)ch;
  }
}

// ---------------------------------------------------------------------
//  Requests
// ---------------------------------------------------------------------
void RtspH264::send(const char* method, const char* url, const char* extra) {
  String s = String(method) + " " + url + " RTSP/1.0\r\nCSeq: " + ++cseq + "\r\nUser-Agent: OpenDeck\r\n";
  if (auth && digest) {
    char tmp[320], ha1[33], ha2[33], resp[33];
    snprintf(tmp, sizeof(tmp), "%s:%s:%s", user_, realm, pass_);
    md5hex(tmp, ha1);
    snprintf(tmp, sizeof(tmp), "%s:%s", method, url);
    md5hex(tmp, ha2);
    snprintf(tmp, sizeof(tmp), "%s:%s:%s", ha1, nonce, ha2);
    md5hex(tmp, resp);
    s += String("Authorization: Digest username=\"") + user_ + "\", realm=\"" + realm + "\", nonce=\"" + nonce +
         "\", uri=\"" + url + "\", response=\"" + resp + "\"\r\n";
  } else if (auth) {
    char tmp[64], b[96];
    size_t o = 0;
    int k = snprintf(tmp, sizeof(tmp), "%s:%s", user_, pass_);
    mbedtls_base64_encode((unsigned char*)b, sizeof(b), &o, (const unsigned char*)tmp, k);
    b[o < sizeof(b) ? o : sizeof(b) - 1] = 0;
    s += String("Authorization: Basic ") + b + "\r\n";
  }
  if (session[0]) s += String("Session: ") + session + "\r\n";
  s += extra;
  s += "\r\n";
  c.write((const uint8_t*)s.c_str(), s.length());
}

// status line, header, body. Returns the status, 0: connection lost
int RtspH264::answer(char* body, size_t n) {
  char l[256];
  int st = 0;
  long len = 0;
  for (;;) {   // video packets may still come in between
    if (rp >= rl && !fill()) return 0;
    if (rb[rp] != '$') break;
    uint8_t h[4];
    if (!rd(h, 4) || !rd(nullptr, h[2] << 8 | h[3])) return 0;
  }
  if (!line(l, sizeof(l))) return 0;
  const char* sp = strchr(l, ' ');
  st = sp ? atoi(sp + 1) : 0;
  if (log) Serial.printf("[rtsp] %s\n", l);
  while (line(l, sizeof(l)) && l[0]) {
    if (log && strncasecmp(l, "WWW-A", 5)) Serial.printf("[rtsp]   %s\n", l);
    if (!strncasecmp(l, "Content-Length:", 15)) len = atol(l + 15);
    else if (!strncasecmp(l, "Content-Base:", 13)) {
      const char* p = l + 13;
      while (*p == ' ') p++;
      strlcpy(hdrBase, p, sizeof(hdrBase));
    } else if (!strncasecmp(l, "Session:", 8)) {
      const char* p = l + 8;
      while (*p == ' ') p++;
      strlcpy(session, p, sizeof(session));
      char* t = strcasestr(session, "timeout=");
      if (t) keepMs = constrain(atoi(t + 8), 10, 120) * 1000 / 2;
      if ((t = strchr(session, ';'))) *t = 0;
    } else if (!strncasecmp(l, "WWW-Authenticate:", 17)) {
      if (strcasestr(l, "Digest")) {
        digest = true;
        quoted(l, "nonce=", nonce, sizeof(nonce));
      }
      quoted(l, "realm=", realm, sizeof(realm));
    }
  }
  size_t k = body ? min((size_t)len, n - 1) : 0;
  if (k && !rd((uint8_t*)body, k)) return 0;
  if (body) body[k] = 0;
  if (len > (long)k && !rd(nullptr, len - k)) return 0;
  return st;
}

int RtspH264::ask(const char* method, const char* url, const char* extra, char* body, size_t n) {
  send(method, url, extra);
  int st = answer(body, n);
  if (st == 401 && !auth) {
    auth = true;
    send(method, url, extra);
    st = answer(body, n);
  }
  return st;
}

// ---------------------------------------------------------------------
//  Connect
// ---------------------------------------------------------------------
void RtspH264::param(const uint8_t* nal, size_t n) {
  if (!n || n > sizeof(sps)) return;
  if ((nal[0] & 31) == 7) { memcpy(sps, nal, n); spsLen = n; }
  if ((nal[0] & 31) == 8) { memcpy(pps, nal, n); ppsLen = n; }
}

void RtspH264::sdp(char* s) {
  bool video = false;
  ctrl[0] = 0;
  for (char* l = strtok(s, "\r\n"); l; l = strtok(nullptr, "\r\n")) {
    if (log) Serial.printf("[rtsp] | %s\n", l);
    if (!strncmp(l, "m=", 2)) video = !strncmp(l, "m=video", 7) && !ctrl[0];
    if (!video) continue;
    if (!strncmp(l, "a=control:", 10)) {
      const char* p = l + 10;
      if (strstr(p, "://")) strlcpy(ctrl, p, sizeof(ctrl));
      else {
        const char* b = hdrBase[0] ? hdrBase : uri;
        snprintf(ctrl, sizeof(ctrl), "%s%s%s", b, b[strlen(b) - 1] == '/' ? "" : "/", p);
      }
    }
    char* p = strstr(l, "sprop-parameter-sets=");
    if (p) {
      p += 21;
      while (*p && *p != ';') {
        size_t k = strcspn(p, ",;"), o = 0;
        uint8_t nal[128];
        if (!mbedtls_base64_decode(nal, sizeof(nal), &o, (const unsigned char*)p, k)) param(nal, o);
        p += k;
        if (*p == ',') p++;
      }
    }
  }
}

bool RtspH264::open(const char* ip, uint16_t port, const char* path, const char* user, const char* pass) {
  close();
  session[0] = realm[0] = nonce[0] = hdrBase[0] = 0;
  auth = digest = false;
  cseq = 0;
  strlcpy(user_, user, sizeof(user_));
  strlcpy(pass_, pass, sizeof(pass_));
  snprintf(uri, sizeof(uri), "rtsps://%s:%u%s", ip, port, path);
  retryable = false;
  rb = (uint8_t*)heap_caps_malloc(RBUF, MALLOC_CAP_SPIRAM);
  char* body = (char*)heap_caps_malloc(2048, MALLOC_CAP_SPIRAM);
  IPAddress a;
  err = "Out of memory";
  bool good = false;
  if (rb && body && a.fromString(ip)) {
    c.setInsecure();   // self-signed printer certificate
    c.setHandshakeTimeout(8);
    err = "Switch on \"LAN Only Liveview\" on the printer";
    retryable = true;
    if (c.connect(a, port, 5000)) {
      int st = ask("DESCRIBE", uri, "Accept: application/sdp\r\n", body, 2048);
      retryable = st <= 0;
      err = st == 401 ? "Camera refuses the access code" : "Camera does not answer";
      if (st == 200) {
        sdp(body);
        err = "Camera sends no video";
        if (ctrl[0] && ask("SETUP", ctrl, "Transport: RTP/AVP/TCP;unicast;interleaved=0-1\r\n", nullptr, 0) == 200 &&
            ask("PLAY", hdrBase[0] ? hdrBase : uri, "Range: npt=0.000-\r\n", nullptr, 0) == 200) {
          good = true;
          err = "";
          lastRest = lastKeep = millis();
          playing = true;
        }
      }
    }
  }
  free(body);
  if (!good) close();
  return good;
}

void RtspH264::close() {
  playing = false;
  c.stop();
  free(rb);
  rb = nullptr;
  auLen = 0;
  rp = rl = 0;
}

// ---------------------------------------------------------------------
//  RTP -> NAL units (RFC 6184: single, STAP-A, FU-A)
// ---------------------------------------------------------------------
bool RtspH264::nextKeyFrame() {
  auLen = 0;
  bool bad = false, haveSeq = false;
  uint16_t lastSeq = 0;
  size_t nalAt = 0;        // where the length of the current slice stands
  RtspNal cur = {};
  for (;;) {
    if (millis() - lastKeep > keepMs) {
      lastKeep = millis();
      send("GET_PARAMETER", hdrBase[0] ? hdrBase : uri, "");
    }
    if (rp >= rl && !fill()) return false;
    if (rb[rp] != '$') {   // answer to the keep-alive
      if (rb[rp] != 'R' || !answer(nullptr, 0)) { why = "unexpected data"; return false; }
      continue;
    }
    uint8_t h[4], r[12];
    if (!rd(h, 4)) return false;
    int n = h[2] << 8 | h[3];
    if (h[1] != 0 || n < 13) { if (!rd(nullptr, n)) return false; continue; }
    if (!rd(r, 12)) return false;
    n -= 12;
    int skip = (r[0] & 15) * 4;
    if (skip > n || !rd(nullptr, skip)) return false;
    n -= skip;
    if (r[0] & 0x10) {
      uint8_t x[4];
      if (n < 4 || !rd(x, 4)) return false;
      n -= 4;
      skip = (x[2] << 8 | x[3]) * 4;
      if (skip > n || !rd(nullptr, skip)) return false;
      n -= skip;
    }
    const bool marker = r[1] & 0x80;
    const uint16_t seq = r[2] << 8 | r[3];
    const uint32_t ts = (uint32_t)r[4] << 24 | r[5] << 16 | r[6] << 8 | r[7];
    if (haveSeq && seq != (uint16_t)(lastSeq + 1)) bad = true;
    haveSeq = true;
    lastSeq = seq;
    if (auLen && ts != auTs) auLen = 0;   // the end of that picture was missing
    if (!auLen) { auTs = ts; }

    uint8_t t;
    if (n < 1) continue;
    if (!rd(&t, 1)) return false;
    n--;
    const uint8_t type = t & 31;
    if (type == 28 && n > 0) {
      uint8_t fu;
      if (!rd(&fu, 1)) return false;
      n--;
      const uint8_t nt = fu & 31;
      if (fu & 0x80) {
        cur = {};
        cur.type = nt;
        cur.ts = ts;
        cur.size = 1;
        cur.head[0] = (t & 0xE0) | nt;
        if (nt == 5) {
          if (!auLen) { bad = false; if (!au && take) au = take(auCap); }
          nalAt = auLen;
          if (room(auLen + 5)) {
            au[auLen + 4] = cur.head[0];
            auLen += 5;
          } else auLen = 0;
        }
      }
      if (nt == 5 && auLen) {
        if (!room(auLen + n)) {   // too big: skip it
          auLen = 0;
          if (!rd(nullptr, n)) return false;
          continue;
        }
        if (!rd(au + auLen, n)) return false;
        if (cur.size == 1) memcpy(cur.head + 1, au + auLen, min(n, 3));
        auLen += n;
        const uint32_t len = auLen - nalAt - 4;
        for (int i = 0; i < 4; i++) au[nalAt + i] = len >> (24 - 8 * i);
      } else if (cur.size == 1 && n >= 3) {
        if (!rd(cur.head + 1, 3) || !rd(nullptr, n - 3)) return false;
      } else if (!rd(nullptr, n)) return false;
      cur.size += n;
      if ((fu & 0x40) && onNal) onNal(cur);
    } else if (type == 24 || type < 24) {
      bool first = true;
      while (first || (type == 24 && n > 2)) {
        int k = n + 1;
        uint8_t b0 = t;
        if (type == 24) {
          uint8_t l[2];
          if (!rd(l, 2)) return false;
          n -= 2;
          k = l[0] << 8 | l[1];
          if (k < 1 || k > n) { if (!rd(nullptr, n)) return false; break; }
          if (!rd(&b0, 1)) return false;
          n--;
        }
        const uint8_t nt = b0 & 31;
        cur = {};
        cur.type = nt; cur.ts = ts; cur.size = k; cur.head[0] = b0;
        if (nt == 5) {
          if (!auLen) { bad = false; if (!au && take) au = take(auCap); }
          if (!room(auLen + 4 + k)) {
            auLen = 0;
            if (!rd(nullptr, k - 1)) return false;
            n -= k - 1;
            first = false;
            continue;
          }
          for (int i = 0; i < 4; i++) au[auLen + i] = (uint32_t)k >> (24 - 8 * i);
          au[auLen + 4] = b0;
          if (!rd(au + auLen + 5, k - 1)) return false;
          auLen += 4 + k;
        } else if ((nt == 7 || nt == 8) && k <= (int)sizeof(sps)) {
          uint8_t p[sizeof(sps)];
          p[0] = b0;
          if (!rd(p + 1, k - 1)) return false;
          param(p, k);
        } else if (!rd(nullptr, k - 1)) return false;
        n -= k - 1;
        if (onNal) onNal(cur);
        first = false;
      }
    } else if (!rd(nullptr, n)) return false;
    if (marker && auLen) {
      if (!bad && spsLen && ppsLen) return true;
      gaps++;
      auLen = 0;
      bad = false;
    }
  }
}
