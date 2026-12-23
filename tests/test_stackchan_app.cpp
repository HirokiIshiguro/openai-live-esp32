#include "AppPolicy.hpp"
#include "Power.hpp"
#include "VideoPixels.hpp"
#include "VideoSampler.hpp"
#include "playout.hpp"
#include <array>
#include <cassert>
#include <vector>

using namespace stackchan;
// Simulate a 20 ms speaker clock and a Wi-Fi burst. After packet 49, the
// next 11 packets arrive together with packet 61 (240 ms between arrivals).
// Leave one packet of scheduling margin for Opus decode and I2S submission.
static unsigned playout_underruns(unsigned delay_ms) {
  live_audio::Prebuffer buffer(delay_ms);
  int16_t frame[480]{};
  unsigned queued = 0, underruns = 0;
  bool playing = false;
  for (unsigned tick = 0; tick < 100; ++tick) {
    if (playing) {
      if (queued)
        --queued;
      else
        ++underruns;
    }
    if (tick >= 50 && tick < 62)
      continue; // 11 held packets and one tick to decode the burst.
    if (playing) {
      queued += tick == 62 ? 13 : 1;
    } else {
      assert(buffer.append(frame, 480, tick * 20));
      if (buffer.ready(tick * 20, true)) {
        playing = true;
        queued = buffer.size / 480;
      }
    }
  }
  return underruns;
}

static void test_video_sampler() {
  constexpr unsigned side = 64;
  std::array<uint8_t, side * side * 2> image{};
  VideoSampler<side, side> sampler;
  assert(sampler.sample(image.data(), 0));
  // Failed encodes do not become the reference.
  assert(sampler.sample(image.data(), 1));
  sampler.encoded(1);
  image[0] = 0x08; // One level of sensor noise in a single raw pixel.
  assert(!sampler.sample(image.data(), 1000001));
  assert(!sampler.sample(image.data(), 2000001));
  assert(sampler.sample(image.data(), 3000001));
  sampler.encoded(3000001);
  auto square = [&](unsigned size, unsigned color) {
    for (unsigned y = 0; y < size; ++y)
      for (unsigned x = 0; x < size; ++x) {
        const unsigned at = 2 * (y * side + x);
        image[at] = color >> 8;
        image[at + 1] = color;
      }
  };
  square(4, 0xf800); // Small detail.
  assert(sampler.sample(image.data(), 4000001));
  sampler.encoded(4000001);
  square(4, 0x0410); // Color change at similar luma.
  assert(sampler.sample(image.data(), 5000001));
  sampler.encoded(5000001);
  assert(!sampler.sample(image.data(), 6000001));
  square(64, 0);
  assert(sampler.sample(image.data(), 7000001));
  sampler.encoded(7000001);
  square(12, 0x0020); // Gradual green shift must accumulate.
  assert(!sampler.sample(image.data(), 8000001));
  square(12, 0x0060);
  assert(sampler.sample(image.data(), 9000001));
  // Shifting fine stripes preserves every tile average.
  for (unsigned i = 0; i < side * side; ++i)
    image[2 * i] = i % 2 ? 7 : 0;
  assert(sampler.sample(image.data(), 10000001));
  sampler.encoded(10000001);
  for (unsigned i = 0; i < side * side; ++i)
    image[2 * i] ^= 7;
  assert(sampler.sample(image.data(), 11000001));
  // A resumed stream has no old reference, even with an identical view.
  VideoSampler<side, side> resumed;
  assert(resumed.sample(image.data(), 10000001));
}
int main() {
  assert(playout_underruns(live_audio::Prebuffer::DELAY_MS) > 0);
  assert(playout_underruns(VOICE_PLAYOUT_MS) == 0);
  test_video_sampler();
  PowerKey key;
  unsigned ack = 0;
  auto clear = [&](uint8_t bits) {
    ack = bits;
    return true;
  };
  assert(!key.consume(0x80, 0, clear) && !ack);
  assert(!key.consume(0x04, 0, clear) && ack == 4);
  assert(!key.consume(0x0c, 0, clear) && ack == 12);
  assert(!key.consume(0x08, 0, [](uint8_t) { return false; }));
  assert(key.consume(0x88, 0, clear) && ack == 8);
  assert(!key.consume(0x08, 200000, clear));
  assert(key.consume(0x08, 300000, clear));
  uint8_t pixels[8] = {0, 0, 255, 255, 255, 255, 0, 0}, yuv[6]{};
  to_i420(pixels, yuv, 2, 2);
  assert(yuv[0] == 16 && yuv[1] == 235 && yuv[4] == 128 && yuv[5] == 128);
  for (unsigned i = 0; i < 8; i += 2) {
    pixels[i] = 0xf8;
    pixels[i + 1] = 0;
  }
  to_i420(pixels, yuv, 2, 2);
  assert(yuv[0] == 82 && yuv[4] == 90 && yuv[5] == 240);
  for (const bool quiet : {false, true}) {
    std::array<int16_t, 3> data{0, 0, 0};
    unsigned reads = 0;
    const auto read = [&](int16_t *pcm, size_t samples) {
      assert(pcm == data.data() && samples == data.size());
      ++reads;
      pcm[0] = -32768;
      pcm[1] = 0;
      pcm[2] = 32767;
      return -7; // Do not hide input errors, even in quiet mode.
    };
    assert(read_pcm([&] { return quiet; }, data.data(), data.size(), read) ==
           -7);
    assert(reads == 1);
    assert(data[0] == (quiet ? 0 : -32768));
    assert(data[1] == 0);
    assert(data[2] == (quiet ? 0 : 32767));
  }
  assert(read_pcm([] { return true; }, nullptr, 0,
                  [](int16_t *, size_t) { return 0; }) == 0);
  {
    bool quiet = false;
    int16_t sample = 99;
    assert(read_pcm([&] { return quiet; }, &sample, 1,
                    [&](int16_t *, size_t) {
                      quiet = true; // Enable while a hardware read is blocked.
                      return 0;
                    }) == 0);
    assert(sample == 0);
  }
  for (const size_t batch : {0u, 1u, 479u, 480u, 481u, 5761u}) {
    size_t written = 0, calls = 0;
    const auto silent = [&](const int16_t *pcm, size_t n) {
      assert(n > 0 && n <= 480);
      for (size_t i = 0; i < n; ++i)
        assert(pcm[i] == 0);
      written += n;
      ++calls;
      return 0;
    };
    assert(write_pcm(true, nullptr, batch, silent) == 0);
    assert(written == batch && calls == (batch + 479) / 480);
  }
  unsigned writes = 0;
  assert(write_pcm(true, nullptr, 1440, [&](const int16_t *, size_t) {
           return ++writes == 2 ? -7 : 0;
         }) == -7);
  assert(writes == 2); // Stop on the first failed I2S write.
  int16_t source[]{1, -2, 3};
  assert(write_pcm(false, source, 3, [&](const int16_t *pcm, size_t n) {
           assert(pcm == source && n == 3 && pcm[1] == -2);
           return -8;
         }) == -8);

  constexpr int timeout = 17;
  for (const auto outcomes :
       {std::array{0, 0}, std::array{-7, 0}, std::array{timeout, 0},
        std::array{timeout, timeout}, std::array{timeout, -8}}) {
    unsigned attempts = 0;
    std::vector<char> order;
    const int result = retry_capture(
        timeout,
        [&] {
          assert(attempts < 2);
          order.push_back('c');
          return outcomes[attempts++];
        },
        [&] { order.push_back('d'); });
    if (outcomes[0] == timeout) {
      assert(attempts == 2 && result == outcomes[1]);
      assert((order == std::vector<char>{'c', 'd', 'c'}));
    } else {
      assert(attempts == 1 && result == outcomes[0]);
      assert((order == std::vector<char>{'c'}));
    }
  }
}
