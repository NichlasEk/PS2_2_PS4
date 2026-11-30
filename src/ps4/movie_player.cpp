#include "movie_player.h"
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <memory>
#include <mutex>
#include <thread>
extern "C" {
#include <mpeg2.h>
}

namespace {
constexpr unsigned width = 640, height = 448, rate = 48000;
std::mutex audioMutex;
const uint8_t *audioData = nullptr;
size_t audioSize = 0;
std::atomic<unsigned> audioPosition{0};

unsigned word(const uint8_t *p) {
  unsigned value;
  std::memcpy(&value, p, sizeof(value));
  return value;
}

// Compact the elementary video stream in place. The private PCM substream
// carries its own four-byte prefix in every PES packet.
bool demux(std::vector<uint8_t> &stream, std::vector<uint8_t> &audio) {
  size_t pos = 0, written = 0;
  bool ended = false;
  while (pos + 4 <= stream.size()) {
    const uint8_t *p = stream.data() + pos;
    size_t left = stream.size() - pos;
    if (p[0] || p[1] || p[2] != 1)
      return false;
    unsigned id = p[3];
    if (id == 0xb9) {
      ended = left == 4;
      break;
    }
    if (id == 0xba) {
      if (left < 14 || (p[4] & 0xc0) != 0x40)
        return false;
      pos += 14 + (p[13] & 7);
      continue;
    }
    if (left < 6)
      return false;
    size_t end = 6 + (p[4] << 8) + p[5];
    if (end > left)
      return false;
    if (id == 0xe0 || id == 0xbd) {
      if (end < 9)
        return false;
      size_t payload = 9 + p[8];
      if (payload > end)
        return false;
      if (id == 0xe0) {
        std::memmove(stream.data() + written, p + payload, end - payload);
        written += end - payload;
      } else {
        if (end - payload < 4 || word(p + payload) != 0xa0ff)
          return false;
        audio.insert(audio.end(), p + payload + 4, p + end);
      }
    }
    pos += end;
  }
  if (!ended || written < 8 || audio.size() < 40)
    return false;
  const uint8_t *a = audio.data();
  if (std::memcmp(a, "SShd", 4) || word(a + 4) != 24 || word(a + 8) != 1 ||
      word(a + 12) != rate || word(a + 16) != 2 || word(a + 20) != 512 ||
      std::memcmp(a + 32, "SSbd", 4) || word(a + 36) != audio.size() - 40 ||
      (audio.size() - 40) % 1024)
    return false;
  stream.resize(written);
  stream.insert(stream.end(), {0, 0, 1, 0xb7});
  return true;
}

void convert(const mpeg2_fbuf_t &f, std::vector<uint8_t> &rgba) {
  rgba.resize(width * height * 4);
  for (unsigned y = 0; y < height; ++y) {
    for (unsigned x = 0; x < width; ++x) {
      int l = (f.buf[0][width * y + x] - 16) * 149;
      int u = f.buf[1][(y / 2) * (width / 2) + x / 2] - 128;
      int v = f.buf[2][(y / 2) * (width / 2) + x / 2] - 128;
      auto *p = rgba.data() + 4 * (y * width + x);
      p[0] = std::clamp((l + 204 * v) >> 7, 0, 255);
      p[1] = std::clamp((l - 104 * v - 50 * u) >> 7, 0, 255);
      p[2] = std::clamp((l + 258 * u) >> 7, 0, 255);
      p[3] = 255;
    }
  }
}
} // namespace

bool readOpeningMovieAudio(int16_t *stereo, unsigned frames) {
  std::lock_guard lock(audioMutex);
  if (!audioData)
    return false;
  unsigned pos = audioPosition.load(std::memory_order_relaxed);
  for (unsigned i = 0; i < frames; ++i) {
    // Each 1 KiB chunk holds 256 left samples then 256 right samples.
    const size_t offset = (pos / 256u) * 1024u + (pos % 256u) * 2u;
    if (pos < audioSize / 4) {
      std::memcpy(stereo + 2 * i, audioData + offset, 2);
      std::memcpy(stereo + 2 * i + 1, audioData + offset + 512, 2);
    } else
      stereo[2 * i] = stereo[2 * i + 1] = 0;
    ++pos;
  }
  audioPosition.store(pos, std::memory_order_release);
  return true;
}

bool playOpeningMovie(std::vector<uint8_t> &stream) {
  std::vector<uint8_t> audio, rgba;
  if (!demux(stream, audio))
    return false;
  std::unique_ptr<mpeg2dec_t, decltype(&mpeg2_close)> decoder(mpeg2_init(),
                                                              mpeg2_close);
  if (!decoder)
    return false;
  mpeg2_buffer(decoder.get(), stream.data(), stream.data() + stream.size());
  const auto *info = mpeg2_info(decoder.get());
  unsigned frame = 0;
  bool skipped = false, released = !openingMovieStartPressed();
  using Clock = std::chrono::steady_clock;
  Clock::time_point start, lastAudio;
  unsigned previous = 0;
  auto waitForSample = [&](unsigned sample) {
    for (;;) {
      if (!openingMovieStartPressed())
        released = true;
      else if (released) {
        skipped = true;
        break;
      }
      unsigned pos = audioPosition.load(std::memory_order_acquire);
      auto now = Clock::now();
      if (pos != previous) {
        previous = pos;
        lastAudio = now;
      }
      if (pos >= sample)
        break;
      if (now - lastAudio > std::chrono::milliseconds(100) &&
          now - start >=
              std::chrono::microseconds(uint64_t(sample) * 1000000 / rate))
        break;
      std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
  };
  for (;;) {
    auto state = mpeg2_parse(decoder.get());
    if (state == STATE_BUFFER || state == STATE_INVALID)
      break;
    if (state != STATE_SLICE && state != STATE_END &&
        state != STATE_INVALID_END)
      continue;
    if (!info->display_fbuf)
      continue;
    if (info->sequence->width != width || info->sequence->height != height ||
        info->sequence->chroma_width != width / 2 ||
        info->sequence->chroma_height != height / 2 ||
        info->sequence->frame_period != 900000)
      break;
    convert(*info->display_fbuf, rgba);
    if (!frame) {
      std::lock_guard lock(audioMutex);
      audioSize = audio.size() - 40;
      audioPosition.store(0);
      audioData = audio.data() + 40;
      start = lastAudio = Clock::now();
      std::fprintf(stderr, "Native MOVIE0 started, stereo samples=%zu\n",
                   audioSize / 4);
    }
    waitForSample(frame * (rate / 30));
    if (skipped)
      break;
    publishOpeningMovieFrame(rgba);
    ++frame;
  }
  if (frame && !skipped)
    waitForSample(
        std::min<size_t>(frame * (rate / 30), (audio.size() - 40) / 4));
  {
    std::lock_guard lock(audioMutex);
    audioData = nullptr;
  }
  std::fprintf(stderr,
               "Native MOVIE0 ended frames=%u sound_samples=%u skipped=%d\n",
               frame, audioPosition.load(), int(skipped));
  return frame != 0;
}
