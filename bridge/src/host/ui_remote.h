#pragma once
// The plugin UI, host side (common/ui_remote.h).
#include <windows.h>

#include "common/protocol.h"

#include <cstdint>
#include <memory>

namespace bridge {

class UiReplay {
public:
  UiReplay();
  ~UiReplay();
  // The runtime's remixapi_imgui_* exports; answers go to header->ui.
  void load(HMODULE runtime, proto::Header *header);
  bool usable() const;
  // The client's list for the tab (uir::kDraw) or the overlay; the first one
  // registers the callback that replays it with the runtime.
  void setList(uint32_t list, const uint8_t *data, uint32_t size);
  void setTitle(const char *title);
  // Each Present, before the runtime's (which calls the callbacks).
  void beforePresent();

private:
  struct Api;
  struct State;
  void replay(uint32_t list);
  void publish();
  std::unique_ptr<Api> m_api;
  std::unique_ptr<State> m_state;
  proto::Header *m_header = nullptr;
};

} // namespace bridge
