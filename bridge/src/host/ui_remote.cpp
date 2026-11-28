// The plugin UI, host side (common/ui_remote.h): the client's widget lists
// replayed with the runtime's remixapi_imgui_* exports, from callbacks
// registered with the runtime in the game's stead, and the widgets' answers
// published for the client.
#include "host/ui_remote.h"

#include <algorithm>
#include <cstring>
#include <unordered_map>

namespace bridge {
namespace {

using namespace bridge::uir;

template <class Fn> void get(HMODULE lib, Fn &fn, const char *name, bool &all) {
  fn = reinterpret_cast<Fn>(reinterpret_cast<void *>(GetProcAddress(lib, name)));
  all = all && fn != nullptr;
}

} // namespace

struct UiReplay::Api {
  using Callback = void (*)(void *);
  void (*registerDraw)(Callback, void *) = nullptr;
  void (*registerOverlay)(Callback, void *) = nullptr;
  void (*text)(const char *) = nullptr;
  void (*textColored)(float, float, float, float, const char *) = nullptr;
  void (*textWrapped)(const char *) = nullptr;
  int (*checkbox)(const char *, int *) = nullptr;
  int (*inputText)(const char *, char *, uint32_t, int) = nullptr;
  int (*beginChild)(const char *, float, float, int, int) = nullptr;
  void (*endChild)() = nullptr;
  int (*selectable)(const char *, int, int, float, float) = nullptr;
  int (*button)(const char *, float, float) = nullptr;
  void (*sameLine)(float, float) = nullptr;
  void (*separator)() = nullptr;
  void (*spacing)() = nullptr;
  int (*colorEdit3)(const char *, float *) = nullptr;
  int (*dragFloat)(const char *, float *, float, float, float, const char *) = nullptr;
  int (*sliderFloat)(const char *, float *, float, float, const char *) = nullptr;
  int (*radioButton)(const char *, int) = nullptr;
  void (*pushId)(int) = nullptr;
  void (*popId)() = nullptr;
  void (*setTooltip)(const char *) = nullptr;
  int (*isItemHovered)(int) = nullptr;
  void (*getDisplaySize)(float *, float *) = nullptr;
  void (*addCircle)(float, float, float, uint32_t, int, float) = nullptr;
  void (*addText)(float, float, uint32_t, const char *) = nullptr;
  void (*getMousePos)(float *, float *) = nullptr;
  int (*isMouseClicked)(int) = nullptr;
  int (*isAnyWindowHovered)() = nullptr;
  void (*setScrollHereY)(float) = nullptr;
  // Newer runtimes'.
  void (*setDrawTitle)(const char *) = nullptr;
  int (*beginPanel)(const char *, int) = nullptr;
  void (*endPanel)() = nullptr;
  int (*optionCheckbox)(const char *, int *) = nullptr;
  bool usable = false;
};

struct UiReplay::State {
  std::vector<uint8_t> lists[2];
  uint64_t listPresent[2] = {};
  bool registered[2] = {};
  uint64_t present = 0, frame = 0, nextEvent = 1;
  // A value the widget changed, kept until the client's own agrees: the list
  // being replayed was recorded before the client knew of the change, and a
  // drag fed that older value every frame would not move.
  struct Shadow {
    float v[3];
    uint64_t frame;
  };
  std::unordered_map<uint32_t, Shadow> shadows;
  struct TextShadow {
    std::string text;
    uint64_t frame;
  };
  std::unordered_map<uint32_t, TextShadow> textShadows;
  std::vector<char> textBuffer;
  // What is published.
  Shared shared = {};
  uint32_t eventSlot = 0;
};

UiReplay::UiReplay() : m_api(new Api), m_state(new State) {}
UiReplay::~UiReplay() = default;

void UiReplay::load(HMODULE runtime, proto::Header *header) {
  m_header = header;
  Api &f = *m_api;
  bool all = true;
  get(runtime, f.registerDraw, "remixapi_imgui_RegisterDrawCallback", all);
  get(runtime, f.registerOverlay, "remixapi_imgui_RegisterOverlayCallback", all);
  get(runtime, f.text, "remixapi_imgui_Text", all);
  get(runtime, f.textColored, "remixapi_imgui_TextColored", all);
  get(runtime, f.textWrapped, "remixapi_imgui_TextWrapped", all);
  get(runtime, f.checkbox, "remixapi_imgui_Checkbox", all);
  get(runtime, f.inputText, "remixapi_imgui_InputText", all);
  get(runtime, f.beginChild, "remixapi_imgui_BeginChild", all);
  get(runtime, f.endChild, "remixapi_imgui_EndChild", all);
  get(runtime, f.selectable, "remixapi_imgui_Selectable", all);
  get(runtime, f.button, "remixapi_imgui_Button", all);
  get(runtime, f.sameLine, "remixapi_imgui_SameLine", all);
  get(runtime, f.separator, "remixapi_imgui_Separator", all);
  get(runtime, f.spacing, "remixapi_imgui_Spacing", all);
  get(runtime, f.colorEdit3, "remixapi_imgui_ColorEdit3", all);
  get(runtime, f.dragFloat, "remixapi_imgui_DragFloat", all);
  get(runtime, f.sliderFloat, "remixapi_imgui_SliderFloat", all);
  get(runtime, f.radioButton, "remixapi_imgui_RadioButton", all);
  get(runtime, f.pushId, "remixapi_imgui_PushID_Int", all);
  get(runtime, f.popId, "remixapi_imgui_PopID", all);
  get(runtime, f.setTooltip, "remixapi_imgui_SetTooltip", all);
  get(runtime, f.isItemHovered, "remixapi_imgui_IsItemHovered", all);
  get(runtime, f.getDisplaySize, "remixapi_imgui_GetDisplaySize", all);
  get(runtime, f.addCircle, "remixapi_imgui_BackgroundDrawList_AddCircle", all);
  get(runtime, f.addText, "remixapi_imgui_BackgroundDrawList_AddText", all);
  get(runtime, f.getMousePos, "remixapi_imgui_GetMousePos", all);
  get(runtime, f.isMouseClicked, "remixapi_imgui_IsMouseClicked", all);
  get(runtime, f.isAnyWindowHovered, "remixapi_imgui_IsAnyWindowHovered", all);
  get(runtime, f.setScrollHereY, "remixapi_imgui_SetScrollHereY", all);
  f.usable = all;
  bool optional = true;
  get(runtime, f.setDrawTitle, "remixapi_imgui_SetDrawCallbackTitle", optional);
  get(runtime, f.beginPanel, "remixapi_imgui_BeginPanel", optional);
  get(runtime, f.endPanel, "remixapi_imgui_EndPanel", optional);
  get(runtime, f.optionCheckbox, "remixapi_imgui_OptionCheckbox", optional);
  if (!f.beginPanel || !f.endPanel)
    f.beginPanel = nullptr, f.endPanel = nullptr;
  m_state->shared.exports = all ? 1 : 0;
  publish();
}

bool UiReplay::usable() const { return m_api->usable; }

void UiReplay::setTitle(const char *title) {
  if (m_api->setDrawTitle)
    m_api->setDrawTitle(title ? title : "");
}

void UiReplay::setList(uint32_t list, const uint8_t *data, uint32_t size) {
  if (!m_api->usable || list > kOverlay)
    return;
  State &s = *m_state;
  s.lists[list].assign(data, data + size);
  s.listPresent[list] = s.present;
  if (!s.registered[list]) {
    s.registered[list] = true;
    if (list == kDraw)
      m_api->registerDraw([](void *self) { static_cast<UiReplay *>(self)->replay(kDraw); }, this);
    else
      m_api->registerOverlay([](void *self) { static_cast<UiReplay *>(self)->replay(kOverlay); }, this);
  }
}

// A list the client stopped renewing (its UI closed, or the game went) is not
// drawn again when the panel next opens.
void UiReplay::beforePresent() {
  State &s = *m_state;
  ++s.present;
  for (int list = 0; list < 2; ++list)
    if (!s.lists[list].empty() && s.present - s.listPresent[list] > 3)
      s.lists[list].clear();
}

void UiReplay::publish() {
  const uint64_t seq = m_header->uiSeq.load(std::memory_order_relaxed);
  m_header->uiSeq.store(seq + 1, std::memory_order_relaxed);
  std::atomic_thread_fence(std::memory_order_release);
  std::memcpy(&m_header->ui, &m_state->shared, sizeof(Shared));
  m_header->uiSeq.store(seq + 2, std::memory_order_release);
}

void UiReplay::replay(uint32_t list) {
  const Api &f = *m_api;
  State &s = *m_state;
  ++s.frame;
  auto emit = [&](uint32_t key, uint32_t kind, const float *v = nullptr, int n = 0) {
    Event &e = s.shared.events[s.eventSlot++ % Shared::kEvents];
    e = {};
    e.id = s.nextEvent++;
    e.key = key;
    e.kind = kind;
    for (int i = 0; i < n && i < 4; ++i)
      e.v[i] = v[i];
  };
  std::vector<uint32_t> states;
  // The client's value, unless the widget changed it since the list was
  // recorded and the client has not caught up (State::Shadow).
  auto value = [&](uint32_t key, float *v, int n) {
    const auto it = s.shadows.find(key);
    if (it == s.shadows.end())
      return;
    if (std::memcmp(it->second.v, v, n * sizeof(float)) == 0 || s.frame - it->second.frame > 8)
      s.shadows.erase(it);
    else
      std::memcpy(v, it->second.v, n * sizeof(float));
  };
  auto changed = [&](uint32_t key, uint32_t kind, const float *v, int n) {
    State::Shadow shadow = {};
    std::memcpy(shadow.v, v, n * sizeof(float));
    shadow.frame = s.frame;
    s.shadows[key] = shadow;
    emit(key, kind, v, n);
  };
  // Inside a panel or child the runtime says is closed: its contents are not
  // drawn (the client recorded them while it was open), its end is.
  int closed = 0;
  auto open = [&](bool isOpen, uint32_t key) {
    if (isOpen)
      states.push_back(key);
    else
      closed = 1;
  };
  Reader r{s.lists[list].data(), s.lists[list].data() + s.lists[list].size()};
  while (r.more()) {
    const uint8_t kind = r.u8();
    const uint32_t key = r.u32();
    const bool draw = closed == 0;
    switch (kind) {
    case Text: {
      const char *text = r.str();
      if (r.ok && draw)
        f.text(text);
      break;
    }
    case TextColored: {
      const float red = r.f32(), green = r.f32(), blue = r.f32(), alpha = r.f32();
      const char *text = r.str();
      if (r.ok && draw)
        f.textColored(red, green, blue, alpha, text);
      break;
    }
    case TextWrapped: {
      const char *text = r.str();
      if (r.ok && draw)
        f.textWrapped(text);
      break;
    }
    case Checkbox:
    case OptionCheckbox: {
      const char *label = r.str();
      float v = float(r.i32());
      if (!r.ok || !draw)
        break;
      value(key, &v, 1);
      int box = v != 0;
      if ((kind == OptionCheckbox && f.optionCheckbox ? f.optionCheckbox : f.checkbox)(label, &box)) {
        v = float(box);
        changed(key, kind, &v, 1);
      }
      break;
    }
    case InputText: {
      const char *label = r.str();
      const char *text = r.str();
      const uint32_t size = std::clamp<uint32_t>(r.u32(), 1, Shared::kText);
      const int flags = r.i32();
      if (!r.ok || !draw)
        break;
      if (const auto it = s.textShadows.find(key); it != s.textShadows.end()) {
        if (it->second.text == text || s.frame - it->second.frame > 8)
          s.textShadows.erase(it);
        else
          text = it->second.text.c_str();
      }
      s.textBuffer.assign(size, 0);
      std::strncpy(s.textBuffer.data(), text, size - 1);
      if (f.inputText(label, s.textBuffer.data(), size, flags)) {
        s.textBuffer[size - 1] = 0;
        s.textShadows[key] = {s.textBuffer.data(), s.frame};
        s.shared.textId = s.nextEvent++;
        s.shared.textKey = key;
        std::memset(s.shared.text, 0, sizeof(s.shared.text));
        std::strncpy(s.shared.text, s.textBuffer.data(), sizeof(s.shared.text) - 1);
      }
      break;
    }
    case BeginChild: {
      const char *id = r.str();
      const float width = r.f32(), height = r.f32();
      const int border = r.i32(), flags = r.i32();
      if (!r.ok)
        break;
      if (!draw)
        ++closed;
      else
        open(f.beginChild(id, width, height, border, flags) != 0, key);
      break;
    }
    case BeginPanel: {
      const char *label = r.str();
      const int defaultOpen = r.i32();
      if (!r.ok)
        break;
      if (!draw)
        ++closed;
      else
        open(f.beginPanel ? f.beginPanel(label, defaultOpen) != 0 : true, key);
      break;
    }
    case EndChild:
    case EndPanel:
      if (closed > 1) {
        --closed;
        break;
      }
      closed = 0;
      if (kind == EndChild)
        f.endChild();
      else if (f.endPanel)
        f.endPanel();
      break;
    case Selectable: {
      const char *label = r.str();
      const int selected = r.i32(), flags = r.i32();
      const float width = r.f32(), height = r.f32();
      if (r.ok && draw && f.selectable(label, selected, flags, width, height))
        emit(key, kind);
      break;
    }
    case Button: {
      const char *label = r.str();
      const float width = r.f32(), height = r.f32();
      if (r.ok && draw && f.button(label, width, height))
        emit(key, kind);
      break;
    }
    case RadioButton: {
      const char *label = r.str();
      const int active = r.i32();
      if (r.ok && draw && f.radioButton(label, active))
        emit(key, kind);
      break;
    }
    case SameLine: {
      const float offset = r.f32(), spacing = r.f32();
      if (r.ok && draw)
        f.sameLine(offset, spacing);
      break;
    }
    case Separator:
      if (draw)
        f.separator();
      break;
    case Spacing:
      if (draw)
        f.spacing();
      break;
    case ColorEdit3: {
      const char *label = r.str();
      float v[3] = {r.f32(), r.f32(), r.f32()};
      if (!r.ok || !draw)
        break;
      value(key, v, 3);
      if (f.colorEdit3(label, v))
        changed(key, kind, v, 3);
      break;
    }
    case DragFloat: {
      const char *label = r.str();
      float v = r.f32();
      const float speed = r.f32(), min = r.f32(), max = r.f32();
      const char *format = r.str();
      if (!r.ok || !draw)
        break;
      value(key, &v, 1);
      if (f.dragFloat(label, &v, speed, min, max, format))
        changed(key, kind, &v, 1);
      break;
    }
    case SliderFloat: {
      const char *label = r.str();
      float v = r.f32();
      const float min = r.f32(), max = r.f32();
      const char *format = r.str();
      if (!r.ok || !draw)
        break;
      value(key, &v, 1);
      if (f.sliderFloat(label, &v, min, max, format))
        changed(key, kind, &v, 1);
      break;
    }
    case PushId: {
      const int id = r.i32();
      if (r.ok && draw)
        f.pushId(id);
      break;
    }
    case PopId:
      if (draw)
        f.popId();
      break;
    case SetTooltip: {
      const char *text = r.str();
      if (r.ok && draw)
        f.setTooltip(text);
      break;
    }
    case IsItemHovered: {
      const int flags = r.i32();
      if (r.ok && draw && f.isItemHovered(flags))
        states.push_back(key);
      break;
    }
    case SetScrollHereY: {
      const float ratio = r.f32();
      if (r.ok && draw)
        f.setScrollHereY(ratio);
      break;
    }
    case AddCircle: {
      const float x = r.f32(), y = r.f32(), radius = r.f32();
      const uint32_t colour = r.u32();
      const int segments = r.i32();
      const float thickness = r.f32();
      if (r.ok)
        f.addCircle(x, y, radius, colour, segments, thickness);
      break;
    }
    case AddText: {
      const float x = r.f32(), y = r.f32();
      const uint32_t colour = r.u32();
      const char *text = r.str();
      if (r.ok)
        f.addText(x, y, colour, text);
      break;
    }
    case IsMouseClicked: {
      const int button = r.i32();
      if (r.ok && f.isMouseClicked(button))
        emit(key, kind);
      break;
    }
    default:
      r.ok = false; // a list of another version: not drawn further
      break;
    }
  }
  if (list == kDraw) {
    s.shared.stateCount = uint32_t(std::min<size_t>(states.size(), Shared::kStates));
    std::copy_n(states.begin(), s.shared.stateCount, s.shared.states);
  }
  f.getMousePos(&s.shared.mouse[0], &s.shared.mouse[1]);
  f.getDisplaySize(&s.shared.display[0], &s.shared.display[1]);
  s.shared.anyWindowHovered = f.isAnyWindowHovered() ? 1 : 0;
  publish();
}

} // namespace bridge
