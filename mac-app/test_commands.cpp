// Engine commands for the macOS build only; the iOS app does not contain them.
//
// The game's objects talk through messages named by 32-bit hashes. "cmd <text>" in the input script
// (input_script.cpp) queues a command here, which the main thread runs when it next reads the
// controllers, once per frame:
//
//   trace on|off     print each message the engine sends, the first few times it is seen
//   missions         print the stages of every chapter, then the game's own mission list
//   mission <c>.<m>  start a mission of that list, as the level selection screen does; only from
//                    the main menu
//   menu             quit to the main menu
//
// Addresses belong to default.xex 0.0.0.6 (title 415608B5, media 63461509).

#include "amazingspiderman_pch.h"

#include <atomic>
#include <cstdio>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

namespace {
std::mutex g_lock;
std::vector<std::string> g_commands;
std::atomic<bool> g_trace = false;
std::unordered_map<uint64_t, int> g_seen;

bool Readable(uint32_t address) {
  return (address >= 0x40000000 && address < 0x80000000) ||
         (address >= 0x82000000 && address < 0x84000000) ||
         (address >= 0xA0000000 && address < 0xC0000000) || address >= 0xE0000000;
}

void Trace(const char* how, PPCContext& ctx, uint8_t* base) {
  if (!g_trace) return;
  std::lock_guard lock(g_lock);
  int& count = g_seen[(uint64_t{static_cast<uint8_t>(how[0])} << 40) ^ ctx.r5.u32 ^
                      (uint64_t{how[0] == '0' ? 0 : ctx.r4.u32} << 8)];
  if (++count > 3) return;
  std::fprintf(stderr, "message %s lr %08X: %08X %08X %08X %08X %08X", how,
               static_cast<uint32_t>(ctx.lr), ctx.r3.u32, ctx.r4.u32, ctx.r5.u32, ctx.r6.u32,
               ctx.r7.u32);
  for (const uint32_t at : {ctx.r5.u32, ctx.r6.u32}) {
    if (Readable(at) && at % 4 == 0 && (how[0] != '0' || at == ctx.r6.u32)) {
      std::fprintf(stderr, " [%08X %08X %08X %08X]", REX_LOAD_U32(at), REX_LOAD_U32(at + 4),
                   REX_LOAD_U32(at + 8), REX_LOAD_U32(at + 12));
    }
  }
  std::fprintf(stderr, "\n");
}
}  // namespace

void RunEngineCommand(const std::string& text) {
  if (text == "trace on" || text == "trace off") {
    std::lock_guard lock(g_lock);
    g_seen.clear();
    g_trace = text == "trace on";
    return;
  }
  std::lock_guard lock(g_lock);
  g_commands.push_back(text);
}

REX_EXTERN(sub_82389680);  // the level selection screen's "confirm": starts the chosen mission

// Tells the engine that the object now running changed its state. The screen made below is not one.
thread_local bool g_no_screen = false;
REX_EXTERN(__imp__sub_827928D8);
REX_HOOK_RAW(sub_827928D8) {
  if (!g_no_screen) __imp__sub_827928D8(ctx, base);
}

// Loaded data by type 21 and name hash, through the engine's resource interface; 0 when not loaded.
uint32_t FindData(PPCContext& ctx, uint8_t* base, uint32_t hash) {
  const PPCContext saved = ctx;
  ctx.r1.u64 -= 512;
  const uint32_t interface_table = REX_LOAD_U32(0x82F01FFC);
  ctx.r3.u64 = 21;
  ctx.r4.u64 = hash;
  REX_CALL_INDIRECT_FUNC(REX_LOAD_U32(interface_table + 20));
  uint32_t holder = 0;
  if (ctx.r3.s32 != -1) {
    ctx.r4.u64 = 0;
    REX_CALL_INDIRECT_FUNC(REX_LOAD_U32(interface_table + 80));
    holder = ctx.r3.u32;
  }
  ctx = saved;
  return holder;
}

// Starts a mission with the level selection screen's own code, which also clears the checkpoint of
// the stage played before. The screen is made here, on the stack, with only the fields the function
// reads. Its table (hash 4B792E94) has a list of chapters at +12; a chapter has its missions at +16;
// a mission has its stage at +12 and its objective at +16. With `list`, prints the table instead.
void StartMission(PPCContext& ctx, uint8_t* base, bool list, uint32_t want_c, uint32_t want_m) {
  const uint32_t holder = FindData(ctx, base, 0x4B792E94);
  const uint32_t table = holder ? REX_LOAD_U32(holder) : 0;
  if (!table) {
    std::fprintf(stderr, "test command: the mission table is not loaded\n");
    return;
  }
  const auto element = [&](uint32_t at, uint32_t index) {
    const uint32_t data = at + REX_LOAD_U16(at);
    return data + REX_LOAD_U32(data) * index;
  };
  for (uint32_t c = 0; c < REX_LOAD_U16(table + 14); ++c) {
    const uint32_t chapter = element(table + 12, c);
    for (uint32_t m = 0; m < REX_LOAD_U16(chapter + 18); ++m) {
      const uint32_t mission = element(chapter + 16, m);
      const uint32_t id = REX_LOAD_U32(mission + 12);
      const uint32_t objective = REX_LOAD_U32(mission + 16);
      if (list) std::fprintf(stderr, "mission %u.%u: stage %u objective %u\n", c, m, id, objective);
      if (list || c != want_c || m != want_m) continue;
      const PPCContext saved = ctx;
      ctx.r1.u64 -= 1024;
      const uint32_t screen = ctx.r1.u32 + 512;
      for (uint32_t at = 0; at < 256; at += 4) REX_STORE_U32(screen + at, 0);
      REX_STORE_U8(screen + 14, 1);
      REX_STORE_U32(screen + 88, holder);
      REX_STORE_U32(screen + 92, c);
      REX_STORE_U32(screen + 96, m);
      REX_STORE_U32(screen + 108, 0xFFFFFFFF);
      ctx.r3.u64 = screen;
      g_no_screen = true;
      sub_82389680(ctx, base);
      g_no_screen = false;
      ctx = saved;
      std::fprintf(stderr, "test command: mission %u.%u, stage %u\n", c, m, id);
      return;
    }
  }
  if (!list) std::fprintf(stderr, "test command: no mission %u.%u\n", want_c, want_m);
}

REX_EXTERN(sub_82137FD8);  // the story's table: chapters, and the stages of each

// Prints the table as sub_82152ED0 reads it: a list at +12 and its count at +14, in the table and
// in each chapter; a chapter has its number at +20, a stage its ID at +20.
void PrintStages(PPCContext& ctx, uint8_t* base) {
  const PPCContext saved = ctx;
  ctx.r1.u64 -= 512;
  sub_82137FD8(ctx, base);
  const uint32_t holder = ctx.r3.u32;
  ctx = saved;
  const uint32_t table = holder ? REX_LOAD_U32(holder) : 0;
  if (!table) return;
  const auto element = [&](uint32_t owner, uint32_t index) {
    const uint32_t data = owner + 12 + REX_LOAD_U16(owner + 12);
    return data + REX_LOAD_U32(data) * index;
  };
  for (uint32_t c = 0; c < REX_LOAD_U16(table + 14); ++c) {
    const uint32_t chapter = element(table, c);
    std::fprintf(stderr, "chapter %u:", REX_LOAD_U32(chapter + 20));
    for (uint32_t s = 0; s < REX_LOAD_U16(chapter + 14); ++s) {
      std::fprintf(stderr, " %u", REX_LOAD_U32(element(chapter, s) + 20));
    }
    std::fprintf(stderr, "\n");
  }
}

REX_EXTERN(sub_822AC7B8);  // quit to the main menu

// Reads the controllers on the main thread, once per frame.
REX_EXTERN(__imp__sub_827310A0);
REX_HOOK_RAW(sub_827310A0) {
  std::vector<std::string> commands;
  {
    std::lock_guard lock(g_lock);
    commands.swap(g_commands);
  }
  for (const std::string& command : commands) {
    unsigned c = 0, m = 0;
    if (command == "missions") {
      PrintStages(ctx, base);
      StartMission(ctx, base, true, 0, 0);
    } else if (std::sscanf(command.c_str(), "mission %u.%u", &c, &m) == 2) {
      StartMission(ctx, base, false, c, m);
    } else if (command == "menu") {
      const PPCContext saved = ctx;
      ctx.r1.u64 -= 512;
      ctx.r3.u64 = 1;
      sub_822AC7B8(ctx, base);
      ctx = saved;
    } else {
      std::fprintf(stderr, "test command not known: %s\n", command.c_str());
    }
  }
  __imp__sub_827310A0(ctx, base);
}

// The message interface at 0x82CBBC5C. The first entry sends to one object: (object, sender, hash,
// data). The others send to groups of objects, or later.
#define TRACED(address, how)                \
  REX_EXTERN(__imp__sub_##address);         \
  REX_HOOK_RAW(sub_##address) {             \
    Trace(how, ctx, base);                  \
    __imp__sub_##address(ctx, base);        \
  }
TRACED(82792FD0, "0 to-one")
TRACED(827930E8, "1")
TRACED(827933E8, "2")
TRACED(827934F8, "3")
TRACED(82793700, "4")
TRACED(827937E0, "5")
TRACED(82793990, "6")
TRACED(82793A38, "7")
TRACED(82793600, "8")
TRACED(82792878, "9")
