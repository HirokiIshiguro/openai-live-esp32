#pragma once
#include <cstdint>

namespace live_https {
// Retain the original peer (and its exact ICE/DTLS identity) for one start.
// A monotonic deadline bounds reuse even across SNTP wall clock corrections.
struct Ticket {
  uint32_t network = 0;
  int64_t expires = 0, deadline_us = 0;
  bool usable(uint32_t current, int64_t now, int64_t us) const {
    return (current & 1u) && network == current && now > 0 &&
           now + 30 < expires && us < deadline_us;
  }
  void set(uint32_t generation, int64_t expires_at, int64_t us) {
    network = generation;
    expires = expires_at;
    deadline_us = us + 3600LL * 1000000;
  }
};
} // namespace live_https
