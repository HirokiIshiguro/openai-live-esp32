// SPDX-License-Identifier: Apache-2.0
#pragma once
#include <algorithm>
#include <cstdint>

namespace stackchan {
// Compare to the last encoded scene, not the preceding sample. This keeps
// gradual motion visible. Average RGB565 channels separately so sensor noise
// is damped and color-only changes survive. Two maps cost 38,400 B at QVGA.
template <unsigned W, unsigned H> class VideoSampler {
  static_assert(W % 4 == 0 && H % 4 == 0);
  struct Tile {
    uint8_t r, g, b, detail;
  };
  static constexpr unsigned count = W * H / 16;
  Tile map[2][count];
  unsigned current = 0;
  int64_t refresh_us = 0;
  static unsigned difference(unsigned a, unsigned b) {
    return a > b ? a - b : b - a;
  }

public:
  bool sample(const uint8_t *raw, int64_t now) {
    unsigned changed = 0, subtle = 0, peak = 0, texture = 0;
    unsigned k = 0;
    for (unsigned y = 0; y < H; y += 4) {
      for (unsigned x = 0; x < W; x += 4, ++k) {
        unsigned r = 0, g = 0, b = 0;
        for (unsigned j = 0; j < 4; ++j) {
          auto row = raw + 2 * ((y + j) * W + x);
          for (unsigned i = 0; i < 8; i += 2) {
            unsigned pixel = unsigned(row[i]) << 8 | row[i + 1];
            r += pixel >> 11;
            g += (pixel >> 5) & 63;
            b += pixel & 31;
          }
        }
        // Divide by 16 and expand 5/6-bit channels to a common scale.
        Tile &tile = map[current][k];
        // Keep a green sample for texture changes that preserve tile means
        // (e.g. fine lettering moving a pixel). Stagger it across the grid.
        auto at = raw + 2 * ((y + (x / 4) % 4) * W + x + (y / 4) % 4);
        tile = {uint8_t(r >> 1), uint8_t(g >> 2), uint8_t(b >> 1),
                uint8_t(((unsigned(at[0]) << 8 | at[1]) >> 5) & 63)};
        if (!refresh_us)
          continue;
        const Tile &last = map[1 - current][k];
        unsigned d =
            std::max({difference(tile.r, last.r), difference(tile.g, last.g),
                      difference(tile.b, last.b)});
        peak = std::max(d, peak);
        changed += d >= 12;
        subtle += d >= 6;
        texture += difference(tile.detail, last.detail) >= 12;
      }
    }
    // A small, high-contrast detail, a few moving tiles, or a broad subtle
    // change are all meaningful. Always refresh within three sample periods.
    return now >= refresh_us || peak >= 28 || changed >= 5 ||
           subtle > count / 20 || texture >= 12;
  }
  void encoded(int64_t now) {
    current = 1 - current;
    refresh_us = now + 3000000;
  }
};
} // namespace stackchan
