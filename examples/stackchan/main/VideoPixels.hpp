// SPDX-License-Identifier: Apache-2.0
#pragma once
#include <array>
#include <cstdint>
namespace stackchan {
// Keep the exact full-range RGB expansion without three divides per pixel.
template <unsigned N> constexpr auto scale_channel() {
  std::array<uint8_t, N> table{};
  for (unsigned i = 0; i < N; ++i)
    table[i] = i * 255 / (N - 1);
  return table;
}
inline constexpr auto scale5 = scale_channel<32>();
inline constexpr auto scale6 = scale_channel<64>();
// Big-endian GC0308 RGB565 to limited-range BT.601. Average each 2x2 block
// before chroma conversion. Both dimensions must be even.
inline void to_i420(const uint8_t *src, uint8_t *y, unsigned w, unsigned h) {
  uint8_t *u = y + w * h, *v = u + w * h / 4;
  for (unsigned row = 0; row < h; row += 2) {
    for (unsigned col = 0; col < w; col += 2) {
      int red = 0, green = 0, blue = 0;
      for (unsigned i = 0; i < 4; ++i) {
        unsigned pos = (row + i / 2) * w + col + i % 2;
        unsigned pixel = (unsigned(src[2 * pos]) << 8) | src[2 * pos + 1];
        int r = scale5[pixel >> 11];
        int g = scale6[(pixel >> 5) & 63];
        int b = scale5[pixel & 31];
        y[pos] = 16 + ((66 * r + 129 * g + 25 * b + 128) >> 8);
        red += r;
        green += g;
        blue += b;
      }
      *u++ = (128 * 1024 + 512 - 38 * red - 74 * green + 112 * blue) >> 10;
      *v++ = (128 * 1024 + 512 + 112 * red - 94 * green - 18 * blue) >> 10;
    }
  }
}
} // namespace stackchan
