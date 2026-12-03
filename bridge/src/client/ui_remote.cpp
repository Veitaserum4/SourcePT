// The plugin UI, client side (common/ui_remote.h): the runtime's
// remixapi_imgui_* exports as the game's callbacks use them, recording.
//
// The game registers its callbacks here; ui::record runs them once a frame
// (from remixapi_Present, on the game's presenting thread) and the widgets
// they call are written to a list for the host. A widget's answer is what the
// host's real one gave on an earlier frame.
//
// cdecl, as the proxy calls them (light_editor.cpp's pointers); the runtime's
// own are stdcall on x86, where no game loads it.
#include "client/ui_remote.h"

#include <unordered_map>
#include <unordered_set>

namespace bridge::ui {
namespace {

using Callback = void (*)(void *);
using namespace bridge::uir;

Callback g_draw = nullptr, g_overlay = nullptr;
void *g_drawUser = nullptr, *g_overlayUser = nullptr;
std::string g_title;
bool g_titleChanged = false;

// The list being recorded (null outside a callback: the exports do nothing).
std::vector<uint8_t> *g_list = nullptr;
std::vector<uint32_t> g_ids;                       // the ID stack, hashed
std::unordered_map<uint32_t, uint32_t> g_seen;     // keys this frame, counted
uint32_t g_lastItem = 0;

// The host's answers, read once a frame.
std::unordered_map<uint32_t, Event> g_events; // this frame's, by key
std::unordered_set<uint32_t> g_states;
uint64_t g_consumed = 0, g_textConsumed = 0;
uint32_t g_textKey = 0;
bool g_textNew = false;
char g_text[Shared::kText] = {};
float g_mouse[2] = {}, g_display[2] = {};
bool g_anyWindowHovered = false;

uint32_t key(Kind kind, const char *label) {
  uint32_t h = g_ids.empty() ? 2166136261u : g_ids.back();
  const uint8_t k = kind;
  h = hash(h, &k, 1);
  if (label)
    h = hash(h, label, std::strlen(label));
  const uint32_t count = g_seen[h]++;
  return hash(h, &count, 4);
}

// Starts a widget's record; false outside a callback.
bool begin(Kind kind, const char *label, uint32_t &k) {
  if (!g_list)
    return false;
  k = key(kind, label);
  Writer w{*g_list};
  w.u8(kind);
  w.u32(k);
  return true;
}

const Event *event(uint32_t k) {
  const auto it = g_events.find(k);
  return it == g_events.end() ? nullptr : &it->second;
}

void snapshot(const proto::Header *header) {
  Shared shared;
  for (;;) {
    const uint64_t before = header->uiSeq.load(std::memory_order_acquire);
    if (before & 1) {
      YieldProcessor();
      continue;
    }
    std::memcpy(&shared, &header->ui, sizeof(shared));
    std::atomic_thread_fence(std::memory_order_acquire);
    if (header->uiSeq.load(std::memory_order_acquire) == before)
      break;
  }
  g_events.clear();
  uint64_t newest = g_consumed;
  for (const Event &e : shared.events)
    if (e.id > g_consumed) {
      // The later of two for one widget.
      const auto it = g_events.find(e.key);
      if (it == g_events.end() || it->second.id < e.id)
        g_events[e.key] = e;
      newest = std::max(newest, e.id);
    }
  g_consumed = newest;
  g_states.clear();
  for (uint32_t i = 0; i < std::min(shared.stateCount, Shared::kStates); ++i)
    g_states.insert(shared.states[i]);
  g_textNew = shared.textId > g_textConsumed;
  if (g_textNew) {
    g_textConsumed = shared.textId;
    g_textKey = shared.textKey;
    std::memcpy(g_text, shared.text, sizeof(g_text));
    g_text[sizeof(g_text) - 1] = 0;
  }
  std::memcpy(g_mouse, shared.mouse, sizeof(g_mouse));
  std::memcpy(g_display, shared.display, sizeof(g_display));
  g_anyWindowHovered = shared.anyWindowHovered != 0;
}

void run(Callback callback, void *user, std::vector<uint8_t> &list) {
  list.clear();
  g_ids.clear();
  g_seen.clear();
  g_lastItem = 0;
  g_list = &list;
  callback(user);
  g_list = nullptr;
}

} // namespace

bool registered() { return g_draw || g_overlay; }

void record(const proto::Header *header, bool uiOpen, Lists &out) {
  snapshot(header);
  // The overlay is drawn with the panel closed too; the tab only in it.
  out.hasOverlay = g_overlay != nullptr;
  if (out.hasOverlay)
    run(g_overlay, g_overlayUser, out.overlay);
  out.hasDraw = g_draw != nullptr && uiOpen;
  if (out.hasDraw)
    run(g_draw, g_drawUser, out.draw);
  out.titleChanged = g_titleChanged;
  if (g_titleChanged)
    out.title = g_title;
  g_titleChanged = false;
}

} // namespace bridge::ui

using namespace bridge::ui;
using namespace bridge::uir;

#define UI_EXPORT extern "C" __declspec(dllexport)

UI_EXPORT void __cdecl remixapi_imgui_RegisterDrawCallback(void (*callback)(void *), void *user) {
  g_drawUser = user;
  g_draw = callback;
}
UI_EXPORT void __cdecl remixapi_imgui_UnregisterDrawCallback(void) { g_draw = nullptr; }
UI_EXPORT void __cdecl remixapi_imgui_RegisterOverlayCallback(void (*callback)(void *), void *user) {
  g_overlayUser = user;
  g_overlay = callback;
}
UI_EXPORT void __cdecl remixapi_imgui_UnregisterOverlayCallback(void) { g_overlay = nullptr; }
UI_EXPORT void __cdecl remixapi_imgui_SetDrawCallbackTitle(const char *title) {
  const std::string next = title ? title : "";
  g_titleChanged = g_titleChanged || next != g_title;
  g_title = next;
}

UI_EXPORT void __cdecl remixapi_imgui_Text(const char *text) {
  uint32_t k;
  if (begin(Text, nullptr, k))
    Writer{*g_list}.str(text);
}
UI_EXPORT void __cdecl remixapi_imgui_TextColored(float r, float g, float b, float a, const char *text) {
  uint32_t k;
  if (!begin(TextColored, nullptr, k))
    return;
  Writer w{*g_list};
  w.f32(r), w.f32(g), w.f32(b), w.f32(a), w.str(text);
}
UI_EXPORT void __cdecl remixapi_imgui_TextWrapped(const char *text) {
  uint32_t k;
  if (begin(TextWrapped, nullptr, k))
    Writer{*g_list}.str(text);
}

static int checkbox(Kind kind, const char *label, int *v) {
  uint32_t k;
  if (!begin(kind, label, k))
    return 0;
  const Event *e = event(k);
  if (e && v)
    *v = e->v[0] != 0;
  Writer w{*g_list};
  w.str(label), w.i32(v ? *v : 0);
  g_lastItem = k;
  return e != nullptr;
}
UI_EXPORT int __cdecl remixapi_imgui_Checkbox(const char *label, int *v) { return checkbox(Checkbox, label, v); }
UI_EXPORT int __cdecl remixapi_imgui_OptionCheckbox(const char *label, int *v) {
  return checkbox(OptionCheckbox, label, v);
}

UI_EXPORT int __cdecl remixapi_imgui_InputText(const char *label, char *buffer, uint32_t size, int flags) {
  uint32_t k;
  if (!begin(InputText, label, k))
    return 0;
  const bool edited = g_textNew && g_textKey == k && buffer && size;
  if (edited) {
    std::strncpy(buffer, g_text, size - 1);
    buffer[size - 1] = 0;
  }
  Writer w{*g_list};
  w.str(label), w.str(buffer ? buffer : ""), w.u32(size), w.i32(flags);
  g_lastItem = k;
  return edited;
}

UI_EXPORT int __cdecl remixapi_imgui_BeginChild(const char *id, float width, float height, int border, int flags) {
  uint32_t k;
  if (!begin(BeginChild, id, k))
    return 0;
  Writer w{*g_list};
  w.str(id), w.f32(width), w.f32(height), w.i32(border), w.i32(flags);
  return g_states.count(k) != 0;
}
UI_EXPORT void __cdecl remixapi_imgui_EndChild(void) {
  uint32_t k;
  begin(EndChild, nullptr, k);
}
UI_EXPORT int __cdecl remixapi_imgui_BeginPanel(const char *label, int defaultOpen) {
  uint32_t k;
  if (!begin(BeginPanel, label, k))
    return 0;
  Writer w{*g_list};
  w.str(label), w.i32(defaultOpen);
  return g_states.count(k) != 0;
}
UI_EXPORT void __cdecl remixapi_imgui_EndPanel(void) {
  uint32_t k;
  begin(EndPanel, nullptr, k);
}

UI_EXPORT int __cdecl remixapi_imgui_Selectable(const char *label, int selected, int flags, float width,
                                                float height) {
  uint32_t k;
  if (!begin(Selectable, label, k))
    return 0;
  Writer w{*g_list};
  w.str(label), w.i32(selected), w.i32(flags), w.f32(width), w.f32(height);
  g_lastItem = k;
  return event(k) != nullptr;
}
UI_EXPORT int __cdecl remixapi_imgui_Button(const char *label, float width, float height) {
  uint32_t k;
  if (!begin(Button, label, k))
    return 0;
  Writer w{*g_list};
  w.str(label), w.f32(width), w.f32(height);
  g_lastItem = k;
  return event(k) != nullptr;
}
UI_EXPORT int __cdecl remixapi_imgui_RadioButton(const char *label, int active) {
  uint32_t k;
  if (!begin(RadioButton, label, k))
    return 0;
  Writer w{*g_list};
  w.str(label), w.i32(active);
  g_lastItem = k;
  return event(k) != nullptr;
}

UI_EXPORT void __cdecl remixapi_imgui_SameLine(float offset, float spacing) {
  uint32_t k;
  if (!begin(SameLine, nullptr, k))
    return;
  Writer w{*g_list};
  w.f32(offset), w.f32(spacing);
}
UI_EXPORT void __cdecl remixapi_imgui_Separator(void) {
  uint32_t k;
  begin(Separator, nullptr, k);
}
UI_EXPORT void __cdecl remixapi_imgui_Spacing(void) {
  uint32_t k;
  begin(Spacing, nullptr, k);
}

UI_EXPORT int __cdecl remixapi_imgui_ColorEdit3(const char *label, float *colour) {
  uint32_t k;
  if (!begin(ColorEdit3, label, k) || !colour)
    return 0;
  const Event *e = event(k);
  if (e)
    std::memcpy(colour, e->v, 3 * sizeof(float));
  Writer w{*g_list};
  w.str(label), w.f32(colour[0]), w.f32(colour[1]), w.f32(colour[2]);
  g_lastItem = k;
  return e != nullptr;
}
UI_EXPORT int __cdecl remixapi_imgui_DragFloat(const char *label, float *v, float speed, float min, float max,
                                               const char *format) {
  uint32_t k;
  if (!begin(DragFloat, label, k) || !v)
    return 0;
  const Event *e = event(k);
  if (e)
    *v = e->v[0];
  Writer w{*g_list};
  w.str(label), w.f32(*v), w.f32(speed), w.f32(min), w.f32(max), w.str(format);
  g_lastItem = k;
  return e != nullptr;
}
UI_EXPORT int __cdecl remixapi_imgui_SliderFloat(const char *label, float *v, float min, float max,
                                                 const char *format) {
  uint32_t k;
  if (!begin(SliderFloat, label, k) || !v)
    return 0;
  const Event *e = event(k);
  if (e)
    *v = e->v[0];
  Writer w{*g_list};
  w.str(label), w.f32(*v), w.f32(min), w.f32(max), w.str(format);
  g_lastItem = k;
  return e != nullptr;
}

UI_EXPORT void __cdecl remixapi_imgui_PushID_Int(int id) {
  uint32_t k;
  if (!begin(PushId, nullptr, k))
    return;
  Writer{*g_list}.i32(id);
  g_ids.push_back(hash(g_ids.empty() ? 2166136261u : g_ids.back(), &id, sizeof(id)));
}
UI_EXPORT void __cdecl remixapi_imgui_PopID(void) {
  uint32_t k;
  if (begin(PopId, nullptr, k) && !g_ids.empty())
    g_ids.pop_back();
}

UI_EXPORT void __cdecl remixapi_imgui_SetTooltip(const char *text) {
  uint32_t k;
  if (begin(SetTooltip, nullptr, k))
    Writer{*g_list}.str(text);
}
// Of the item recorded last: its key and the flags make this one's.
UI_EXPORT int __cdecl remixapi_imgui_IsItemHovered(int flags) {
  if (!g_list)
    return 0;
  uint32_t k = hash(g_lastItem ^ 0x9e3779b9u, &flags, sizeof(flags));
  Writer w{*g_list};
  w.u8(IsItemHovered), w.u32(k), w.i32(flags);
  return g_states.count(k) != 0;
}
UI_EXPORT void __cdecl remixapi_imgui_SetScrollHereY(float ratio) {
  uint32_t k;
  if (begin(SetScrollHereY, nullptr, k))
    Writer{*g_list}.f32(ratio);
}

UI_EXPORT void __cdecl remixapi_imgui_GetDisplaySize(float *width, float *height) {
  if (width)
    *width = g_display[0];
  if (height)
    *height = g_display[1];
}
UI_EXPORT void __cdecl remixapi_imgui_GetMousePos(float *x, float *y) {
  if (x)
    *x = g_mouse[0];
  if (y)
    *y = g_mouse[1];
}
UI_EXPORT int __cdecl remixapi_imgui_IsAnyWindowHovered(void) { return g_anyWindowHovered; }
UI_EXPORT int __cdecl remixapi_imgui_IsMouseClicked(int button) {
  uint32_t k;
  if (!begin(IsMouseClicked, nullptr, k))
    return 0;
  // (By the button alone: asked wherever in the callback.)
  g_list->resize(g_list->size() - 4);
  k = hash(0x6d6f7573u, &button, sizeof(button));
  Writer w{*g_list};
  w.u32(k), w.i32(button);
  return event(k) != nullptr;
}
UI_EXPORT void __cdecl remixapi_imgui_BackgroundDrawList_AddCircle(float x, float y, float radius, uint32_t colour,
                                                                   int segments, float thickness) {
  uint32_t k;
  if (!begin(AddCircle, nullptr, k))
    return;
  Writer w{*g_list};
  w.f32(x), w.f32(y), w.f32(radius), w.u32(colour), w.i32(segments), w.f32(thickness);
}
UI_EXPORT void __cdecl remixapi_imgui_BackgroundDrawList_AddText(float x, float y, uint32_t colour, const char *text) {
  uint32_t k;
  if (!begin(AddText, nullptr, k))
    return;
  Writer w{*g_list};
  w.f32(x), w.f32(y), w.u32(colour), w.str(text);
}
