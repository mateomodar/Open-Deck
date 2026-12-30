#pragma once
// Waveshare ESP32-S3-Touch-LCD-7: 800x480 RGB panel (ST7262), GT911 touch,
// CH422G IO expander (backlight, resets, USB/CAN select).
// Waveshare ESP32-S3-Touch-LCD-7B (beta): 1024x600 panel, other IO expander; detected at
// start, the interface is drawn 1.25 times bigger to fill the panel.
#include <Arduino.h>

// Screen size in pixels, set by board_init: 800 x 480 (7) or 1024 x 600 (7B).
extern int g_screenW, g_screenH;
#define SCREEN_W g_screenW
#define SCREEN_H g_screenH

// The interface is designed for the 7 (800 x 480). PX() turns a size from that design into
// pixels of this screen: unchanged on the 7, x 1.25 on the 7B (same 7" glass, more pixels).
extern int g_px256;   // scale x 256 (256 = 1.0)
static inline int PX(int v) { return v >= 0 ? (v * g_px256 + 128) >> 8 : -((-v * g_px256 + 128) >> 8); }
static inline float PXF(float v) { return v * g_px256 / 256.0f; }

// The panel's pixels are not square (width / height of one pixel, see thumb.cpp)
extern float g_pixAspect;

bool board_is_7b();

void board_init();               // expander, panel, touch, LVGL display + input
void board_backlight(bool on);   // only on / off: the backlight of this board cannot be dimmed
bool board_backlight_on();
void board_set_dim(int percent);  // brightness of the picture in software, 100 = unchanged (UI task)
void board_sd_select(bool on);   // SD card chip select (IO expander)
void board_resync();             // call after flash writes: re-aligns the picture
void board_set_pclk(uint32_t hz);   // panel pixel clock, takes effect at the next frame
uint32_t board_pclk();
void board_perf(uint32_t& renderUs, uint32_t& waitUs);   // timing of the last screen refresh
uint32_t board_resync_count();
void board_fake_touch(int x, int y, uint32_t ms);   // simulated finger press (serial "tap")
const uint16_t* board_screen_pixels();   // RGB565 picture on screen (call from the UI task)
int board_screen_stride();               // pixels per line of that picture (7B: 1024)
void board_sync_info(int32_t& baseline, int32_t& minD, int32_t& maxD);   // timing (CPU cycles) since last call   // how often a shifted picture was corrected (diagnostics)
