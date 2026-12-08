#include "engine_mirrors.h"
#include "bsp_world.h"
#include "gmod_build.h"

#include <windows.h>

#include <cstdint>
#include <cstring>

// client.dll (GMod x64): CViewRender::ViewDrawScene asks
// IsReflectiveGlassInView whether a reflective glass entity faces
// the camera inside the frustum, and if so draws a CReflectiveGlassView (the
// scene mirrored through the glass's plane, into _rt_WaterReflection) and a
// CRefractiveGlassView (the scene behind it, into _rt_WaterRefraction), each
// through AddViewToScene (the render executor's slot 0, which draws it then
// and there). The reflection stays: the local player's model is drawn only in
// it, and the proxy takes it from there for the mirror (a reflection-only
// instance). The refraction's AddViewToScene call becomes a 5-byte nop: that
// view is set up and released as before, never drawn. The call is found in
// the running build by gmod_build.cpp (its mirrors()).
namespace proxy::engine_mirrors {
namespace {

const char *g_state = "not installed";

} // namespace

void install() {
  static bool done = false;
  if (done)
    return;
  if (!bsp::mirrorsOn()) {
    g_state = "off (OPENREMIX_PROXY_MIRRORS=0: the engine draws the glass)";
    done = true;
    return;
  }
  char v[8] = {};
  if (GetEnvironmentVariableA("OPENREMIX_PROXY_GLASS_VIEWS", v, sizeof(v)) && v[0] == '1') {
    g_state = "off (OPENREMIX_PROXY_GLASS_VIEWS=1)";
    done = true;
    return;
  }
  const gmod_build::Client *build = gmod_build::client();
  if (!build)
    return; // not loaded yet
  done = true;
  if (build->mirrorsFailure) {
    g_state = build->mirrorsFailure; // the glass views are kept
    return;
  }
  const gmod_build::Patch &patch = build->refractionView;
  uint8_t *const call = build->module.at<uint8_t>(patch.rva);
  DWORD old;
  if (!VirtualProtect(call, patch.size, PAGE_EXECUTE_READWRITE, &old)) {
    g_state = "cannot make the code writable";
    return;
  }
  std::memcpy(call, patch.patched, patch.size);
  VirtualProtect(call, patch.size, old, &old);
  FlushInstructionCache(GetCurrentProcess(), call, patch.size);
  g_state = "refraction view skipped (path-traced mirrors; the reflection view draws the player's model)";
}

void dumpStatistics(FILE *out) { fprintf(out, "== Engine reflective glass views: %s\n", g_state); }

} // namespace proxy::engine_mirrors
