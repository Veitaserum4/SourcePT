#pragma once
// The plugin UI, client side (common/ui_remote.h).
#include <windows.h>

#include "common/protocol.h"

#include <string>
#include <vector>

namespace bridge::ui {

// What a frame's callbacks recorded, for the host.
struct Lists {
  std::vector<uint8_t> draw, overlay;
  bool hasDraw = false, hasOverlay = false;
  std::string title;
  bool titleChanged = false;
};

// Whether the game registered a callback (remixapi_imgui_Register*Callback).
bool registered();

// Reads the host's answers and runs the game's callbacks: the overlay's, and
// the tab's while the runtime's UI is open. On the thread that presents.
void record(const proto::Header *header, bool uiOpen, Lists &out);

} // namespace bridge::ui
