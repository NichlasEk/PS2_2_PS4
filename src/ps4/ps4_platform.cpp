#include "raylib.h"
#include "movie_player.h"

#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <orbis/AudioOut.h>
#include <orbis/Pad.h>
#include <orbis/UserService.h>
#include <orbis/libkernel.h>
#include <pthread.h>
#include <vector>

namespace {
// --- PS4 libScePad state ---
bool g_padInited = false;
int32_t g_padHandle = -1;
OrbisPadData g_padData{};
uint64_t g_lastPadPollUs = 0;
uint64_t g_padStartUs = 0;

struct AutoInputEvent {
  uint64_t startMs;
  uint64_t endMs;
  uint32_t mask;
};
std::vector<AutoInputEvent> g_autoInputs;

uint64_t nowUs() {
  return sceKernelGetProcessTime();
}

void ensurePadInit() {
  if (g_padInited)
    return;
  g_padInited = true;
  g_padStartUs = nowUs();
  sceUserServiceInitialize(nullptr);
  int32_t userId = -1;
  if (sceUserServiceGetInitialUser(&userId) < 0)
    userId = 0x10000000;
  scePadInit();
  g_padHandle = scePadOpen(userId, ORBIS_PAD_PORT_TYPE_STANDARD, 0, nullptr);
  if (FILE *f = std::fopen("/data/gradius-v-autopilot.txt", "r")) {
    unsigned long long s = 0, e = 0;
    unsigned int m = 0;
    while (std::fscanf(f, "%llu %llu %x", &s, &e, &m) == 3) {
      g_autoInputs.push_back({s, e, m});
    }
    std::fclose(f);
  }
}

void pollPadIfNeeded() {
  ensurePadInit();
  const uint64_t t = nowUs();
  if (t - g_lastPadPollUs < 2000ull)
    return;
  g_lastPadPollUs = t;
  if (g_padHandle >= 0 && scePadReadState(g_padHandle, &g_padData) == 0 && g_padData.connected) {
    if (g_padData.leftStick.x == 0 && g_padData.leftStick.y == 0 &&
        g_padData.rightStick.x == 0 && g_padData.rightStick.y == 0) {
      g_padData.leftStick.x = g_padData.leftStick.y = 0x80;
      g_padData.rightStick.x = g_padData.rightStick.y = 0x80;
    }
  } else {
    std::memset(&g_padData, 0, sizeof(g_padData));
    g_padData.leftStick.x = g_padData.leftStick.y = 0x80;
    g_padData.rightStick.x = g_padData.rightStick.y = 0x80;
  }
  if (!g_autoInputs.empty()) {
    const uint64_t elapsedMs = (t - g_padStartUs) / 1000ull;
    uint32_t autoMask = 0;
    for (const auto &ev : g_autoInputs) {
      if (elapsedMs >= ev.startMs && elapsedMs < ev.endMs) {
        autoMask |= ev.mask;
      }
    }
    static uint32_t lastAutoMask = 0;
    if (autoMask != lastAutoMask) {
      lastAutoMask = autoMask;
      std::fprintf(stderr, "PS4 PAD autopilot mask=0x%04x at %llums\n",
                   autoMask, (unsigned long long)elapsedMs);
    }
    g_padData.buttons |= autoMask;
  }
}

// --- PS4 libSceAudioOut state ---
constexpr uint32_t kAudioGrain = 256u;
bool g_audioDeviceReady = false;
int32_t g_audioPort = -1;
std::atomic<bool> g_audioRunning{false};
std::atomic<AudioCallback> g_audioCb{nullptr};
pthread_t g_audioThread{};
bool g_audioThreadStarted = false;

void *audioThreadProc(void *) {
  {
    using SetAffFn = int32_t (*)(OrbisPthread, uint64_t);
    reinterpret_cast<SetAffFn>(scePthreadSetaffinity)(scePthreadSelf(), 1ull << 5u);
  }
  alignas(16) int16_t pcm[kAudioGrain * 2u];
  while (g_audioRunning.load(std::memory_order_acquire)) {
    AudioCallback cb = g_audioCb.load(std::memory_order_acquire);
    if (!readOpeningMovieAudio(pcm, kAudioGrain)) {
      if (cb) {
        cb(pcm, kAudioGrain);
      } else {
        std::memset(pcm, 0, sizeof(pcm));
      }
    }
    if (g_audioPort >= 0) {
      sceAudioOutOutput(g_audioPort, pcm);
    } else {
      sceKernelUsleep(5000);
    }
  }
  return nullptr;
}
} // namespace

extern "C" {

void SetConfigFlags(unsigned int) {}
void InitWindow(int, int, const char *) { ensurePadInit(); }
void CloseWindow(void) {}
bool WindowShouldClose(void) { return false; }
bool IsWindowReady(void) { return true; }
void SetWindowTitle(const char *) {}
void SetTargetFPS(int) {}
int GetScreenWidth(void) { return 1280; }
int GetScreenHeight(void) { return 720; }
void BeginDrawing(void) {}
void EndDrawing(void) {}
void ClearBackground(Color) {}
void DrawRectangle(int, int, int, int, Color) {}
void DrawText(const char *, int, int, int, Color) {}
Image GenImageColor(int w, int h, Color) { return Image{nullptr, w, h, 1, PIXELFORMAT_UNCOMPRESSED_R8G8B8A8}; }
void UnloadImage(Image) {}
Texture2D LoadTextureFromImage(Image img) { return Texture2D{0, img.width, img.height, 1, img.format}; }
void UpdateTexture(Texture2D, const void *) {}
void UnloadTexture(Texture2D) {}
void DrawTexturePro(Texture2D, Rectangle, Rectangle, Vector2, float, Color) {}

bool IsKeyDown(int) { return false; }
bool IsKeyPressed(int) { return false; }

bool IsGamepadAvailable(int gamepad) {
  if (gamepad != 0)
    return false;
  pollPadIfNeeded();
  return g_padHandle >= 0 || !g_autoInputs.empty();
}

bool IsGamepadButtonDown(int gamepad, int button) {
  if (gamepad != 0)
    return false;
  pollPadIfNeeded();
  if (g_padHandle < 0 && g_autoInputs.empty())
    return false;
  const uint32_t b = g_padData.buttons;
  switch (button) {
  case GAMEPAD_BUTTON_LEFT_FACE_UP:    return (b & ORBIS_PAD_BUTTON_UP) != 0u;
  case GAMEPAD_BUTTON_LEFT_FACE_RIGHT: return (b & ORBIS_PAD_BUTTON_RIGHT) != 0u;
  case GAMEPAD_BUTTON_LEFT_FACE_DOWN:  return (b & ORBIS_PAD_BUTTON_DOWN) != 0u;
  case GAMEPAD_BUTTON_LEFT_FACE_LEFT:  return (b & ORBIS_PAD_BUTTON_LEFT) != 0u;
  case GAMEPAD_BUTTON_RIGHT_FACE_UP:   return (b & ORBIS_PAD_BUTTON_TRIANGLE) != 0u;
  case GAMEPAD_BUTTON_RIGHT_FACE_RIGHT:return (b & ORBIS_PAD_BUTTON_CIRCLE) != 0u;
  case GAMEPAD_BUTTON_RIGHT_FACE_DOWN: return (b & ORBIS_PAD_BUTTON_CROSS) != 0u;
  case GAMEPAD_BUTTON_RIGHT_FACE_LEFT: return (b & ORBIS_PAD_BUTTON_SQUARE) != 0u;
  case GAMEPAD_BUTTON_LEFT_TRIGGER_1:  return (b & ORBIS_PAD_BUTTON_L1) != 0u;
  case GAMEPAD_BUTTON_LEFT_TRIGGER_2:  return (b & ORBIS_PAD_BUTTON_L2) != 0u;
  case GAMEPAD_BUTTON_RIGHT_TRIGGER_1: return (b & ORBIS_PAD_BUTTON_R1) != 0u;
  case GAMEPAD_BUTTON_RIGHT_TRIGGER_2: return (b & ORBIS_PAD_BUTTON_R2) != 0u;
  case GAMEPAD_BUTTON_MIDDLE_LEFT:     return (b & ORBIS_PAD_BUTTON_TOUCH_PAD) != 0u;
  case GAMEPAD_BUTTON_MIDDLE_RIGHT:    return (b & ORBIS_PAD_BUTTON_OPTIONS) != 0u;
  case GAMEPAD_BUTTON_LEFT_THUMB:      return (b & ORBIS_PAD_BUTTON_L3) != 0u;
  case GAMEPAD_BUTTON_RIGHT_THUMB:     return (b & ORBIS_PAD_BUTTON_R3) != 0u;
  default: return false;
  }
}

float GetGamepadAxisMovement(int gamepad, int axis) {
  if (gamepad != 0)
    return 0.0f;
  pollPadIfNeeded();
  if (g_padHandle < 0)
    return 0.0f;
  auto norm = [](uint8_t v) -> float { return (static_cast<float>(v) - 127.5f) / 127.5f; };
  switch (axis) {
  case GAMEPAD_AXIS_LEFT_X:  return norm(g_padData.leftStick.x);
  case GAMEPAD_AXIS_LEFT_Y:  return norm(g_padData.leftStick.y);
  case GAMEPAD_AXIS_RIGHT_X: return norm(g_padData.rightStick.x);
  case GAMEPAD_AXIS_RIGHT_Y: return norm(g_padData.rightStick.y);
  default: return 0.0f;
  }
}

void InitAudioDevice(void) {
  if (g_audioDeviceReady)
    return;
  sceUserServiceInitialize(nullptr);
  int32_t userId = -1;
  if (sceUserServiceGetInitialUser(&userId) < 0)
    userId = ORBIS_USER_SERVICE_USER_ID_SYSTEM;
  sceAudioOutInit();
  g_audioPort = sceAudioOutOpen(userId, ORBIS_AUDIO_OUT_PORT_TYPE_MAIN, 0,
                                kAudioGrain, 48000u,
                                ORBIS_AUDIO_OUT_PARAM_FORMAT_S16_STEREO);
  if (g_audioPort < 0 && userId != ORBIS_USER_SERVICE_USER_ID_SYSTEM) {
    g_audioPort = sceAudioOutOpen(ORBIS_USER_SERVICE_USER_ID_SYSTEM,
                                  ORBIS_AUDIO_OUT_PORT_TYPE_MAIN, 0,
                                  kAudioGrain, 48000u,
                                  ORBIS_AUDIO_OUT_PARAM_FORMAT_S16_STEREO);
  }
  std::fprintf(stderr, "PS4 AudioOut init userId=0x%x port=%d\n",
               static_cast<unsigned>(userId), g_audioPort);
  if (g_audioPort >= 0) {
    int32_t vols[8] = {0x8000, 0x8000, 0x8000, 0x8000, 0x8000, 0x8000, 0x8000, 0x8000};
    sceAudioOutSetVolume(g_audioPort, 0x3, vols);
    g_audioDeviceReady = true;
  }
}

void CloseAudioDevice(void) {
  if (g_audioThreadStarted) {
    g_audioRunning.store(false, std::memory_order_release);
    pthread_join(g_audioThread, nullptr);
    g_audioThreadStarted = false;
  }
  if (g_audioPort >= 0) {
    sceAudioOutClose(g_audioPort);
    g_audioPort = -1;
  }
  g_audioDeviceReady = false;
}

bool IsAudioDeviceReady(void) { return g_audioDeviceReady; }

AudioStream LoadAudioStream(unsigned int sampleRate, unsigned int sampleSize, unsigned int channels) {
  AudioStream s{};
  if (g_audioDeviceReady) {
    s.buffer = reinterpret_cast<void *>(1);
    s.sampleRate = sampleRate;
    s.sampleSize = sampleSize;
    s.channels = channels;
  }
  return s;
}

bool IsAudioStreamValid(AudioStream stream) { return stream.buffer != nullptr; }

void SetAudioStreamCallback(AudioStream, AudioCallback callback) {
  g_audioCb.store(callback, std::memory_order_release);
}

void PlayAudioStream(AudioStream) {
  if (!g_audioDeviceReady || g_audioThreadStarted)
    return;
  g_audioRunning.store(true, std::memory_order_release);
  if (pthread_create(&g_audioThread, nullptr, audioThreadProc, nullptr) == 0) {
    g_audioThreadStarted = true;
  }
}

void StopAudioStream(AudioStream) {
  if (g_audioThreadStarted) {
    g_audioRunning.store(false, std::memory_order_release);
    pthread_join(g_audioThread, nullptr);
    g_audioThreadStarted = false;
  }
}

void UnloadAudioStream(AudioStream) {
  g_audioCb.store(nullptr, std::memory_order_release);
}

Wave LoadWaveFromMemory(const char *, const unsigned char *, int) { return Wave{}; }
void UnloadWave(Wave) {}
Sound LoadSoundFromWave(Wave) { return Sound{}; }
void UnloadSound(Sound) {}
void PlaySound(Sound) {}
void StopSound(Sound) {}
bool IsSoundPlaying(Sound) { return false; }
void SetSoundPitch(Sound, float) {}
void SetSoundVolume(Sound, float) {}

int __cxa_thread_atexit_impl(void (*)(void *), void *, void *) { return 0; }

} // extern "C"
