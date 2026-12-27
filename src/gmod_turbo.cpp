// Garry's Mod: the shader API's search for repeated state transitions
// (shaderapidx9_orig.dll, CTransitionTable). For each pair of render state
// snapshots it makes the list of operations between them, then looks for the
// same bytes in every list made before, one after the other: quadratic in the
// materials loaded. That this is worth going after comes from gmod-turbo
// (https://github.com/slpkbt/gmod-turbo, MIT: deps/gmod-turbo/LICENSE). It
// skips the search; every list is then stored, and a list's place is a 24-bit
// offset, which enough materials overflow (the shader API only warns, and uses
// the wrong list). Here the search becomes a hash lookup of whole lists. What
// it does not find is a list that is part of a longer one; past kCrowded bytes
// the full search is done for those too. gm_construct: 124,000 lists, 610 ms
// of searching before, 12 ms so.
//
// OPENREMIX_PROXY_TRANSITIONS=0 leaves the code alone, 2 runs the shader API's
// own search in its place, timed (to compare).
//
// Also from gmod-turbo, tried and left out (dev/lua/openremix_bench.lua, a
// 16-core CPU): 8 workers in the engine's thread pool instead of 3 (-threads)
// were no faster, and doing Lua's garbage collection in slices each frame made
// frames slower.
#include "gmod_turbo.h"

#include "diag.h"
#include "gmod_build.h"
#include "pe_module.h"

#include <cstdint>
#include <cstring>
#include <mutex>
#include <unordered_map>

namespace proxy::gmod_turbo {
namespace {

int64_t ticks() {
  LARGE_INTEGER now;
  QueryPerformanceCounter(&now);
  return now.QuadPart;
}
double milliseconds(int64_t count) {
  static const double perMs = [] {
    LARGE_INTEGER frequency;
    QueryPerformanceFrequency(&frequency);
    return double(frequency.QuadPart) / 1000;
  }();
  return double(count) / perMs;
}

// ---- State transitions ----

constexpr uint32_t kNotFound = 0xFFFFFF; // what the shader API calls an invalid offset
constexpr uint32_t kCrowded = 8u << 20;  // half of what 24 bits address
struct Transitions {
  std::mutex lock;
  const uint8_t *table = nullptr;
  uint32_t end = 0; // where the last list looked up began
  std::unordered_map<uint64_t, uint32_t> lists; // hash of a list -> its offset
  uint64_t searches = 0, found = 0, crowded = 0;
  int64_t time = 0;
} g_transitions;
int g_transitionsMode = 0;
const char *g_transitionsState = "not tried";

template <typename T> T field(const uint8_t *object, size_t offset) {
  T value;
  std::memcpy(&value, object + offset, sizeof(T));
  return value;
}

// The shader API's own search: its lists (offset in the low 24 bits, count
// above), longest first; the first place in one of them with these bytes.
uint32_t searchAll(const uint8_t *table, const uint8_t *ops, uint32_t first, uint32_t count) {
  const auto *lists = field<const uint32_t *>(table, 0x290);
  const int n = field<int>(table, 0x2A0);
  for (int i = 0; i < n; ++i) {
    const uint32_t length = lists[i] >> 24, begin = lists[i] & kNotFound;
    if (length < count)
      break;
    for (uint32_t at = begin; at <= begin + length - count; ++at)
      if (ops[at] == ops[first] && std::memcmp(ops + at, ops + first, count) == 0)
        return at;
  }
  return kNotFound;
}

uint64_t hashOf(const uint8_t *bytes, uint32_t count) {
  uint64_t h = 14695981039346656037ull ^ count;
  for (uint32_t i = 0; i < count; ++i)
    h = (h ^ bytes[i]) * 1099511628211ull;
  return h;
}

// Called from CTransitionTable's code: the offset of a list like the `count`
// operations just appended at `first`, or kNotFound (they are then kept).
uint32_t findTransition(const uint8_t *table, uint32_t first, uint32_t count) {
  Transitions &t = g_transitions;
  std::lock_guard<std::mutex> guard(t.lock);
  const int64_t began = ticks();
  const auto *ops = field<const uint8_t *>(table, 0x2C0);
  uint32_t at = kNotFound;
  ++t.searches;
  if (g_transitionsMode == 2) {
    at = searchAll(table, ops, first, count);
  } else {
    // The table was emptied (the snapshots are made again), or is another.
    if (table != t.table || first < t.end)
      t.lists.clear();
    t.table = table;
    t.end = first;
    uint32_t &known = t.lists.try_emplace(hashOf(ops + first, count), kNotFound).first->second;
    // Compared, so neither a hash collision nor a stale entry is ever used.
    if (known <= first && first - known >= count && std::memcmp(ops + known, ops + first, count) == 0)
      at = known;
    if (at == kNotFound && first > kCrowded) {
      ++t.crowded;
      at = searchAll(table, ops, first, count);
    }
    known = at != kNotFound ? at : first;
  }
  t.found += at != kNotFound;
  t.time += ticks() - began;
  return at;
}

} // namespace

void installTransitions(HMODULE shaderApi) {
  g_transitionsMode = int(pe::envFloat("TRANSITIONS", 1));
  if (g_transitionsMode <= 0) {
    g_transitionsState = "off";
    return;
  }
  const gmod_build::Transitions &found = gmod_build::transitions(shaderApi);
  g_transitionsState = found.failure;
  if (!found.failure) {
    // mov rcx,rsi (table); mov edx,r13d (first); movzx r8d,di (count); mov
    // rax,findTransition; call rax; mov ebx,eax; jmp `result`, which reads the
    // offset from ebx, not found included. What it overwrites is reached from
    // `search` alone; the search made calls too, so no volatile register is
    // live and the stack has the callee's home space.
    uint8_t code[] = {0x48, 0x8B, 0xCE, 0x41, 0x8B, 0xD5, 0x44, 0x0F, 0xB7, 0xC7, 0x48, 0xB8, 0, 0, 0,
                      0,    0,    0,    0,    0,    0xFF, 0xD0, 0x8B, 0xD8, 0xE9, 0,    0,    0,    0};
    const auto function = reinterpret_cast<uintptr_t>(&findTransition);
    const auto jump = int32_t(found.result - (found.search + sizeof(code)));
    std::memcpy(code + 12, &function, 8);
    std::memcpy(code + 25, &jump, 4);
    g_transitionsState = pe::writeCode(found.module.at<void>(found.search), code, sizeof(code))
                             ? (g_transitionsMode == 2 ? "the shader API's search, timed" : "hashed")
                             : "the code could not be written";
  }
  diag::stage("gmod_turbo: state transitions: %s", g_transitionsState);
}

void dumpStatistics(FILE *out) {
  Transitions &t = g_transitions;
  std::lock_guard<std::mutex> guard(t.lock);
  fprintf(out, "== State transitions (gmod_turbo): %s; %llu lists, %llu found, %.1f ms, operations %.2f of 16 MiB, full searches %llu\n",
          g_transitionsState, static_cast<unsigned long long>(t.searches), static_cast<unsigned long long>(t.found),
          milliseconds(t.time), t.end / 1048576.0, static_cast<unsigned long long>(t.crowded));
}

} // namespace proxy::gmod_turbo
