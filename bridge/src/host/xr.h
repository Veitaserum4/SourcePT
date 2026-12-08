#pragma once
// The host's side of the game's VR (common/xr.h): the runtime's OpenXR session,
// claimed through remix_xr_ext.h, with the host's own controller actions.
#include "common/xr.h"

#include <memory>

#include <windows.h>

namespace bridge::host {

class Xr {
public:
  Xr();
  ~Xr();
  Xr(const Xr &) = delete;
  Xr &operator=(const Xr &) = delete;

  // Claims the session and attaches the actions (once; again after the
  // runtime renews its session).
  void start(HMODULE runtime, xr::StartReply &reply);
  // Begins the headset's next frame (waits for it) and samples it.
  bool frame(xr::Snapshot &snapshot);
  void haptic(const xr::HapticArgs &args);
  // The game's UI as the runtime's quad layer (remixapi_XrSetUiLayerEXT).
  void uiLayer(HMODULE runtime, const xr::UiLayerArgs &args);

private:
  struct State;
  std::unique_ptr<State> m;
};

} // namespace bridge::host
