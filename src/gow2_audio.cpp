// The emulated SPU produces 48 kHz stereo in guest time. Match the rate
// at which those samples arrive without lowering the pitch of every sound.
#include <SDL2/SDL.h>
#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <sonic.h>

extern bool gow2_gameplay_clock;

namespace {
using Clock = std::chrono::steady_clock;
struct Output {
  SDL_AudioDeviceID device{};
  sonicStream stream{};
  Clock::time_point start{};
  unsigned received{}, intervals{}, gaps{};
  float speed = .5f, arrival = .5f;
  bool started{}, disabled{};
} out;
constexpr unsigned rate = 48000;
constexpr unsigned frameBytes = 4;

bool open_audio() {
  SDL_AudioSpec want{};
  want.freq = rate;
  want.format = AUDIO_S16SYS;
  want.channels = 2;
  want.samples = 1024;
  if (SDL_WasInit(SDL_INIT_AUDIO) || SDL_InitSubSystem(SDL_INIT_AUDIO) == 0)
    out.device = SDL_OpenAudioDevice(nullptr, 0, &want, nullptr, 0);
  if (!out.device) {
    std::fprintf(stderr, "SPU audio unavailable: %s\n", SDL_GetError());
    return false;
  }
  out.stream = sonicCreateStream(rate, 2);
  if (!out.stream) {
    SDL_CloseAudioDevice(out.device);
    out.device = 0;
    return false;
  }
  sonicSetSpeed(out.stream, out.speed);
  out.start = Clock::now();
  std::fprintf(stderr, "SPU output: 48000 Hz stereo (%s)\n",
               SDL_GetCurrentAudioDriver());
  return true;
}
} // namespace

void gow2_linux_close_audio() {
  if (out.device)
    SDL_CloseAudioDevice(out.device);
  if (out.stream)
    sonicDestroyStream(out.stream);
  out = {};
}

// Called synchronously by the EE scheduler's IOP mixer. Keep the existing
// host callback for optional capture of the original guest-rate samples.
void gow2_linux_spu(int16_t *samples, size_t frames) {
  if (out.disabled)
    return;
  if (!out.device && (std::getenv("GOW2_MUTE") || !open_audio())) {
    out.disabled = true;
    return;
  }
  const unsigned queued = SDL_GetQueuedAudioSize(out.device) / frameBytes;
  const auto now = Clock::now();
  const float elapsed = std::chrono::duration<float>(now - out.start).count();
  out.received += frames;
  // Estimate the arrival rate over multiple game frames, but respond to
  // queue depth on every mixer block. Short bursts otherwise oscillate
  // between empty and overfull when a scene changes.
  if (elapsed >= .25f) {
    const float input_rate = out.received / (elapsed * rate);
    out.arrival = .6f * out.arrival + .4f * std::clamp(input_rate, .12f, 1.5f);
    out.start = now;
    out.received = 0;
    if (++out.intervals % 40 == 0 && std::getenv("GOW2_AUDIO_STATS"))
      std::fprintf(stderr, "SPU rate=%.3f tempo=%.3f queue=%ums empty=%u\n",
                   input_rate, out.speed, queued / 48, out.gaps);
  }
  if (out.started && !queued) {
    ++out.gaps;
    SDL_PauseAudioDevice(out.device, 1);
    out.started = false;
  }
  const float adjust =
      std::clamp(1.0f + (float(queued) / rate - .145f) * 4.0f, .5f, 1.8f);
  out.speed =
      std::clamp(.65f * out.speed + .35f * out.arrival * adjust, .15f, 1.5f);
  // Once the IOP follows wall time the long-term source rate is fixed.
  // Leave ordinary packets at native speed and correct sustained drift
  // gently. Short bursts from the mixer are not a change of game tempo.
  if (gow2_gameplay_clock) {
    const float error = float(queued) / rate - .145f;
    const float correction = error - std::clamp(error, -.020f, .020f);
    out.speed = 1.f + std::clamp(correction, -.06f, .06f);
  }
  sonicSetSpeed(out.stream, out.speed);
  if (!sonicWriteShortToStream(out.stream, samples, int(frames))) {
    out.disabled = true;
    return;
  }
  int16_t pcm[4096 * 2];
  int count;
  while ((count = sonicReadShortFromStream(out.stream, pcm, 4096)) > 0) {
    if (SDL_GetQueuedAudioSize(out.device) > rate * frameBytes / 4)
      continue;
    if (SDL_QueueAudio(out.device, pcm, count * frameBytes) < 0) {
      std::fprintf(stderr, "SPU queue failed: %s\n", SDL_GetError());
      out.disabled = true;
      return;
    }
  }
  if (!out.started &&
      SDL_GetQueuedAudioSize(out.device) >= rate * frameBytes * 3 / 20) {
    SDL_PauseAudioDevice(out.device, 0);
    out.started = true;
  }
}
