#pragma once
// The runtime's plugin UI (remixapi_imgui_*: a tab of the developer panel and
// an overlay, drawn by callbacks the game registers) across the bridge.
//
// The runtime calls such callbacks in its own process, where the game's code
// is not. So the client (in the game) runs the game's callbacks itself, once a
// frame, against exports of the same names that only record what was called:
// a list of widgets. The host registers callbacks of its own with the runtime
// and replays the latest list there, with the real widgets. What the widgets
// answered (a button was clicked, a value changed, a panel is open, the item
// is hovered) goes back in shared memory (proto::Header::ui), and the client's
// recording exports return it to the game on a later frame: immediate-mode
// UI with its answers a frame or two late.
//
// A widget is told apart by a key the client makes of its kind, its label,
// the ID stack and how many times that came up this frame; the host echoes it.
#include <algorithm>
#include <cstdint>
#include <cstring>
#include <string>
#include <vector>

namespace bridge::uir {

enum Kind : uint8_t {
  Text = 1,       // str
  TextColored,    // f32 x4, str
  TextWrapped,    // str
  Checkbox,       // str, i32 value                      event: v[0] the new value
  OptionCheckbox, // as Checkbox
  InputText,      // str label, str text, u32 size, i32 flags      text event
  BeginChild,     // str, f32 w, f32 h, i32 border, i32 flags       state: open
  EndChild,
  Selectable,     // str, i32 selected, i32 flags, f32 w, f32 h     event: clicked
  Button,         // str, f32 w, f32 h                              event: clicked
  SameLine,       // f32, f32
  Separator,
  Spacing,
  ColorEdit3,     // str, f32 x3                         event: v[0..2]
  DragFloat,      // str, f32 v, f32 speed, f32 min, f32 max, str format   event: v[0]
  SliderFloat,    // str, f32 v, f32 min, f32 max, str format              event: v[0]
  RadioButton,    // str, i32 active                                event: clicked
  PushId,         // i32
  PopId,
  SetTooltip,     // str
  IsItemHovered,  // i32 flags                                      state: hovered
  SetScrollHereY, // f32
  BeginPanel,     // str, i32 defaultOpen                           state: open
  EndPanel,
  AddCircle,      // f32 x, y, radius, u32 colour, i32 segments, f32 thickness
  AddText,        // f32 x, y, u32 colour, str
  IsMouseClicked, // i32 button                                     event: clicked
};

// The lists: 0 the tab's (the draw callback), 1 the overlay's.
enum List : uint32_t { kDraw = 0, kOverlay = 1 };

// What a widget answered once: the client hands each to the game one time.
struct Event {
  uint64_t id; // counts up; 0: none
  uint32_t key;
  uint32_t kind;
  float v[4];
};

// The host's answers (proto::Header::ui, under Header::uiSeq).
struct Shared {
  static constexpr uint32_t kEvents = 16, kStates = 96, kText = 256;
  Event events[kEvents];        // the latest, any order
  uint32_t stateCount;          // keys answered "open" or "hovered" in the last replay of the tab
  uint32_t states[kStates];
  uint64_t textId;              // the latest InputText edit (an Event's id counter)
  uint32_t textKey;
  char text[kText];
  float mouse[2], display[2];
  uint32_t anyWindowHovered;
  uint32_t exports;             // 1: the runtime has the plugin UI exports
};

inline uint32_t hash(uint32_t h, const void *data, size_t n) {
  const auto *p = static_cast<const uint8_t *>(data);
  for (size_t i = 0; i < n; ++i)
    h = (h ^ p[i]) * 16777619u;
  return h;
}

struct Writer {
  std::vector<uint8_t> &out;
  void u8(uint8_t v) { out.push_back(v); }
  void u32(uint32_t v) { raw(&v, 4); }
  void i32(int32_t v) { raw(&v, 4); }
  void f32(float v) { raw(&v, 4); }
  // Length, bytes, terminator: read in place as a C string.
  void str(const char *s) {
    const size_t n = s ? std::min<size_t>(std::strlen(s), 0xfffe) : 0;
    const uint16_t length = uint16_t(n);
    raw(&length, 2);
    if (n)
      raw(s, n);
    out.push_back(0);
  }
  void raw(const void *p, size_t n) {
    const auto *b = static_cast<const uint8_t *>(p);
    out.insert(out.end(), b, b + n);
  }
};

struct Reader {
  const uint8_t *p, *end;
  bool ok = true;
  bool more() const { return ok && p < end; }
  uint8_t u8() { return take<uint8_t>(); }
  uint32_t u32() { return take<uint32_t>(); }
  int32_t i32() { return take<int32_t>(); }
  float f32() { return take<float>(); }
  const char *str() {
    const uint16_t n = take<uint16_t>();
    if (!ok || size_t(end - p) < size_t(n) + 1 || p[n] != 0) {
      ok = false;
      return "";
    }
    const char *s = reinterpret_cast<const char *>(p);
    p += size_t(n) + 1;
    return s;
  }
  template <class T> T take() {
    T v{};
    if (!ok || size_t(end - p) < sizeof(T)) {
      ok = false;
      return v;
    }
    std::memcpy(&v, p, sizeof(T));
    p += sizeof(T);
    return v;
  }
};

} // namespace bridge::uir
