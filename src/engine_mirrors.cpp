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
// and there). Both AddViewToScene calls become 5-byte nops: the glass is path
// traced as a mirror (bsp::mirrorMaterial) and the local player's model is
// drawn generally for all PSRs, so neither engine glass view is needed. Both
// calls are found in the running build by gmod_build.cpp (its mirrors()).
namespace proxy::engine_mirrors {
namespace {

const char *g_state = "not installed";

bool applyPatch(const pe::Module &module, const gmod_build::Patch &patch) {
  uint8_t *const call = module.at<uint8_t>(patch.rva);
  DWORD old;
  if (!VirtualProtect(call, patch.size, PAGE_EXECUTE_READWRITE, &old))
    return false;
  std::memcpy(call, patch.patched, patch.size);
  VirtualProtect(call, patch.size, old, &old);
  FlushInstructionCache(GetCurrentProcess(), call, patch.size);
  return true;
}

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
  if (!applyPatch(build->module, build->reflectionView) || !applyPatch(build->module, build->refractionView)) {
    g_state = "cannot make the code writable";
    return;
  }
  g_state = "reflection and refraction views skipped (path-traced mirrors)";
}

void dumpStatistics(FILE *out) { fprintf(out, "== Engine reflective glass views: %s\n", g_state); }

} // namespace proxy::engine_mirrors
