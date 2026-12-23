// SPDX-License-Identifier: Apache-2.0
#pragma once
#include <cstdint>
namespace stackchan {
bool power_init();
bool power_click();

struct PowerKey {
  static constexpr uint8_t SHORT = 0x08, LONG = 0x04;
  int64_t next_us = 0;
  // Acknowledge only power-key bits. A long hold or an unacknowledged
  // interrupt must never start the microphone.
  template <class Clear>
  bool consume(uint8_t status, int64_t now, Clear clear) {
    const uint8_t keys = status & (SHORT | LONG);
    if (!keys || !clear(keys) || keys != SHORT || now < next_us)
      return false;
    next_us = now + 300000;
    return true;
  }
};
} // namespace stackchan
