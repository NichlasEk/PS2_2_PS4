#include "native/parallel_gs.h"
#include "ps2_runtime.h"
#include <SDL2/SDL.h>
#include <array>
#include <algorithm>
#include <bit>
#ifdef GOW2_THREADED_GS
#include "ps4/vif1_worker.h"
#endif
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <stdexcept>
#include <string>
#include <vector>

extern std::atomic<uint64_t> gradius_pad_state;
void gow2_linux_close_audio();

namespace {
SDL_Window *window;
SDL_Renderer *renderer;
SDL_Texture *texture;
SDL_GameController *pad;
uint32_t width, height;
std::vector<uint8_t> pixels, previous;
using Clock = std::chrono::steady_clock;
Clock::time_point sample, lastUpdate;
Clock::time_point lastPresent;
bool traceFrames;
std::vector<uint64_t> intervalsUs;
Clock::time_point waitStart, waitEnd;
Clock::duration drainTime{}, latchTime{}, displayTime{};
unsigned updates, flips, darkFields;
bool darkCenter;

// Sample only the middle of the display so a visible HUD does not hide
// a missing arena. Dark transitions can also trigger this diagnostic.
bool centerIsDark(const std::vector<uint8_t> &rgba, unsigned w, unsigned h) {
  if (!w || !h || rgba.size() / 4 < size_t(w) * h) return false;
  unsigned dark = 0;
  for (unsigned y = 0; y < 16; ++y) {
    const auto row = size_t(h) * (17 + 2 * y) / 64;
    for (unsigned x = 0; x < 16; ++x) {
      const auto col = size_t(w) * (17 + 2 * x) / 64;
      const auto *p = &rgba[4 * (row * w + col)];
      dark += (p[0] | p[1] | p[2]) < 8;
    }
  }
  return dark >= 246;
}
double gameSeconds;
uint64_t lastTick;
unsigned changed, submitted, requests;

void cleanup() {
  gow2_linux_close_audio();
  SDL_GameControllerClose(pad);
  SDL_DestroyTexture(texture);
  SDL_DestroyRenderer(renderer);
  SDL_DestroyWindow(window);
  SDL_Quit();
}
[[noreturn]] void quit(PS2Runtime &runtime) {
  // Release paraLLEl-GS while Vulkan and SDL are still loaded. The static
  // runtime itself outlives the video subsystem during std::exit.
#ifdef GOW2_THREADED_GS
  GradiusGraphics::finish();
#endif
  runtime.gs().setRasterBackend(nullptr);
  cleanup();
  std::exit(EXIT_SUCCESS);
}
void require(bool ok) {
  if (!ok)
    throw std::runtime_error(SDL_GetError());
}
} // namespace

void gow2_linux_init(PS2Runtime &runtime) {
  // Compile only shaders reached by this title. Honour an explicit override.
  setenv("PGS_SKIP_COMPILATION_TASKS", "1", 0);
  SDL_SetHint(SDL_HINT_VIDEODRIVER, "wayland");
  require(SDL_Init(SDL_INIT_VIDEO | SDL_INIT_GAMECONTROLLER) == 0);
  window =
      SDL_CreateWindow("God of War II", SDL_WINDOWPOS_CENTERED,
                       SDL_WINDOWPOS_CENTERED, 640, 480, SDL_WINDOW_RESIZABLE);
  require(window);
  renderer = SDL_CreateRenderer(window, -1, SDL_RENDERER_ACCELERATED);
  require(renderer);
  SDL_RenderSetLogicalSize(renderer, 640, 480);
  runtime.gs().setRasterBackend(
      createGradiusVulkanBackend(runtime.memory().gs()));
  std::fprintf(stderr, "God of War II video=%s GS=Vulkan\n",
               SDL_GetCurrentVideoDriver());
  traceFrames = std::getenv("GOW2_FRAME_STATS") != nullptr;
  if (traceFrames) intervalsUs.reserve(512);
  sample = Clock::now();
}

void gow2_linux_input(PS2Runtime &runtime) {
  SDL_Event event;
  while (SDL_PollEvent(&event)) {
    if (event.type == SDL_QUIT)
      quit(runtime);
    if (event.type == SDL_CONTROLLERDEVICEADDED && !pad)
      pad = SDL_GameControllerOpen(event.cdevice.which);
    if (event.type == SDL_CONTROLLERDEVICEREMOVED && pad &&
        !SDL_GameControllerGetAttached(pad)) {
      SDL_GameControllerClose(pad);
      pad = nullptr;
    }
  }
  const auto *keys = SDL_GetKeyboardState(nullptr);
  if (keys[SDL_SCANCODE_ESCAPE])
    quit(runtime);
  constexpr std::array<int, 16> buttons{SDL_CONTROLLER_BUTTON_BACK,
                                        SDL_CONTROLLER_BUTTON_LEFTSTICK,
                                        SDL_CONTROLLER_BUTTON_RIGHTSTICK,
                                        SDL_CONTROLLER_BUTTON_START,
                                        SDL_CONTROLLER_BUTTON_DPAD_UP,
                                        SDL_CONTROLLER_BUTTON_DPAD_RIGHT,
                                        SDL_CONTROLLER_BUTTON_DPAD_DOWN,
                                        SDL_CONTROLLER_BUTTON_DPAD_LEFT,
                                        -1,
                                        -1,
                                        SDL_CONTROLLER_BUTTON_LEFTSHOULDER,
                                        SDL_CONTROLLER_BUTTON_RIGHTSHOULDER,
                                        SDL_CONTROLLER_BUTTON_Y,
                                        SDL_CONTROLLER_BUTTON_B,
                                        SDL_CONTROLLER_BUTTON_A,
                                        SDL_CONTROLLER_BUTTON_X};
  constexpr std::array<int, 16> keyboard{SDL_SCANCODE_TAB,
                                         0,
                                         0,
                                         SDL_SCANCODE_RETURN,
                                         SDL_SCANCODE_UP,
                                         SDL_SCANCODE_RIGHT,
                                         SDL_SCANCODE_DOWN,
                                         SDL_SCANCODE_LEFT,
                                         SDL_SCANCODE_1,
                                         SDL_SCANCODE_3,
                                         SDL_SCANCODE_Q,
                                         SDL_SCANCODE_E,
                                         SDL_SCANCODE_W,
                                         SDL_SCANCODE_D,
                                         SDL_SCANCODE_X,
                                         SDL_SCANCODE_A};
  uint64_t state = 0xffff;
  for (unsigned i = 0; i < buttons.size(); ++i)
    if (keys[keyboard[i]] || (pad && buttons[i] >= 0 &&
                              SDL_GameControllerGetButton(
                                  pad, SDL_GameControllerButton(buttons[i]))))
      state &= ~(1ull << i);
  if (pad &&
      SDL_GameControllerGetAxis(pad, SDL_CONTROLLER_AXIS_TRIGGERLEFT) > 8192)
    state &= ~(1ull << 8);
  if (pad &&
      SDL_GameControllerGetAxis(pad, SDL_CONTROLLER_AXIS_TRIGGERRIGHT) > 8192)
    state &= ~(1ull << 9);
  constexpr std::array axes{
      SDL_CONTROLLER_AXIS_RIGHTX, SDL_CONTROLLER_AXIS_RIGHTY,
      SDL_CONTROLLER_AXIS_LEFTX, SDL_CONTROLLER_AXIS_LEFTY};
  // Keep the D-pad independent of the two sticks. Keyboard input
  // overrides an axis only for the duration of a directional press.
  constexpr std::array<int, 4> negative{SDL_SCANCODE_F, SDL_SCANCODE_T,
                                         SDL_SCANCODE_J, SDL_SCANCODE_I};
  constexpr std::array<int, 4> positive{SDL_SCANCODE_H, SDL_SCANCODE_G,
                                         SDL_SCANCODE_L, SDL_SCANCODE_K};
  for (unsigned i = 0; i < axes.size(); ++i) {
    int value = pad ? (int(SDL_GameControllerGetAxis(pad, axes[i])) + 32768) / 256 : 127;
    if (keys[negative[i]] || keys[positive[i]])
      value = keys[negative[i]] == keys[positive[i]] ? 127 : keys[positive[i]] ? 255 : 0;
    state |= uint64_t(value) << (16 + 8 * i);
  }
  gradius_pad_state.store(state, std::memory_order_release);

}

void gow2_play_intro(PS2Runtime &, SDL_Renderer *, std::vector<uint8_t> &);
void gow2_linux_intro(PS2Runtime &runtime, std::vector<uint8_t> &video) {
  gow2_linux_close_audio();
  try {
    gow2_play_intro(runtime, renderer, video);
  } catch (const std::exception &error) {
    std::fprintf(stderr, "Intro playback failed: %s\n", error.what());
  }
  previous.clear();
#ifdef GOW2_THREADED_GS
  // The next sample starts after the movie. Discard work from its lead-in.
  uint64_t vif, gs, wait;
  GradiusGraphics::takePerfUs(vif, gs, wait);
#endif
  sample = Clock::now();
  lastTick = runtime.memory().gs().vsyncTick.load();
  changed = submitted = requests = 0;
  updates = flips = 0;
  gameSeconds = 0;
  lastUpdate = {};
  lastPresent = {};
  intervalsUs.clear();
  drainTime = latchTime = displayTime = {};
  darkFields = 0;
  darkCenter = false;
}

uint32_t gow2_linux_delta_ticks(uint32_t guestTicks) {
  const auto now = Clock::now();
  const auto previousTime = lastUpdate;
  lastUpdate = now;
  if (previousTime == Clock::time_point{}) return guestTicks;
  // 96.1 ticks per hundredth of a 60 Hz field. The title caps the
  // simulation step at four fields, including after a long host stall.
  const double seconds = std::chrono::duration<double>(now - previousTime).count();
  return uint32_t(std::min(seconds, 4.0 / 60) * (96.1 * 100 * 60) + 0.5);
}

void gow2_linux_update(uint32_t bits) {
  gameSeconds += std::bit_cast<float>(bits);
  ++updates;
}

void gow2_linux_flip() { ++flips; }

void gow2_linux_begin_wait() {
  if (traceFrames) waitStart = Clock::now();
}

void gow2_linux_end_wait() {
  if (traceFrames) {
    waitEnd = Clock::now();
    drainTime += waitEnd - waitStart;
  }
}

void gow2_linux_vblank(PS2Runtime &runtime, bool latched) {
  const auto displayStart = traceFrames ? Clock::now() : Clock::time_point{};
  if (traceFrames) latchTime += displayStart - waitEnd;
  requests += latched;
  uint32_t w, h;
  if (latched && runtime.gs().copyLatchedHostPresentationFrame(pixels, w, h)) {
    bool resized = w != width || h != height;
    if (resized) {
      SDL_DestroyTexture(texture);
      texture = SDL_CreateTexture(renderer, SDL_PIXELFORMAT_RGBA32,
                                  SDL_TEXTUREACCESS_STREAMING, w, h);
      require(texture);
      width = w;
      height = h;
    }
    if (resized || previous != pixels) {
      require(SDL_UpdateTexture(texture, nullptr, pixels.data(), w * 4) == 0);
      SDL_RenderClear(renderer);
      require(SDL_RenderCopy(renderer, texture, nullptr, nullptr) == 0);
      SDL_RenderPresent(renderer);
      if (traceFrames) {
        const auto presented = Clock::now();
        if (lastPresent != Clock::time_point{})
          intervalsUs.push_back(std::chrono::duration_cast<std::chrono::microseconds>(
                                    presented - lastPresent).count());
        lastPresent = presented;
      }
      darkCenter = centerIsDark(pixels, w, h);
      previous.swap(pixels);
      ++changed;
    }
    ++submitted;
  }
  darkFields += darkCenter;
  const auto now = Clock::now();
  if (traceFrames) displayTime += now - displayStart;
  const double seconds = std::chrono::duration<double>(now - sample).count();
  if (seconds >= 5) {
    const auto tick = runtime.memory().gs().vsyncTick.load();
    std::fprintf(stderr,
                 "Wayland sample %.3fs changed=%u submitted=%u requests=%u "
                 "guest_fields=%llu size=%ux%u\n",
                 seconds, changed, submitted, requests,
                 (unsigned long long)(tick - lastTick), width, height);
#ifdef GOW2_THREADED_GS
    uint64_t vif, gs, wait;
    GradiusGraphics::takePerfUs(vif, gs, wait);
    std::fprintf(stderr, "Worker timing vif=%.1fms gs=%.1fms ee_wait=%.1fms\n",
                 vif / 1000., gs / 1000., wait / 1000.);
#endif
    std::fprintf(stderr, "Game timing updates=%u flips=%u seconds=%.6f dark_fields=%u\n",
                 updates, flips, gameSeconds, darkFields);
    if (traceFrames) {
      // These are consecutive main-thread stages. The drain is also
      // included in Worker timing's EE wait measurement.
      auto ms = [](Clock::duration d) {
        return std::chrono::duration<double, std::milli>(d).count();
      };
      std::fprintf(stderr, "Scanout ms drain=%.3f latch=%.3f display=%.3f\n",
                   ms(drainTime), ms(latchTime), ms(displayTime));
      drainTime = latchTime = displayTime = {};
      // Keep the previous timestamp across windows. A long pause belongs
      // to the window in which the next changed image is presented.
      std::string line = "Present intervals_us";
      for (auto us : intervalsUs) line += " " + std::to_string(us);
      std::fprintf(stderr, "%s\n", line.c_str());
      intervalsUs.clear();
    }
    darkFields = 0;
    updates = flips = 0;
    gameSeconds = 0;
    changed = submitted = requests = 0;
    lastTick = tick;
    sample = now;
  }
}
