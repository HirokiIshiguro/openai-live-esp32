// SPDX-License-Identifier: Apache-2.0
#include "Video.hpp"
#include "Board.hpp"
#include "CameraEncoding.hpp"
#include "VideoPixels.hpp"
#include "VideoSampler.hpp"
#include "esp_h264_enc_single.h"
#include "esp_h264_enc_single_sw.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"
#include <cstdlib>
#include <new>

namespace stackchan {
namespace {
using namespace m5_camera;
static_assert(WIDTH % 16 == 0 && HEIGHT % 16 == 0);
// All operations including teardown are serialized on the SDK camera worker.
struct Stream {
  alignas(16) uint8_t pixels[WIDTH * HEIGHT * 3 / 2];
  VideoSampler<WIDTH, HEIGHT> sampler;
  esp_h264_enc_handle_t encoder = nullptr;
  int64_t started = 0;
  bool send = false;

  bool open() {
    esp_h264_enc_cfg_sw_t cfg{};
    cfg.pic_type = ESP_H264_RAW_FMT_I420;
    cfg.res.width = WIDTH;
    cfg.res.height = HEIGHT;
    // Every transmission is independent, even after a skipped frame or loss.
    cfg.gop = cfg.fps = 1;
    cfg.rc.bitrate = 128000;
    cfg.rc.qp_min = 26;
    cfg.rc.qp_max = 36;
    if (esp_h264_enc_sw_new(&cfg, &encoder) != ESP_H264_ERR_OK)
      return false;
    if (esp_h264_enc_open(encoder) != ESP_H264_ERR_OK) {
      esp_h264_enc_del(encoder);
      encoder = nullptr;
      return false;
    }
    return true;
  }
  ~Stream() {
    if (encoder) {
      esp_h264_enc_close(encoder);
      esp_h264_enc_del(encoder);
    }
  }
};
Stream *stream = nullptr;

void sample(const uint8_t *raw, void *context) {
  // Analyze the borrowed DMA buffer before doing the more expensive conversion.
  auto &s = *static_cast<Stream *>(context);
  s.send = s.sampler.sample(raw, s.started);
  if (s.send)
    to_i420(raw, s.pixels, WIDTH, HEIGHT);
}
} // namespace

void close_video(void *) {
  board::close_camera();
  if (stream) {
    stream->~Stream();
    free(stream);
    stream = nullptr;
  }
}

esp_err_t capture_video(void *, uint8_t *dst, size_t capacity, size_t *length) {
  *length = 0;
  if (!stream) {
    void *memory = heap_caps_aligned_alloc(16, sizeof(Stream),
                                           MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!memory)
      return ESP_ERR_NO_MEM;
    stream = new (memory) Stream;
  }
  stream->started = esp_timer_get_time();
  auto result = board::read_camera(sample, stream, true);
  if (result != ESP_OK) {
    close_video(nullptr);
    return result;
  }
  if (!stream->send)
    return ESP_OK;
  const auto captured = esp_timer_get_time();
  if (!stream->encoder && !stream->open()) {
    close_video(nullptr);
    return ESP_FAIL;
  }
  esp_h264_enc_in_frame_t in{};
  in.pts = stream->started / 1000;
  in.raw_data.buffer = stream->pixels;
  in.raw_data.len = sizeof(stream->pixels);
  esp_h264_enc_out_frame_t out{};
  out.raw_data.buffer = dst;
  out.raw_data.len = capacity;
  if (esp_h264_enc_process(stream->encoder, &in, &out) != ESP_H264_ERR_OK ||
      out.frame_type != ESP_H264_FRAME_TYPE_IDR || !out.length ||
      out.length > capacity) {
    close_video(nullptr);
    return ESP_FAIL;
  }
  *length = out.length;
  stream->sampler.encoded(stream->started);
  ESP_LOGD("StackVideo", "capture_ms=%lld encode_ms=%lld bytes=%u",
           (captured - stream->started) / 1000,
           (esp_timer_get_time() - captured) / 1000, unsigned(*length));
  return ESP_OK;
}
} // namespace stackchan
