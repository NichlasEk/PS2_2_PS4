#include <algorithm>
#include <cstdlib>
// Linux playback of the checked US disc's INTROHUD program stream.
#include <SDL2/SDL.h>
extern "C" {
#include <libavcodec/avcodec.h>
}
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <memory>
#include <stdexcept>
#include <vector>

class PS2Runtime;
extern std::atomic<uint64_t> gradius_pad_state;
void gow2_linux_input(PS2Runtime &);

namespace {
using Bytes = std::vector<uint8_t>;
void check(bool valid, const char *what) {
  if (!valid)
    throw std::runtime_error(what);
}

uint32_t word(const uint8_t *p) {
  uint32_t v;
  std::memcpy(&v, p, 4);
  return v;
}

// Remove the PES wrappers in place. The private audio identifier is repeated
// at each packet, even when it splits a pair of interleaved channel blocks.
size_t demux(Bytes &video, Bytes &audio) {
  size_t pos = 0, used = 0;
  while (pos + 4 <= video.size()) {
    const auto *p = video.data() + pos;
    const size_t left = video.size() - pos;
    check(!p[0] && !p[1] && p[2] == 1, "invalid PSS start code");
    if (p[3] == 0xb9)
      break;
    if (p[3] == 0xba) {
      check(left >= 14, "short MPEG pack");
      pos += 14 + (p[13] & 7);
      continue;
    }
    check(left >= 6, "short PES header");
    const size_t end = 6 + (p[4] << 8) + p[5];
    check(end <= left, "short PES packet");
    if (p[3] == 0xe0 || p[3] == 0xbd) {
      check(end >= 9, "missing PES payload");
      size_t start = 9 + p[8];
      check(start <= end, "invalid PES payload");
      if (p[3] == 0xe0) {
        std::memmove(video.data() + used, p + start, end - start);
        used += end - start;
      } else {
        check(start + 4 <= end && word(p + start) == 0xa1ff,
              "unknown audio stream");
        audio.insert(audio.end(), p + start + 4, p + end);
      }
    }
    pos += end;
  }
  check(pos + 4 == video.size() && used && audio.size() >= 40,
        "incomplete PSS");
  const auto *a = audio.data();
  check(!std::memcmp(a, "SShd", 4) && word(a + 4) == 24 && word(a + 8) == 16 &&
            word(a + 12) == 48000 && word(a + 16) == 2 && word(a + 20) == 32 &&
            !std::memcmp(a + 32, "SSbd", 4) &&
            word(a + 36) == audio.size() - 40 && (audio.size() - 40) % 64 == 0,
        "unexpected ADPCM format");
  video.resize(used);
  video.resize(used + AV_INPUT_BUFFER_PADDING_SIZE, 0);
  return used;
}

struct Decoder {
  AVCodecContext *ctx = nullptr;
  AVFrame *frame = av_frame_alloc();
  AVPacket *packet = av_packet_alloc();
  ~Decoder() {
    avcodec_free_context(&ctx);
    av_frame_free(&frame);
    av_packet_free(&packet);
  }
  void open(AVCodecID id) {
    const auto *codec = avcodec_find_decoder(id);
    check(codec && frame && packet, "codec unavailable");
    ctx = avcodec_alloc_context3(codec);
    check(ctx, "cannot allocate codec");
    if (id == AV_CODEC_ID_ADPCM_PSX) {
      av_channel_layout_default(&ctx->ch_layout, 2);
      ctx->sample_rate = 48000;
      ctx->block_align = 64;
    }
    check(avcodec_open2(ctx, codec, nullptr) >= 0, "cannot open codec");
  }
};

struct Sound {
  SDL_AudioDeviceID device = 0;
  ~Sound() {
    if (device)
      SDL_CloseAudioDevice(device);
  }
  void prepare(const Bytes &src) {
    Decoder d;
    d.open(AV_CODEC_ID_ADPCM_PSX);
    std::vector<int16_t> pcm;
    pcm.reserve((src.size() - 40) / 64 * 112);
    for (size_t i = 40; i < src.size();) {
      const int n = int(std::min<size_t>(src.size() - i, 8192));
      check(av_new_packet(d.packet, n) >= 0, "ADPCM allocation");
      std::memcpy(d.packet->data, src.data() + i, n);
      check(avcodec_send_packet(d.ctx, d.packet) >= 0, "ADPCM input");
      av_packet_unref(d.packet);
      int ret;
      while ((ret = avcodec_receive_frame(d.ctx, d.frame)) >= 0) {
        check(d.frame->format == AV_SAMPLE_FMT_S16P &&
                  d.frame->ch_layout.nb_channels == 2,
              "unexpected channel layout");
        auto l = reinterpret_cast<int16_t *>(d.frame->data[0]);
        auto r = reinterpret_cast<int16_t *>(d.frame->data[1]);
        for (int j = 0; j < d.frame->nb_samples; ++j) {
          pcm.push_back(l[j]);
          pcm.push_back(r[j]);
        }
      }
      check(ret == AVERROR(EAGAIN), "ADPCM decoding");
      i += n;
    }
    check(pcm.size() == (src.size() - 40) / 64 * 112,
          "ADPCM duration mismatch");
    SDL_AudioSpec want{};
    want.freq = 48000;
    want.channels = 2;
    want.format = AUDIO_S16SYS;
    want.samples = 1024;
    if (SDL_WasInit(SDL_INIT_AUDIO) || SDL_InitSubSystem(SDL_INIT_AUDIO) == 0)
      device = SDL_OpenAudioDevice(nullptr, 0, &want, nullptr, 0);
    if (!device ||
        SDL_QueueAudio(device, pcm.data(), Uint32(pcm.size() * 2)) < 0)
      std::fprintf(stderr, "Intro audio unavailable: %s\n", SDL_GetError());
    else
      std::fprintf(stderr, "Intro audio: %zu stereo samples at 48000 Hz (%s)\n",
                   pcm.size() / 2, SDL_GetCurrentAudioDriver());
  }
};
} // namespace

void gow2_play_intro(PS2Runtime &runtime, SDL_Renderer *renderer,
                     Bytes &video) {
  Bytes audio;
  const size_t length = demux(video, audio);
  Sound sound;
  if (!std::getenv("GOW2_MUTE"))
    sound.prepare(audio);
  Decoder d;
  d.open(AV_CODEC_ID_MPEG2VIDEO);
  std::unique_ptr<AVCodecParserContext, decltype(&av_parser_close)> parser(
      av_parser_init(AV_CODEC_ID_MPEG2VIDEO), av_parser_close);
  check(bool(parser), "MPEG parser unavailable");
  std::unique_ptr<SDL_Texture, decltype(&SDL_DestroyTexture)> texture(
      SDL_CreateTexture(renderer, SDL_PIXELFORMAT_IYUV,
                        SDL_TEXTUREACCESS_STREAMING, 640, 448),
      SDL_DestroyTexture);
  check(bool(texture), SDL_GetError());
  using Clock = std::chrono::steady_clock;
  const auto start = Clock::now();
  if (sound.device)
    SDL_PauseAudioDevice(sound.device, 0);
  size_t pos = 0;
  unsigned frames = 0;
  bool armed = false, skip = false;
  while (!skip) {
    auto *pkt = d.packet;
    const int n = av_parser_parse2(parser.get(), d.ctx, &pkt->data, &pkt->size,
                                   video.data() + pos, int(length - pos),
                                   AV_NOPTS_VALUE, AV_NOPTS_VALUE, 0);
    check(n >= 0 && (n || pkt->size || pos == length), "MPEG parser stalled");
    pos += n;
    const bool drain = pos == length && !pkt->size;
    if (!drain && !pkt->size)
      continue;
    check(avcodec_send_packet(d.ctx, drain ? nullptr : pkt) >= 0,
          "MPEG video input");
    int ret;
    while ((ret = avcodec_receive_frame(d.ctx, d.frame)) >= 0) {
      auto *f = d.frame;
      check(f->width == 640 && f->height == 448 &&
                f->format == AV_PIX_FMT_YUV420P,
            "unexpected video format");
      const auto deadline =
          start + std::chrono::microseconds(int64_t(frames) * 1001000 / 30);
      do {
        gow2_linux_input(runtime);
        const bool down =
            !(gradius_pad_state.load(std::memory_order_acquire) & 8u);
        if (down && armed) {
          skip = true;
          break;
        }
        armed = !down;
        if (Clock::now() >= deadline)
          break;
        SDL_Delay(2);
      } while (true);
      if (skip)
        break;
      check(SDL_UpdateYUVTexture(texture.get(), nullptr, f->data[0],
                                 f->linesize[0], f->data[1], f->linesize[1],
                                 f->data[2], f->linesize[2]) == 0,
            "YUV upload");
      SDL_RenderClear(renderer);
      check(SDL_RenderCopy(renderer, texture.get(), nullptr, nullptr) == 0,
            "intro rendering");
      SDL_RenderPresent(renderer);
      ++frames;
    }
    if (skip)
      break;
    check(ret == AVERROR(EAGAIN) || ret == AVERROR_EOF, "MPEG video decoding");
    if (drain)
      break;
  }
  std::fprintf(stderr, "Intro %s: %u frames in %.3fs, queued PCM bytes=%u\n",
               skip ? "skipped" : "complete", frames,
               std::chrono::duration<double>(Clock::now() - start).count(),
               sound.device ? SDL_GetQueuedAudioSize(sound.device) : 0u);
}
