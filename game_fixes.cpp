// The Amazing Spider-Man: game-specific host code.
//
// Every address belongs to default.xex 0.0.0.6 (title 415608B5, media 63461509),
// as pinned in disc-manifest.json.

#include "amazingspiderman_pch.h"

#include <sched.h>
#include <time.h>

#include <chrono>
#include <cstdint>
#include <cstring>
#include <unordered_map>

#include <rex/logging/log_category.h>

namespace {

uint32_t LoadWord(const uint8_t* base, uint32_t address) {
  uint32_t value;
  std::memcpy(&value, base + address, sizeof(value));
  return __builtin_bswap32(value);
}

}  // namespace

// The XDK Direct3D library waits for the GPU (ring buffer space, fences) in loops that call
// sub_827DCD98 with a wait record its callers set up (+0 device, +4 reason, +20 start timebase).
// It pauses with 32 db16cyc instructions, checks for a GPU hang, and returns 1 to keep waiting.
// The pause translates to nothing, so a waiting thread would spin a whole core. A check that says
// "keep waiting" yields during the first millisecond of a wait, so short waits end as soon as the
// GPU catches up, and sleeps 0.1 ms at a time after that.
REX_EXTERN(__imp__sub_827DCD98);
REX_HOOK_RAW(sub_827DCD98) {
  using Clock = std::chrono::steady_clock;
  thread_local uint32_t wait_record = 0;
  thread_local uint32_t wait_started_tb = 0;
  thread_local Clock::time_point wait_started;
  const uint32_t record = ctx.r3.u32;
  __imp__sub_827DCD98(ctx, base);
  if (ctx.r3.u32 == 0) {
    return;
  }
  const uint32_t started_tb = LoadWord(base, record + 20);
  const auto now = Clock::now();
  if (record != wait_record || started_tb != wait_started_tb) {
    wait_record = record;
    wait_started_tb = started_tb;
    wait_started = now;
  }
  if (now - wait_started < std::chrono::milliseconds(1)) {
    sched_yield();
  } else {
    const timespec pause = {0, 100000};
    nanosleep(&pause, nullptr);
  }
}

// Sounds that never end. The game's audio engine (Wwise) ends a sound once it has received as many
// samples as the sound's header names: 512 for each XMA frame. The runtime's decoder holds back the
// last 320 samples of a frame until the next frame arrives, so every sound comes out one frame
// short, and when its data is used up the missing frame never comes. The engine then waits for
// good: each finished sound kept its decoder, and the narration on the first loading screen never
// reported its end, which left New Game on that screen for ever.
//
// A source (bank sounds: vtable 820540F8, streamed sounds: sub_82AD8D08) holds its total samples at
// +16, the samples received at +20 and the loops left, with this one, at +48. Its XMAPlayback
// object is at +52 (bank) or +84 (streamed). While that object is locked, its first stream holds a
// copy of the decoder's context at +0 and the address of the output ring at +68.
namespace {

constexpr uint32_t kFrameSamples = 512;
constexpr uint32_t kBlockBytes = 256;

struct Stall {
  uint32_t received;
  uint32_t polls;
};

// Adds the frame the decoder kept, as silence, when a source has used up its data and is short.
// more_data: whether a streamed source still has data to hand to the decoder.
void AddHeldFrame(uint8_t* base, uint32_t source, uint32_t playback, bool more_data) {
  const uint32_t total = REX_LOAD_U32(source + 16);
  const uint32_t received = REX_LOAD_U32(source + 20);
  if (REX_LOAD_U16(source + 48) != 1 || received >= total) {
    return;
  }
  const uint32_t stream = REX_LOAD_U32(playback + 8);
  const uint32_t word0 = REX_LOAD_U32(stream);
  const uint32_t word1 = REX_LOAD_U32(stream + 4);
  const uint32_t read = REX_LOAD_U32(stream + 36) & 31;
  uint32_t write = word0 >> 27;
  const bool has_input = (word0 >> 20 & 3) != 0;
  const bool ring_empty = read == write && (word1 >> 31) != 0;
  if (has_input || !ring_empty) {
    return;
  }

  // One frame short is the decoder's normal ending. A larger gap (a frame the decoder rejected)
  // is filled only after the sound has stood still for a while. Only the audio thread comes here.
  const uint32_t missing = total - received;
  if (missing > kFrameSamples) {
    static std::unordered_map<uint32_t, Stall> stalls;
    Stall& stall = stalls[source];
    if (stall.received != received) {
      stall = {received, 0};
    }
    if (more_data || ++stall.polls < 16) {
      return;
    }
    static uint32_t reported = 0;
    if (reported++ < 20) {
      REXLOG_WARN(
          "Sound {:08X} stopped {} samples before its end; filled with silence ({} received, "
          "context {:08X} {:08X} {:08X} {:08X} {:08X} {:08X})",
          source, missing, received, word0, word1, REX_LOAD_U32(stream + 8),
          REX_LOAD_U32(stream + 12), REX_LOAD_U32(stream + 16), REX_LOAD_U32(stream + 20));
    }
  }

  const uint32_t blocks = word0 >> 22 & 31;
  const uint32_t frame_blocks = 4u << (word1 >> 29 & 1);
  if (blocks <= frame_blocks) {
    return;
  }
  const uint32_t ring = REX_LOAD_U32(stream + 68);
  for (uint32_t i = 0; i < frame_blocks; ++i) {
    for (uint32_t byte = 0; byte < kBlockBytes; byte += 4) {
      REX_STORE_U32(ring + write * kBlockBytes + byte, 0);
    }
    write = (write + 1) % blocks;
  }
  REX_STORE_U32(stream, (word0 & 0x07FFFFFF) | write << 27);
}

thread_local uint32_t g_streamed_source = 0;

}  // namespace

// Bank sounds: counts the samples that are ready, called with the decoder locked.
REX_EXTERN(__imp__sub_82AD7AA8);
REX_HOOK_RAW(sub_82AD7AA8) {
  const uint32_t source = ctx.r3.u32;
  AddHeldFrame(base, source, REX_LOAD_U32(source + 52), false);
  __imp__sub_82AD7AA8(ctx, base);
}

// Streamed sounds: sub_82AD8D08 locks the decoder and then takes samples with
// XMAPlaybackConsumeDecodedData (sub_82B026D0) directly.
REX_EXTERN(__imp__sub_82AD8D08);
REX_HOOK_RAW(sub_82AD8D08) {
  g_streamed_source = ctx.r3.u32;
  __imp__sub_82AD8D08(ctx, base);
  g_streamed_source = 0;
}

REX_EXTERN(__imp__sub_82B026D0);
REX_HOOK_RAW(sub_82B026D0) {
  if (const uint32_t source = g_streamed_source; source != 0) {
    g_streamed_source = 0;
    const uint32_t playback = ctx.r3.u32;
    if (playback == REX_LOAD_U32(source + 84)) {
      // Bit 7 of +82: the whole file has been read. +116 and +120: buffers the decoder still has.
      const bool more_data = (REX_LOAD_U8(source + 82) & 0x80) == 0;
      AddHeldFrame(base, source, playback, more_data);
    }
  }
  __imp__sub_82B026D0(ctx, base);
}
