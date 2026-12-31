// Detail page of one printer, laid out like the printer's own home screen:
// image + progress/controls on the left, light + values column in the middle,
// model, speed and fans on the right. Plus the card's "more" menu and the commands.
#include "ui.h"
#include "src/misc/lv_text_private.h"   // lv_text_encoded_next
#include "printer_art.h"

static lv_obj_t* det = nullptr;
static int8_t    detSlot = -1;
static uint32_t  detSquaresSig = 1;
static const void* detImgSrc = nullptr;

// ---------------------------------------------------------------------
//  Live camera over the image tile (camera.cpp). A tap on the picture or the corner button
//  switches to full screen and back, X closes it.
// ---------------------------------------------------------------------
// image tile (screen pixels)
#define TILE_W PX(300)
#define TILE_H PX(262)
static lv_obj_t *camBtn = nullptr, *camTile = nullptr;   // on the detail page
static lv_obj_t *camBox = nullptr, *camImg = nullptr, *camMsgLbl = nullptr, *camSpin = nullptr, *camTag = nullptr,
                *camFullBtn = nullptr;
// print info in full screen, bottom left: the same values as on the printer's card
static lv_obj_t *ciBox = nullptr, *ciName, *ciState, *ciPct, *ciRemain, *ciBar, *ciWhen, *ciIco[2], *ciVal[3], *ciDot;
static lv_timer_t* camTimer = nullptr;
static lv_image_dsc_t camDsc;
static CamState camShown;
static uint32_t lastPicture, lastAge, infoAt;
static bool camFull = false;
static bool camKeep = false;   // the picture belongs to the camera (video)

static void camClose() {
  if (!camBox) return;
  lv_timer_delete(camTimer);
  camTimer = nullptr;
  lv_obj_delete(camBox);   // before camera_stop: from then on the picture may be gone
  camera_stop();
  ciBox = nullptr;
  camBox = camImg = camMsgLbl = camSpin = camTag = camFullBtn = nullptr;
  if (!camKeep) free((void*)camDsc.data);
  memset(&camDsc, 0, sizeof(camDsc));
}

// Pictures come in the size of the view. Right after switching the view (or when memory is
// short) the picture still has another size: stretch it until the next one arrives.
static void camFit() {
  if (!camImg || !camDsc.header.w) return;
  int kw = (camFull ? SCREEN_W : TILE_W) * LV_SCALE_NONE / camDsc.header.w;
  int kh = (camFull ? SCREEN_H : TILE_H) * LV_SCALE_NONE / camDsc.header.h;
  lv_image_set_scale(camImg, min(kw, kh));
}

static void show(lv_obj_t* o, bool on) {
  if (on) lv_obj_remove_flag(o, LV_OBJ_FLAG_HIDDEN);
  else lv_obj_add_flag(o, LV_OBJ_FLAG_HIDDEN);
}

static lv_obj_t* camInfoRow(int gap) {
  lv_obj_t* r = ui_box(ciBox, 0, 0, LV_PCT(100), LV_SIZE_CONTENT);
  lv_obj_remove_flag(r, LV_OBJ_FLAG_CLICKABLE);
  lv_obj_set_flex_flow(r, LV_FLEX_FLOW_ROW);
  lv_obj_set_flex_align(r, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
  lv_obj_set_style_pad_column(r, gap, 0);
  return r;
}

static void camInfoBuild() {
  const lv_color_t white = lv_color_white(), grey = lv_color_hex(0xB8B8B8);   // on the picture: not from the look
  ciBox = ui_box(camBox, 0, 0, PX(252), LV_SIZE_CONTENT);
  lv_obj_remove_flag(ciBox, LV_OBJ_FLAG_CLICKABLE);   // a tap there also leaves full screen
  lv_obj_align(ciBox, LV_ALIGN_BOTTOM_LEFT, PX(10), PX(-10));
  lv_obj_set_style_bg_color(ciBox, lv_color_black(), 0);
  lv_obj_set_style_bg_opa(ciBox, LV_OPA_70, 0);
  lv_obj_set_style_radius(ciBox, PX(12), 0);
  lv_obj_set_style_pad_hor(ciBox, PX(14), 0);
  lv_obj_set_style_pad_ver(ciBox, PX(10), 0);
  lv_obj_set_flex_flow(ciBox, LV_FLEX_FLOW_COLUMN);
  lv_obj_set_style_pad_row(ciBox, PX(6), 0);

  lv_obj_t* r = camInfoRow(PX(8));
  ciName = ui_label(r, S16, white, "");
  lv_label_set_long_mode(ciName, LV_LABEL_LONG_DOT);
  lv_obj_set_height(ciName, lv_font_get_line_height(S16));
  lv_obj_set_flex_grow(ciName, 1);
  ciState = ui_label(r, S12, white, "");

  r = camInfoRow(PX(10));
  ciPct = ui_label(r, B20, white, "");
  ciRemain = ui_label(r, F14, white, "");
  ciBar = lv_bar_create(ciBox);
  lv_obj_remove_flag(ciBar, LV_OBJ_FLAG_CLICKABLE);
  lv_obj_set_size(ciBar, LV_PCT(100), PX(5));
  lv_obj_set_style_bg_color(ciBar, lv_color_hex(0x505050), 0);
  lv_obj_set_style_bg_opa(ciBar, LV_OPA_COVER, 0);
  ciWhen = ui_label(ciBox, F14, grey, "");

  r = camInfoRow(PX(6));
  for (int i = 0; i < 3; i++) {
    if (i < 2) ciIco[i] = lv_image_create(r);
    else {
      ciDot = ui_box(r, 0, 0, PX(14), PX(14));
      lv_obj_set_style_radius(ciDot, LV_RADIUS_CIRCLE, 0);
      lv_obj_set_style_bg_opa(ciDot, LV_OPA_COVER, 0);
      lv_obj_set_style_border_width(ciDot, 1, 0);
      lv_obj_set_style_border_color(ciDot, grey, 0);
    }
    ciVal[i] = ui_label(r, F14, white, "");
    if (i < 2) lv_obj_set_style_pad_right(ciVal[i], PX(8), 0);
  }
  show(ciBox, false);
}

static void camInfoUpdate() {
  if (!ciBox || !camFull) return;
  const uint8_t s = detSlot;
  const PrinterState& st = g_snap[s];
  const JobState j = ui_job(s);
  const bool on = ui_online(s), resin = ui_resin(s);
  const bool job = on && jobActive(j);   // also paused
  char b[48];
  ui_set_text(ciName, g_snapCfg[s].name);
  ui_set_text(ciState, ui_state_text(s));
  lv_obj_set_style_text_color(ciState, j == ST_IDLE ? lv_color_white() : ui_state_color(s), 0);
  show(lv_obj_get_parent(ciPct), job);
  show(ciBar, job);
  if (job) {
    snprintf(b, sizeof(b), "%d%%", st.percent);
    ui_set_text(ciPct, b);
    if (st.remainingMin >= 0) {
      ui_fmt_duration(st.remainingMin, b, sizeof(b));
      strlcat(b, " remaining", sizeof(b));
    } else b[0] = 0;
    ui_set_text(ciRemain, b);
    if (lv_bar_get_value(ciBar) != st.percent) lv_bar_set_value(ciBar, st.percent, LV_ANIM_OFF);
    lv_obj_set_style_bg_color(ciBar, j == ST_PAUSE ? C_YELLOW : C_RUN, LV_PART_INDICATOR);
  }
  ui_fmt_when(s, b, sizeof(b));
  ui_set_text(ciWhen, b);
  show(ciWhen, b[0] != 0);

  const lv_image_dsc_t* a = icon_art(resin ? ART_UV : ART_NOZZLE, PX(22), C_DIM);
  if (lv_image_get_src(ciIco[0]) != a) lv_image_set_src(ciIco[0], a);
  a = icon_art(ART_BED, PX(22), C_DIM);
  if (lv_image_get_src(ciIco[1]) != a) lv_image_set_src(ciIco[1], a);
  ui_fmt_temp(on ? (resin ? st.uvLed : st.nozzle) : NAN, b, sizeof(b));
  ui_set_text(ciVal[0], b);
  ui_fmt_temp(on ? (resin ? st.vat : st.bed) : NAN, b, sizeof(b));
  ui_set_text(ciVal[1], b);
  uint32_t color = 0;
  bool ok = false;
  if (resin) {
    if (job && st.layer >= 0 && st.totalLayers > 0) snprintf(b, sizeof(b), "Layer %d/%d", st.layer, st.totalLayers);
    else b[0] = 0;
  } else {
    ui_tray_text(st, b, sizeof(b), color, ok);
    if (!on || !ok) { ok = false; b[0] = 0; }
  }
  ui_set_text(ciVal[2], b);
  show(ciDot, ok);
  if (ok) lv_obj_set_style_bg_color(ciDot, lv_color_hex(color), 0);
}

static void camSetFull(bool full) {
  camFull = full;
  // Let LVGL's active-screen cover check skip the entire page behind the
  // opaque camera, instead of drawing both the page and the top layer.
  lv_obj_set_parent(camBox, full ? lv_screen_active() : camTile);
  if (full) lv_obj_move_foreground(camBox);
  const int w = full ? SCREEN_W : TILE_W, h = full ? SCREEN_H : TILE_H;
  lv_obj_set_size(camBox, w, h);
  lv_obj_set_style_radius(camBox, full ? 0 : PX(12), 0);
  lv_label_set_text(lv_obj_get_child(camFullBtn, 0), full ? ICO_FULL_EXIT : ICO_FULLSCREEN);
  camera_resize(w, h);
  camFit();
  show(ciBox, full);
  camInfoUpdate();
}
static void camToggleCb(lv_event_t*) { camSetFull(!camFull); }

static void camPoll(lv_timer_t*) {
  if (saver_active() || !board_backlight_on()) { camClose(); return; }   // nobody is watching
  uint16_t *px, *drop;
  bool keep;
  int w, h;
  char msg[64];
  CamState st = camera_poll(px, keep, drop, w, h, msg, sizeof(msg));
  if (drop) {
    // Keep the visible picture until its replacement arrives or the view closes.
    bool retained = camKeep && camImg && camDsc.data == (const uint8_t*)drop;
    if (retained) camKeep = false;
    camera_dropped(retained);
  }
  if (px) {
    void* old = camKeep ? nullptr : (void*)camDsc.data;
    const bool unchanged = camImg && camDsc.data == (const uint8_t*)px &&
        camDsc.header.w == w && camDsc.header.h == h;
    camKeep = keep;
    camDsc.header.magic = LV_IMAGE_HEADER_MAGIC;
    camDsc.header.cf = LV_COLOR_FORMAT_RGB565;
    camDsc.header.w = w;
    camDsc.header.h = h;
    camDsc.header.stride = w * 2;
    camDsc.data_size = w * h * 2;
    camDsc.data = (const uint8_t*)px;
    if (!camImg) {
      camImg = lv_image_create(camBox);
      lv_image_set_antialias(camImg, true);
      lv_obj_center(camImg);
      lv_obj_move_background(camImg);
    }
    if (unchanged) lv_obj_invalidate(camImg);
    else {
      lv_image_set_src(camImg, &camDsc);
      camFit();
    }
    free(old);
  }
  if (px) {
    lastPicture = millis();
    if (camFull && lastPicture - infoAt > 500) { infoAt = lastPicture; camInfoUpdate(); }
  }
  const uint32_t age = (millis() - lastPicture) / 1000;
  if (camImg && (st == CAM_LOST || st == CAM_FAILED || (st == CAM_LIVE && age >= 2))) {
    if (st != camShown || age != lastAge) {
      char tag[48];
      const char* state = st == CAM_FAILED ? "Offline" : st == CAM_LOST ? "Reconnecting" : "Waiting";
      snprintf(tag, sizeof(tag), "%s  %lus ago", state, (unsigned long)age);
      ui_set_text(camTag, tag);
      lv_obj_set_style_bg_color(camTag, lv_color_hex(0x505050), 0);
      lv_obj_remove_flag(camTag, LV_OBJ_FLAG_HIDDEN);
      lv_obj_add_flag(camSpin, LV_OBJ_FLAG_HIDDEN);
      lv_obj_add_flag(camMsgLbl, LV_OBJ_FLAG_HIDDEN);
    }
    camShown = st;
    lastAge = age;
    return;
  }
  if (st == camShown && !lastAge) return;
  lastAge = 0;
  camShown = st;
  if (st == CAM_LIVE || st == CAM_LOST) {
    lv_label_set_text(camTag, st == CAM_LIVE ? "LIVE" : "Reconnecting...");
    lv_obj_set_style_bg_color(camTag, st == CAM_LIVE ? C_RED : lv_color_hex(0x505050), 0);
    lv_obj_remove_flag(camTag, LV_OBJ_FLAG_HIDDEN);
    lv_obj_add_flag(camSpin, LV_OBJ_FLAG_HIDDEN);
    lv_obj_add_flag(camMsgLbl, LV_OBJ_FLAG_HIDDEN);
  } else if (st == CAM_FAILED) {
    lv_label_set_text_fmt(camMsgLbl, ICO_CAMERA "  %s", msg);
    lv_obj_remove_flag(camMsgLbl, LV_OBJ_FLAG_HIDDEN);
    lv_obj_add_flag(camSpin, LV_OBJ_FLAG_HIDDEN);
    lv_obj_add_flag(camTag, LV_OBJ_FLAG_HIDDEN);
    if (camImg) lv_obj_add_flag(camImg, LV_OBJ_FLAG_HIDDEN);
  }
}

static lv_obj_t* camButton(const char* icon, lv_align_t align, int x, int y, lv_event_cb_t cb) {
  lv_obj_t* b = ui_icon_button(camBox, icon, I28, C_TEXT);
  lv_obj_set_size(b, PX(44), PX(44));
  lv_obj_align(b, align, x, y);
  lv_obj_set_style_bg_color(b, C_STRIP, 0);
  lv_obj_set_style_bg_opa(b, LV_OPA_80, 0);
  lv_obj_set_style_radius(b, LV_RADIUS_CIRCLE, 0);
  lv_obj_add_event_cb(b, cb, LV_EVENT_CLICKED, nullptr);
  return b;
}

static void camOpen(lv_event_t*) {
  if (detSlot < 0 || camBox) return;
  camFull = false;
  camShown = CAM_LOADING;
  lastAge = lastPicture = 0;
  camBox = ui_box(camTile, 0, 0, TILE_W, TILE_H);
  lv_obj_add_flag(camBox, LV_OBJ_FLAG_CLICKABLE);
  lv_obj_add_event_cb(camBox, camToggleCb, LV_EVENT_CLICKED, nullptr);
  lv_obj_set_style_bg_color(camBox, lv_color_black(), 0);
  lv_obj_set_style_bg_opa(camBox, LV_OPA_COVER, 0);
  lv_obj_set_style_radius(camBox, PX(12), 0);
  lv_obj_set_style_clip_corner(camBox, false, 0);
  camSpin = lv_spinner_create(camBox);
  lv_obj_set_size(camSpin, PX(40), PX(40));
  lv_obj_align(camSpin, LV_ALIGN_CENTER, 0, PX(-14));
  lv_obj_remove_flag(camSpin, LV_OBJ_FLAG_CLICKABLE);
  lv_obj_set_style_arc_width(camSpin, PX(4), 0);
  lv_obj_set_style_arc_width(camSpin, PX(4), LV_PART_INDICATOR);
  lv_obj_set_style_arc_color(camSpin, C_PANEL2, 0);
  lv_obj_set_style_arc_color(camSpin, C_GREEN, LV_PART_INDICATOR);
  camMsgLbl = ui_label(camBox, F14, C_DIM, "Loading camera...");
  lv_obj_set_width(camMsgLbl, TILE_W - PX(40));
  lv_label_set_long_mode(camMsgLbl, LV_LABEL_LONG_WRAP);
  lv_obj_set_style_text_align(camMsgLbl, LV_TEXT_ALIGN_CENTER, 0);
  lv_obj_align(camMsgLbl, LV_ALIGN_CENTER, 0, PX(30));
  camTag = ui_label(camBox, S12, lv_color_white(), "");
  lv_obj_set_style_bg_opa(camTag, LV_OPA_COVER, 0);
  lv_obj_set_style_radius(camTag, PX(6), 0);
  lv_obj_set_style_pad_hor(camTag, PX(8), 0);
  lv_obj_set_style_pad_ver(camTag, PX(3), 0);
  lv_obj_align(camTag, LV_ALIGN_TOP_LEFT, PX(12), PX(14));
  lv_obj_add_flag(camTag, LV_OBJ_FLAG_HIDDEN);
  camButton(ICO_CLOSE, LV_ALIGN_TOP_RIGHT, PX(-6), PX(6), [](lv_event_t*) { camClose(); });
  camFullBtn = camButton(ICO_FULLSCREEN, LV_ALIGN_BOTTOM_RIGHT, PX(-6), PX(-6), camToggleCb);
  camInfoBuild();
  camera_start(detSlot, TILE_W, TILE_H);
  camTimer = lv_timer_create(camPoll, 12, nullptr);
}

static lv_obj_t *dImg, *dPh, *dJob, *dPct, *dLayer, *dRemain, *dBar, *dFinish;
static lv_obj_t *bPause, *bPauseIco, *bPauseLbl, *bStop, *bLightIco, *bLight;
static lv_obj_t *vWifi, *vNoz, *vBed, *vCham, *vSquares, *vSqBox;
static lv_obj_t *rBrand, *rModel, *rState, *spBtn[4], *fanV[3], *rMsg;

// ---------------------------------------------------------------------
//  Commands (MQTT "request" topic of the printer)
// ---------------------------------------------------------------------
static void sendPrint(uint8_t s, const char* cmd, const char* param) {
  char j[200];
  snprintf(j, sizeof(j), "{\"print\":{\"sequence_id\":\"0\",\"command\":\"%s\",\"param\":\"%s\"}}", cmd, param);
  net_command(s, j);
}
// Creality: {"method":"set","params":{"<key>":<value>}}
static void sendCreality(uint8_t s, const char* key, int value) {
  char j[96];
  snprintf(j, sizeof(j), "{\"method\":\"set\",\"params\":{\"%s\":%d}}", key, value);
  net_command(s, j);
}

static bool moonraker(uint8_t s) { return uses_moonraker(printer_brand(s), g_snapCfg[s].model); }
static bool sdcp(uint8_t s) { return printer_brand(s) == BRAND_ELEGOO && !moonraker(s); }
static bool anycubic(uint8_t s) { return printer_brand(s) == BRAND_ANYCUBIC; }

void cmd_pause_resume(uint8_t s) {
  bool paused = ui_job(s) == ST_PAUSE;
  if (anycubic(s)) anycubic_command(s, paused ? "resume" : "pause");
  else if (printer_brand(s) == BRAND_PRUSA) prusa_command(s, paused ? "resume" : "pause");
  else if (moonraker(s)) moonraker_command(s, paused ? "resume" : "pause");
  else if (sdcp(s)) elegoo_command(s, paused ? "resume" : "pause");
  else if (printer_brand(s) == BRAND_CREALITY) sendCreality(s, "pause", paused ? 0 : 1);
  else sendPrint(s, paused ? "resume" : "pause", "");
  ui_toast(paused ? "Resume sent" : "Pause sent");
}

static void stopConfirmed(void* u) {
  uint8_t s = (uint8_t)(intptr_t)u;
  if (anycubic(s)) anycubic_command(s, "stop");
  else if (printer_brand(s) == BRAND_PRUSA) prusa_command(s, "stop");
  else if (moonraker(s)) moonraker_command(s, "stop");
  else if (sdcp(s)) elegoo_command(s, "stop");
  else if (printer_brand(s) == BRAND_CREALITY) sendCreality(s, "stop", 1);
  else sendPrint(s, "stop", "");
  ui_toast("Stop sent");
}

void cmd_stop(uint8_t s) {
  char t[96];
  snprintf(t, sizeof(t), "The print on %s will be cancelled. This cannot be undone.", g_snapCfg[s].name);
  ui_confirm("Stop print?", t, "Stop", C_RED, stopConfirmed, (void*)(intptr_t)s);
}

void cmd_light(uint8_t s) {
  bool on = g_snap[s].light != 1;
  if (printer_brand(s) == BRAND_CREALITY) {
    sendCreality(s, "lightSw", on ? 1 : 0);
    ui_toast(on ? "Light on" : "Light off");
    return;
  }
  if (moonraker(s)) {
    moonraker_command(s, on ? "light 1" : "light 0");
    ui_toast(on ? "Light on" : "Light off");
    return;
  }
  if (sdcp(s) || anycubic(s)) {
    if (anycubic(s)) anycubic_command(s, on ? "light 1" : "light 0");
    else elegoo_command(s, on ? "light 1" : "light 0");
    ui_toast(on ? "Light on" : "Light off");
    return;
  }
  char j[240];
  snprintf(j, sizeof(j),
           "{\"system\":{\"sequence_id\":\"0\",\"command\":\"ledctrl\",\"led_node\":\"chamber_light\",\"led_mode\":\"%s\","
           "\"led_on_time\":500,\"led_off_time\":500,\"loop_times\":0,\"interval_time\":0}}",
           on ? "on" : "off");
  net_command(s, j);
  ui_toast(on ? "Light on" : "Light off");
}

void cmd_speed(uint8_t s, int level) {
  static const int PCT[4] = { 50, 100, 124, 166 };   // same steps as Bambu
  if (printer_brand(s) == BRAND_CREALITY) {
    sendCreality(s, "setFeedratePct", PCT[constrain(level, 1, 4) - 1]);
    ui_toast("Speed changed");
    return;
  }
  if (anycubic(s)) {   // three modes: 1 silent, 2 standard, 3 sport
    char c[16];
    snprintf(c, sizeof(c), "speed %d", constrain(level, 1, 3));
    anycubic_command(s, c);
    ui_toast("Speed changed");
    return;
  }
  if (moonraker(s) || sdcp(s)) {   // Klipper: M220 S<percent>; Elegoo: PrintSpeedPct
    char c[16];
    static const int EL_PCT[4] = { 50, 100, 130, 160 };   // the Centauri Carbon's own modes
    snprintf(c, sizeof(c), "speed %d", (sdcp(s) ? EL_PCT : PCT)[constrain(level, 1, 4) - 1]);
    if (moonraker(s)) moonraker_command(s, c);
    else elegoo_command(s, c);
    ui_toast("Speed changed");
    return;
  }
  char p[4];
  snprintf(p, sizeof(p), "%d", level);
  sendPrint(s, "print_speed", p);
  ui_toast("Speed changed");
}

// ---------------------------------------------------------------------
//  Build
// ---------------------------------------------------------------------
static void pauseCb(lv_event_t*) { if (detSlot >= 0) cmd_pause_resume(detSlot); }
static void stopCb(lv_event_t*) { if (detSlot >= 0) cmd_stop(detSlot); }
static void lightCb(lv_event_t*) { if (detSlot >= 0) cmd_light(detSlot); }
static void speedCb(lv_event_t* e) {
  if (detSlot >= 0) cmd_speed(detSlot, (int)(intptr_t)lv_event_get_user_data(e));
}

// Icon + text side by side in the middle of a button. The icon glyph does not sit in the
// middle of its line box: it is moved so its middle is at the middle of the capital letters.
static void nudgeIcon(lv_obj_t* ico, const lv_font_t* fi, const char* icon, const lv_font_t* ft) {
  uint32_t i = 0;
  uint32_t cp = lv_text_encoded_next(icon, &i);
  auto mid = [](const lv_font_t* f, uint32_t c) -> int {   // middle of the glyph, from the middle of the line box
    lv_font_glyph_dsc_t g;
    if (!lv_font_get_glyph_dsc(f, &g, c, 0)) return 0;
    return (int)((f->line_height - f->base_line) - g.ofs_y - g.box_h / 2 - f->line_height / 2);
  };
  lv_obj_set_style_translate_y(ico, mid(ft, 'H') - mid(fi, cp), 0);
}
static lv_obj_t* iconText(lv_obj_t* btn, const char* icon, lv_color_t icoCol, const char* text, lv_obj_t** icoOut,
                          lv_obj_t** textOut) {
  lv_obj_t* row = ui_box(btn, 0, 0, LV_SIZE_CONTENT, LV_SIZE_CONTENT);
  lv_obj_remove_flag(row, LV_OBJ_FLAG_CLICKABLE);
  lv_obj_set_flex_flow(row, LV_FLEX_FLOW_ROW);
  lv_obj_set_flex_align(row, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
  lv_obj_set_style_pad_column(row, PX(8), 0);
  lv_obj_t* ico = ui_label(row, I20, icoCol, icon);
  nudgeIcon(ico, I20, icon, S16);
  lv_obj_t* l = ui_label(row, S16, C_TEXT, text);
  lv_obj_center(row);
  if (icoOut) *icoOut = ico;
  if (textOut) *textOut = l;
  return row;
}

static lv_obj_t* flatButton(lv_obj_t* parent, int x, int y, int w, int h) {
  lv_obj_t* b = lv_button_create(parent);
  lv_obj_remove_style_all(b);
  lv_obj_set_pos(b, x, y);
  lv_obj_set_size(b, w, h);
  lv_obj_set_style_radius(b, PX(8), 0);
  lv_obj_set_style_bg_color(b, C_PRESSED, 0);
  lv_obj_set_style_bg_opa(b, LV_OPA_TRANSP, 0);
  lv_obj_set_style_bg_opa(b, LV_OPA_COVER, LV_STATE_PRESSED);
  return b;
}

static lv_obj_t* valueBlock(lv_obj_t* parent, int y, const char* icon, const lv_image_dsc_t* img = nullptr) {
  lv_obj_t* i;
  if (img) { i = lv_image_create(parent); lv_image_set_src(i, img); }
  else i = ui_label(parent, I28, C_DIM, icon);
  lv_obj_align(i, LV_ALIGN_TOP_MID, 0, y);
  lv_obj_t* v = ui_label(parent, B20, C_TEXT, "");
  lv_obj_align(v, LV_ALIGN_TOP_MID, 0, y + PX(32));
  return v;
}

void detail_open(uint8_t s) {
  detail_close();
  detSlot = s;
  detSquaresSig = 1;
  detImgSrc = (const void*)1;   // force the first image update
  det = ui_box(lv_screen_active(), CONTENT_X, CONTENT_Y, CONTENT_W, CONTENT_H);
  lv_obj_add_flag(det, LV_OBJ_FLAG_CLICKABLE);
  lv_obj_set_style_bg_color(det, C_BG, 0);
  lv_obj_set_style_bg_opa(det, LV_OPA_COVER, 0);
  ui_set_title(g_snapCfg[s].name, true);

  // ---- left: image tile ----
  lv_obj_t* tile = ui_box(det, PX(12), PX(4), TILE_W, TILE_H);
  camTile = tile;
  lv_obj_set_style_bg_color(tile, C_PANEL2, 0);
  lv_obj_set_style_bg_opa(tile, LV_OPA_COVER, 0);
  lv_obj_set_style_radius(tile, PX(12), 0);
  dPh = ui_label(tile, I48, C_FAINT, ICO_PRINT);
  lv_obj_align(dPh, LV_ALIGN_TOP_MID, 0, PX(90));
  dImg = lv_image_create(tile);
  lv_image_set_inner_align(dImg, LV_IMAGE_ALIGN_CENTER);
  lv_obj_set_size(dImg, THUMB_L, THUMB_L);
  lv_obj_align(dImg, LV_ALIGN_TOP_MID, 0, PX(10));
  lv_obj_add_flag(dImg, LV_OBJ_FLAG_HIDDEN);
  lv_obj_t* strip = ui_box(tile, 0, PX(228), TILE_W, PX(34));
  lv_obj_set_style_bg_color(strip, C_STRIP, 0);
  lv_obj_set_style_bg_opa(strip, LV_OPA_COVER, 0);
  lv_obj_set_style_radius(strip, PX(12), 0);
  lv_obj_t* sq = ui_box(tile, 0, PX(228), TILE_W, PX(12));
  lv_obj_set_style_bg_color(sq, C_STRIP, 0);
  lv_obj_set_style_bg_opa(sq, LV_OPA_COVER, 0);
  dJob = ui_label(tile, S14, C_TEXT, "");
  lv_obj_set_pos(dJob, PX(12), PX(236));
  lv_obj_set_size(dJob, PX(276), lv_font_get_line_height(S14));   // one line, long names end in "..."
  lv_label_set_long_mode(dJob, LV_LABEL_LONG_DOT);
  lv_obj_t* back = ui_icon_button(tile, ICO_ARROW_BACK, I28, C_TEXT);
  lv_obj_set_pos(back, PX(8), PX(8));
  lv_obj_set_size(back, PX(48), PX(48));
  lv_obj_set_style_bg_color(back, C_STRIP, 0);
  lv_obj_set_style_bg_opa(back, LV_OPA_80, 0);
  lv_obj_set_style_radius(back, PX(24), 0);
  lv_obj_add_event_cb(back, [](lv_event_t*) { detail_close(); }, LV_EVENT_CLICKED, nullptr);
  camBtn = ui_icon_button(tile, ICO_CAMERA, I28, C_TEXT);
  lv_obj_set_pos(camBtn, TILE_W - PX(56), PX(8));
  lv_obj_set_size(camBtn, PX(48), PX(48));
  lv_obj_set_style_bg_color(camBtn, C_STRIP, 0);
  lv_obj_set_style_bg_opa(camBtn, LV_OPA_80, 0);
  lv_obj_set_style_radius(camBtn, LV_RADIUS_CIRCLE, 0);
  lv_obj_add_event_cb(camBtn, camOpen, LV_EVENT_CLICKED, nullptr);

  // ---- left: progress + controls ----
  lv_obj_t* pp = ui_panel(det, PX(12), PX(276), PX(300), PX(148));
  dPct = ui_label(pp, B24, C_TEXT, "");
  lv_obj_set_pos(dPct, PX(16), PX(12));
  dLayer = ui_label(pp, S14, C_DIM, "");
  lv_obj_align(dLayer, LV_ALIGN_TOP_MID, 0, PX(18));
  dRemain = ui_label(pp, S14, C_TEXT, "");
  lv_obj_align(dRemain, LV_ALIGN_TOP_RIGHT, PX(-16), PX(18));
  dBar = lv_bar_create(pp);
  lv_obj_set_pos(dBar, PX(16), PX(52));
  lv_obj_set_size(dBar, PX(268), PX(10));
  lv_bar_set_range(dBar, 0, 100);
  lv_obj_set_style_radius(dBar, PX(5), 0);
  lv_obj_set_style_radius(dBar, PX(5), LV_PART_INDICATOR);
  lv_obj_set_style_bg_opa(dBar, LV_OPA_COVER, 0);
  lv_obj_set_style_anim_duration(dBar, 0, 0);
  dFinish = ui_label(pp, F12, C_DIM, "");
  lv_obj_set_pos(dFinish, PX(16), PX(70));
  bPause = flatButton(pp, PX(8), PX(96), PX(138), PX(44));
  iconText(bPause, ICO_PAUSE, C_TEXT, "Pause", &bPauseIco, &bPauseLbl);
  lv_obj_add_event_cb(bPause, pauseCb, LV_EVENT_CLICKED, nullptr);
  lv_obj_t* div = ui_box(pp, PX(150), PX(106), PX(1), PX(24));
  lv_obj_set_style_bg_color(div, C_BORDER, 0);
  lv_obj_set_style_bg_opa(div, LV_OPA_COVER, 0);
  bStop = flatButton(pp, PX(154), PX(96), PX(138), PX(44));
  iconText(bStop, ICO_STOP, C_ORANGE, "Stop", nullptr, nullptr);
  lv_obj_add_event_cb(bStop, stopCb, LV_EVENT_CLICKED, nullptr);

  // ---- middle: light + values ----
  bLight = lv_button_create(det);
  lv_obj_remove_style_all(bLight);
  lv_obj_set_pos(bLight, PX(324), PX(4));
  lv_obj_set_size(bLight, PX(100), PX(70));
  lv_obj_set_style_radius(bLight, PX(12), 0);
  lv_obj_set_style_bg_color(bLight, C_PANEL2, 0);
  lv_obj_set_style_bg_opa(bLight, LV_OPA_COVER, 0);
  lv_obj_set_style_bg_color(bLight, C_PRESSED, LV_STATE_PRESSED);
  bLightIco = ui_label(bLight, I32, C_TEXT, ICO_LIGHT_OFF);
  lv_obj_center(bLightIco);
  lv_obj_add_event_cb(bLight, lightCb, LV_EVENT_CLICKED, nullptr);

  lv_obj_t* vp = ui_panel(det, PX(324), PX(84), PX(100), PX(340));
  if (ui_resin(s)) {   // resin printer: UV LED, vat (resin tank), box
    vNoz = valueBlock(vp, PX(14), nullptr, icon_art(ART_UV, PX(28), C_DIM));
    vBed = valueBlock(vp, PX(92), ICO_WATER);
  } else {
    vNoz = valueBlock(vp, PX(14), nullptr, icon_art(ART_NOZZLE, PX(28), C_DIM));
    vBed = valueBlock(vp, PX(92), nullptr, icon_art(ART_BED, PX(28), C_DIM));
  }
  vCham = valueBlock(vp, PX(170), ICO_THERMO);
  // filament colors, 3 per row; tap -> Filament page of this printer
  vSqBox = ui_box(vp, PX(6), PX(236), 3 * PX(22) + 2 * PX(5) + 2 * PX(6), PX(96));   // 3 squares + padding
  lv_obj_add_flag(vSqBox, LV_OBJ_FLAG_CLICKABLE);
  lv_obj_set_style_radius(vSqBox, PX(8), 0);
  lv_obj_set_style_pad_all(vSqBox, PX(6), 0);
  lv_obj_set_style_bg_color(vSqBox, C_PRESSED, 0);
  lv_obj_set_style_bg_opa(vSqBox, LV_OPA_COVER, LV_STATE_PRESSED);
  lv_obj_add_event_cb(vSqBox, [](lv_event_t*) { if (detSlot >= 0) ui_show_filament(detSlot); }, LV_EVENT_CLICKED, nullptr);
  vSquares = nullptr;

  // ---- right: model, speed, fans, messages ----
  lv_obj_t* rp = ui_panel(det, PX(436), PX(4), CONTENT_W - PX(436 + 12), PX(420));
  vWifi = ui_label(rp, I28, C_TEXT, ICO_WIFI);   // printer WiFi: top right corner
  lv_obj_align(vWifi, LV_ALIGN_TOP_RIGHT, PX(-16), PX(16));
  int rw = CONTENT_W - PX(436 + 12);
  rBrand = ui_label(rp, S16, C_GREEN, "");
  lv_obj_set_pos(rBrand, PX(18), PX(16));
  rModel = ui_label(rp, B28, C_TEXT, "");
  lv_obj_set_pos(rModel, PX(18), PX(38));
  lv_obj_set_width(rModel, rw - PX(40));
  lv_label_set_long_mode(rModel, LV_LABEL_LONG_DOT);
  rState = ui_label(rp, S14, C_DIM, "");
  lv_obj_set_pos(rState, PX(18), PX(76));

  lv_obj_t* l = ui_label(rp, F12, C_DIM, "SPEED");
  lv_obj_set_pos(l, PX(18), PX(110));
  static const char* const sp[4] = { "Silent", "Standard", "Sport", "Ludicrous" };
  int bw = (rw - PX(36) - PX(8)) / 2;
  for (int i = 0; i < 4; i++) {
    lv_obj_t* b = lv_button_create(rp);
    lv_obj_remove_style_all(b);
    lv_obj_set_pos(b, PX(18) + (i % 2) * (bw + PX(8)), PX(130 + (i / 2) * 44));
    lv_obj_set_size(b, bw, PX(38));
    lv_obj_set_style_radius(b, PX(8), 0);
    lv_obj_set_style_bg_color(b, C_PANEL2, 0);
    lv_obj_set_style_bg_opa(b, LV_OPA_COVER, 0);
    lv_obj_set_style_bg_color(b, C_PRESSED, LV_STATE_PRESSED);
    lv_obj_t* t = ui_label(b, S14, C_TEXT, sp[i]);
    lv_obj_center(t);
    lv_obj_add_event_cb(b, speedCb, LV_EVENT_CLICKED, (void*)(intptr_t)(i + 1));
    spBtn[i] = b;
  }

  l = ui_label(rp, F12, C_DIM, "FANS");
  lv_obj_set_pos(l, PX(18), PX(228));
  static const char* const fans[3] = { "Part cooling", "Auxiliary", "Chamber" };
  for (int i = 0; i < 3; i++) {
    lv_obj_t* fi = ui_label(rp, I20, C_DIM, ICO_FAN);
    lv_obj_set_pos(fi, PX(18), PX(252 + i * 30));
    lv_obj_t* fl = ui_label(rp, F14, C_TEXT, fans[i]);
    lv_obj_set_pos(fl, PX(46), PX(253 + i * 30));
    fanV[i] = ui_label(rp, S14, C_TEXT, "");
    lv_obj_align(fanV[i], LV_ALIGN_TOP_RIGHT, PX(-18), PX(253 + i * 30));
  }

  rMsg = ui_label(rp, F12, C_DIM, "");
  lv_obj_set_pos(rMsg, PX(18), PX(350));
  lv_obj_set_width(rMsg, rw - PX(36));
  lv_label_set_long_mode(rMsg, LV_LABEL_LONG_WRAP);

  detail_update(s);
  detail_update_thumb(s);
}

void detail_close() {
  if (!det) return;
  camClose();
  lv_obj_delete(det);
  det = nullptr;
  detSlot = -1;
  ui_set_title("Printers", false);
}

// Image tile: model preview while a job is shown, a drawing of the printer when idle,
// otherwise a placeholder symbol.

void detail_update_thumb(uint8_t s) {
  if (!det || s != detSlot) return;
  JobState j = ui_job(s);
  const void* src = nullptr;
  if (j == ST_IDLE) src = printer_pic(g_art[s], g_snapCfg[s].model, PX(200), printer_brand(s));
  else if (g_hasThumb[s] && j != ST_UNKNOWN) src = &g_thL[s];
  if (src != detImgSrc) {
    detImgSrc = src;
    lv_image_set_src(dImg, src);
  }
  if (src) {
    lv_obj_remove_flag(dImg, LV_OBJ_FLAG_HIDDEN);
    lv_obj_add_flag(dPh, LV_OBJ_FLAG_HIDDEN);
  } else {
    lv_obj_add_flag(dImg, LV_OBJ_FLAG_HIDDEN);
    lv_obj_remove_flag(dPh, LV_OBJ_FLAG_HIDDEN);
  }
}

static void setEnabled(lv_obj_t* b, bool on) {
  if (on) lv_obj_remove_state(b, LV_STATE_DISABLED);
  else lv_obj_add_state(b, LV_STATE_DISABLED);
  lv_obj_set_style_opa(b, on ? LV_OPA_COVER : LV_OPA_40, 0);
}

static void tempText(float cur, float tgt, char* b, size_t n) {
  if (isnan(cur)) { snprintf(b, n, "\xE2\x80\x94"); return; }
  if (!isnan(tgt) && tgt > 0) snprintf(b, n, "%d/%d\xC2\xB0", (int)lroundf(cur), (int)lroundf(tgt));
  else snprintf(b, n, "%d\xC2\xB0" "C", (int)lroundf(cur));
}

void detail_update(uint8_t s) {
  if (!det || s != detSlot) return;
  const PrinterState& st = g_snap[s];
  JobState j = ui_job(s);
  bool on = ui_online(s);
  bool job = jobActive(j);
  char b[160];

  // The full-screen layer covers the detail page. Don't invalidate the
  // hidden widgets five times a second while video is playing.
  if (camBox && camFull) {
    if (millis() - infoAt >= 1800) {
      infoAt = millis();
      camInfoUpdate();
    }
    return;
  }
  ui_set_title(g_snapCfg[s].name, true);
  detail_update_thumb(s);
  if (on) lv_obj_remove_flag(camBtn, LV_OBJ_FLAG_HIDDEN);   // camera only when connected
  else lv_obj_add_flag(camBtn, LV_OBJ_FLAG_HIDDEN);
  ui_set_text(dJob, on && j != ST_IDLE && st.model[0] ? st.model : (on ? "Ready to print" : "Printer offline"));

  int pct = (j == ST_FINISH) ? 100 : ((job || j == ST_FAILED) ? st.percent : 0);
  snprintf(b, sizeof(b), "%d%%", pct);
  ui_set_text(dPct, on ? b : "\xE2\x80\x94");
  if (st.layer >= 0 && st.totalLayers > 0 && on && j != ST_IDLE) snprintf(b, sizeof(b), "%d/%d", st.layer, st.totalLayers);
  else b[0] = 0;
  ui_set_text(dLayer, b);
  if (job && st.remainingMin >= 0) { b[0] = '-'; ui_fmt_duration(st.remainingMin, b + 1, sizeof(b) - 1); }
  else b[0] = 0;
  ui_set_text(dRemain, b);
  lv_obj_align(dRemain, LV_ALIGN_TOP_RIGHT, PX(-16), PX(18));
  if (lv_bar_get_value(dBar) != pct) lv_bar_set_value(dBar, pct, LV_ANIM_OFF);
  lv_obj_set_style_bg_color(dBar, on ? C_TRACK : C_PANEL2, 0);
  lv_obj_set_style_bg_color(dBar, j == ST_PAUSE ? C_YELLOW : (j == ST_FAILED ? C_RED : C_RUN), LV_PART_INDICATOR);
  time_t now = time(nullptr);
  b[0] = 0;
  if (job && st.remainingMin >= 0 && now > 1700000000) {
    time_t fin = now + (time_t)st.remainingMin * 60;
    struct tm t;
    localtime_r(&fin, &t);
    strftime(b, sizeof(b), (g_set.hour12 ? "Done at %I:%M %p" : "Done at %H:%M"), &t);
  } else if (j == ST_FINISH && st.finishedAt) {
    struct tm t;
    localtime_r(&st.finishedAt, &t);
    strftime(b, sizeof(b), (g_set.hour12 ? "Finished at %I:%M %p" : "Finished at %H:%M"), &t);
  }
  ui_set_text(dFinish, b);

  bool canPause = on && job;
  const char* pIco = j == ST_PAUSE ? ICO_PLAY : ICO_PAUSE;
  if (strcmp(lv_label_get_text(bPauseIco), pIco)) {
    lv_label_set_text(bPauseIco, pIco);
    nudgeIcon(bPauseIco, I20, pIco, S16);
  }
  ui_set_text(bPauseLbl, j == ST_PAUSE ? "Resume" : "Pause");
  setEnabled(bPause, canPause);
  setEnabled(bStop, canPause);
  bool prusa = printer_brand(s) == BRAND_PRUSA;   // PrusaLink has no light or speed command
  bool resin = ui_resin(s);                         // resin printers: no light, no speed steps
  bool noLight = prusa || resin || (moonraker(s) && st.light < 0);   // Klipper: only if a light was found
  setEnabled(bLight, on && !noLight);
  ui_set_text(bLightIco, st.light == 1 ? ICO_LIGHT : ICO_LIGHT_OFF);
  lv_obj_set_style_text_color(bLightIco, st.light == 1 ? C_GREEN : C_TEXT, 0);

  ui_set_text(vWifi, ui_wifi_icon(s));
  lv_obj_set_style_text_color(vWifi, ui_wifi_color(s), 0);
  if (resin) {
    ui_fmt_temp(on ? st.uvLed : NAN, b, sizeof(b));
    ui_set_text(vNoz, b);
    ui_fmt_temp(on ? st.vat : NAN, b, sizeof(b));
    ui_set_text(vBed, b);
  } else {
    tempText(on ? st.nozzle : NAN, st.nozzleTarget, b, sizeof(b));
    ui_set_text(vNoz, b);
    tempText(on ? st.bed : NAN, st.bedTarget, b, sizeof(b));
    ui_set_text(vBed, b);
  }
  ui_fmt_temp(on && st.chamber > 0 ? st.chamber : NAN, b, sizeof(b));
  ui_set_text(vCham, b);

  // filament colors, rebuilt only when they change
  uint32_t sig = 2166136261u ^ (on ? 1 : 0);
  int aA = -1, aS = -1;
  ui_active_tray(st, aA, aS);
  sig = (sig ^ (aA * 31 + aS)) * 16777619u;
  for (uint8_t i = 0; i < st.trayCount; i++) sig = (sig ^ st.trays[i].color ^ (st.trays[i].present << 30)) * 16777619u;
  if (sig != detSquaresSig) {
    detSquaresSig = sig;
    lv_obj_clean(vSqBox);
    if (on && st.trayCount) {
      lv_obj_t* q = ui_color_squares(vSqBox, st, 12, PX(22), PX(14));
      lv_obj_set_width(q, 3 * PX(22) + 2 * PX(5));   // exactly 3 per row
      lv_obj_set_flex_flow(q, LV_FLEX_FLOW_ROW_WRAP);
      lv_obj_set_style_pad_row(q, PX(6), 0);
      lv_obj_set_height(q, LV_SIZE_CONTENT);
    }
  }

  ui_set_text(rBrand, g_snapCfg[s].name);
  char modelTxt[48];
  brandModelText(printer_brand(s), g_snapCfg[s].model, modelTxt, sizeof(modelTxt));
  // long names ("Anycubic Photon Mono X 6K", "Elegoo Saturn 4 Ultra 16K"): smaller font
  lv_obj_set_style_text_font(rModel, strlen(modelTxt) > 20 ? B20 : B28, 0);
  lv_obj_set_y(rModel, PX(strlen(modelTxt) > 20 ? 44 : 38));
  ui_set_text(rModel, modelTxt);
  ui_set_text(rState, ui_state_text(s));
  lv_obj_set_style_text_color(rState, ui_state_color(s), 0);
  for (int i = 0; i < 4; i++) {
    bool act = st.speedLevel == i + 1;
    lv_obj_set_style_bg_color(spBtn[i], act ? C_GREEN : C_PANEL2, 0);
    setEnabled(spBtn[i], on && job && !prusa && !resin && !(anycubic(s) && i == 3));   // Anycubic: 3 modes
  }
  int8_t fv[3] = { st.fanPart, st.fanAux, st.fanChamber };
  for (int i = 0; i < 3; i++) {
    if (on && fv[i] >= 0) snprintf(b, sizeof(b), "%d%%", fv[i]);
    else strcpy(b, "\xE2\x80\x94");
    ui_set_text(fanV[i], b);
    lv_obj_align(fanV[i], LV_ALIGN_TOP_RIGHT, PX(-18), PX(253 + i * 30));
  }

  // printer messages (HMS codes) - plain text needs Bambu's online database
  b[0] = 0;
  if (on && st.hmsCount) {
    snprintf(b, sizeof(b), ICO_WARNING " %u message(s) on the printer:", st.hmsCount);
    for (uint8_t i = 0; i < st.hmsCount && i < 2; i++) {
      char h[40];
      uint32_t a = st.hms[i][0], c = st.hms[i][1];
      snprintf(h, sizeof(h), "\nHMS_%04X_%04X_%04X_%04X", (unsigned)(a >> 16), (unsigned)(a & 0xFFFF),
               (unsigned)(c >> 16), (unsigned)(c & 0xFFFF));
      strlcat(b, h, sizeof(b));
    }
  } else if (on && st.printError) {
    if (printer_brand(s) == BRAND_BAMBU) snprintf(b, sizeof(b), ICO_WARNING " Print error %08X", (unsigned)st.printError);
    else if (moonraker(s)) snprintf(b, sizeof(b), ICO_WARNING " Klipper is not ready - see the printer screen");
    else snprintf(b, sizeof(b), ICO_WARNING " Error %lu on the printer - see its screen", (unsigned long)st.printError);
  }
  ui_set_text(rMsg, b);
  lv_obj_set_style_text_color(rMsg, b[0] ? C_YELLOW : C_DIM, 0);
}

// ---------------------------------------------------------------------
//  "more" menu of a card
// ---------------------------------------------------------------------
static lv_obj_t* menuBg = nullptr;
static uint8_t   menuSlot;

static void menuClose() {
  if (menuBg) lv_obj_delete_async(menuBg);
  menuBg = nullptr;
}
static void menuBgCb(lv_event_t*) { menuClose(); }
static void menuItemCb(lv_event_t* e) {
  int a = (int)(intptr_t)lv_event_get_user_data(e);
  uint8_t s = menuSlot;
  menuClose();
  switch (a) {
    case 0: detail_open(s); break;
    case 1: cmd_pause_resume(s); break;
    case 2: cmd_stop(s); break;
    case 3: cmd_light(s); break;
    case 4: setup_printer_form(s, nullptr); break;
  }
}

void printer_menu(uint8_t s, lv_obj_t* anchor) {
  menuClose();
  menuSlot = s;
  menuBg = ui_box(lv_layer_top(), 0, 0, SCREEN_W, SCREEN_H);
  lv_obj_add_flag(menuBg, LV_OBJ_FLAG_CLICKABLE);
  lv_obj_add_event_cb(menuBg, menuBgCb, LV_EVENT_CLICKED, nullptr);
  lv_obj_t* m = ui_panel(menuBg, 0, 0, PX(210), LV_SIZE_CONTENT);
  lv_obj_set_style_bg_color(m, C_PANEL2, 0);
  lv_obj_set_style_pad_ver(m, PX(6), 0);
  lv_obj_set_flex_flow(m, LV_FLEX_FLOW_COLUMN);
  JobState j = ui_job(s);
  bool on = ui_online(s);
  bool canPause = on && jobActive(j);
  struct Item { const char* text; int action; bool enabled; lv_color_t col; };
  const Item items[] = {
    { ICO_INFO "  Details", 0, true, C_TEXT },
    { j == ST_PAUSE ? ICO_PLAY "  Resume" : ICO_PAUSE "  Pause", 1, canPause, C_TEXT },
    { ICO_STOP "  Stop print", 2, canPause, C_ORANGE },
    { g_snap[s].light == 1 ? ICO_LIGHT "  Light off" : ICO_LIGHT_OFF "  Light on", 3, on, C_TEXT },
    { ICO_EDIT "  Edit printer", 4, true, C_TEXT },
  };
  for (const Item& it : items) {
    lv_obj_t* b = lv_button_create(m);
    lv_obj_remove_style_all(b);
    lv_obj_set_size(b, lv_pct(100), PX(44));
    lv_obj_set_style_pad_left(b, PX(16), 0);
    lv_obj_set_style_bg_color(b, C_PRESSED, 0);
    lv_obj_set_style_bg_opa(b, LV_OPA_COVER, LV_STATE_PRESSED);
    lv_obj_t* l = ui_label(b, S14, it.enabled ? it.col : C_FAINT, it.text);
    lv_obj_align(l, LV_ALIGN_LEFT_MID, 0, 0);
    if (it.enabled) lv_obj_add_event_cb(b, menuItemCb, LV_EVENT_CLICKED, (void*)(intptr_t)it.action);
  }
  lv_obj_update_layout(m);
  lv_area_t a;
  lv_obj_get_coords(anchor, &a);
  int x = min((int)a.x2 - PX(210), SCREEN_W - PX(218));
  int y = a.y2 + PX(4);
  if (y + lv_obj_get_height(m) > SCREEN_H - PX(8)) y = a.y1 - lv_obj_get_height(m) - PX(4);
  lv_obj_set_pos(m, max(PX(8), x), max(PX(8), y));
}
