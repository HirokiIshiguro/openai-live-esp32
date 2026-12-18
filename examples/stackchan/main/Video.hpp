// SPDX-License-Identifier: Apache-2.0
#pragma once
#include "esp_err.h"
#include <cstddef>
#include <cstdint>
namespace stackchan {
esp_err_t capture_video(void *, uint8_t *annex_b, size_t capacity,
                        size_t *length);
void close_video(void *);
} // namespace stackchan
