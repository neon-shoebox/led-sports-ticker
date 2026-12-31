// The LED panel, through the ESP32-S3's LCD hardware so WiFi work can't make it flicker.
#pragma once
#include "../../core/model.h"
#include <ESP32-HUB75-MatrixPanel-I2S-DMA.h>

struct Panel {
  MatrixPanel_I2S_DMA *dma = nullptr; int light = -1; bool ok = false; std::vector<RGB> shown; int W = 0, H = 0; Hardware was; uint8_t depth = 0; uint8_t tones[3][256]; bool toned = false;
  static bool pair(const std::string &p) { return p == "128x64" || p == "64x128"; }   // two panels, wired the same either way
  void begin(const std::string &size, const Hardware &hw) {
    HUB75_I2S_CFG::i2s_pins pin = {42, 41, 40, 38, 39, 37, 45, 36, 48, 35, 21, 47, 14, 2};   // R1 G1 B1 R2 G2 B2 A B C D E LAT OE CLK
    if (hw.order == "RBG") { std::swap(pin.g1, pin.b1); std::swap(pin.g2, pin.b2); }
    if (hw.order == "BGR") { std::swap(pin.r1, pin.b1); std::swap(pin.r2, pin.b2); }
    if (hw.order == "GRB") { std::swap(pin.r1, pin.g1); std::swap(pin.r2, pin.g2); }
    HUB75_I2S_CFG c(64, size == "64x32" ? 32 : 64, pair(size) ? 2 : 1, pin);
    static const HUB75_I2S_CFG::shift_driver drivers[] = {HUB75_I2S_CFG::SHIFTREG, HUB75_I2S_CFG::FM6124, HUB75_I2S_CFG::FM6126A, HUB75_I2S_CFG::ICN2038S, HUB75_I2S_CFG::MBI5124, HUB75_I2S_CFG::DP3246};
    c.driver = drivers[hw.driver]; c.clkphase = !hw.latePhase; c.double_buff = true; c.min_refresh_rate = 90;
    for (depth = pair(size) ? 6 : 8; depth >= 4 && !ok; depth--) {   // fewer shades if memory is short, but never no picture
      c.setPixelColorDepthBits(depth); dma = new MatrixPanel_I2S_DMA(c); ok = dma->begin(); if (ok) break; delete dma; dma = nullptr;
    }
    if (ok) { dma->clearScreen(); dma->flipDMABuffer(); dma->clearScreen(); }
  }
  // Copies the picture if it changed. Brightness is set by the panel's own timing, so dim pictures keep all their shades.
  void show(const RGB *px, int w, int h, const Hardware &hw, int percent) {
    if (!ok) return;
    int l = percent <= 0 ? 0 : std::max(1, percent * 255 / 100); if (l != light) { light = l; dma->setBrightness8(uint8_t(l)); shown.clear(); }
    size_t n = size_t(w * h); bool same = shown.size() == n && W == w && H == h && was.rotate == hw.rotate && was.flipSecond == hw.flipSecond && was.swap == hw.swap && was.sameBalance(hw) && !memcmp(shown.data(), px, n * 3); if (same) return;
    if (!toned || !was.sameBalance(hw)) { toned = true; for (int v = 0; v < 256; v++) { tones[0][v] = hw.tone(v, hw.red); tones[1][v] = hw.tone(v, hw.green); tones[2][v] = hw.tone(v, hw.blue); } }   // worked out once, as doing it for each pixel is slow
    shown.assign(px, px + n); W = w; H = h; was = hw;
    for (int y = 0; y < h; y++) for (int x = 0; x < w; x++) { const RGB &p = px[y * w + x], q{tones[0][p.r], tones[1][p.g], tones[2][p.b]}; int X = x, Y = y; hw.place(w, h, X, Y); dma->drawPixelRGB888(int16_t(X), int16_t(Y), q.r, q.g, q.b); }
    dma->flipDMABuffer();
  }
};
