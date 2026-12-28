#pragma once

#include "pe_module.h"

#include <cstdint>

// Garry's Mod (x64): where the engine code the proxy hooks and patches is in
// the build that is running. Nothing here is an address of one build: classes
// are found by their RTTI names and their functions by vtable slot, each
// checked against the instructions it must start with; places inside
// functions by their instructions (rip-relative displacements and call
// targets left open), which must be there exactly once; globals are read out
// of the instructions that use them. An update that only moves code changes
// nothing; one that changes a function leaves the hooks of that function off
// (the group's `failure` says which part was not as expected) and the others
// in place.
//
// Every address is an RVA in its module, 0 when not found. A group is usable
// when its failure is null.
namespace proxy::gmod_build {

// Bytes to rewrite: `original` must be there, `patched` replaces them.
struct Patch {
  uintptr_t rva = 0;
  size_t size = 0;
  uint8_t original[6] = {}, patched[6] = {};
};

struct Engine {
  pe::Module module;
  const char *failure = "engine.dll not readable"; // of the module itself

  // CVRenderView (IVRenderView): BuildWorldLists.
  uintptr_t renderViewVtable = 0, buildWorldLists = 0;
  const char *worldListsFailure = "not looked for";
  // Its DrawBrushModel, DrawBrushModelEx, GetBlend, GetColorModulation, and
  // R_DrawBrushModel they call.
  uintptr_t drawBrushModel = 0, drawBrushModelEx = 0, getBlend = 0, getColorModulation = 0, rDrawBrushModel = 0;
  const char *brushDrawFailure = "not looked for";

  // CEngineClient (IVEngineClient): CullBox, DoesBoxTouchAreaFrustum,
  // IsOccluded; LightStyleValue, GetLevelName (0: not as expected).
  uintptr_t engineClientVtable = 0, cullBox = 0, doesBoxTouchAreaFrustum = 0, isOccluded = 0;
  const char *cullBoxFailure = "not looked for", *areaFrustumFailure = "not looked for",
             *isOccludedFailure = "not looked for";
  uintptr_t lightStyleValue = 0, getLevelName = 0;
  const char *lightStylesFailure = "not looked for";

  // The frustum test R_CullNode ends in: its first bytes become "not culled".
  Patch worldFrustum;
  const char *worldFrustumFailure = "not looked for";
  // R_FlowThroughArea: the stack test reads g_RenderAreaBits, the side test
  // never skips, the extents branch is always taken.
  Patch areaFlow[3];
  const char *areaFlowFailure = "not looked for";
  uintptr_t renderAreaBits = 0, areaStack = 0;
  // DrawOpaqueBrushModel's five plane tests and the translucent walk's side test.
  Patch brushFaces[6];
  const char *brushFacesFailure = "not looked for";

  // CVEfx (IVEfx): CL_GetActiveDLights.
  uintptr_t effectsVtable = 0, getActiveDLights = 0;
  const char *dlightsFailure = "not looked for";

  // CShadowMgr (IShadowMgr). Projected textures: DestroyShadow,
  // UpdateFlashlightState; GMOD_StartFlashLight (0: not as expected).
  uintptr_t shadowMgrVtable = 0, destroyShadow = 0, updateFlashlightState = 0, startFlashlight = 0;
  const char *projectedFailure = "not looked for";
  // Entity shadows.
  uintptr_t projectShadow = 0, getInfo = 0, addShadowToBrushModel = 0, addShadowToModel = 0, setFalloffBias = 0,
            createShadowEx = 0;
  const char *shadowsFailure = "not looked for";
};

struct Client {
  pe::Module module;
  const char *failure = "client.dll not readable";

  // CClientLeafSystem::BuildRenderablesList, and the global the client asks
  // the engine through (IVEngineClient *).
  uintptr_t leafSystemVtable = 0, buildRenderablesList = 0, enginePointer = 0;
  const char *renderablesFailure = "not looked for";
  // CViewRender::ViewDrawScene's AddViewToScene calls for the reflection and
  // refraction views of reflective glass: both become nops.
  Patch reflectionView;
  Patch refractionView;
  const char *mirrorsFailure = "not looked for";
};

struct Materials {
  pe::Module module, shaderApi;
  const char *failure = "materialsystem.dll not readable";

  uintptr_t bind = 0; // IShaderAPI::Bind, in the shader API's module
  // CMaterial, CMaterialVar and their functions.
  uintptr_t materialVtable = 0, varVtable = 0;
  uintptr_t getName = 0, shaderName = 0, varName = 0, varString = 0, varInt = 0, varFloat = 0, varVec = 0;
  // CMaterialSubRect (0: not recognized, decal atlases stay unread).
  uintptr_t subRectVtable = 0, subRectName = 0;
};

// The game's own shader API (shaderapidx9_orig.dll).
struct Transitions {
  pe::Module module;
  const char *failure = "the shader API is not readable";
  // CTransitionTable: where the search for a repeated list begins, and where
  // it goes with what it found (ebx).
  uintptr_t search = 0, result = 0;
};

// engine.dll, found once (the module must be loaded: it is when the proxy's
// engine hooks install).
const Engine &engine();
// client.dll: null until it is loaded, then found once.
const Client *client();
// materialsystem.dll and the shader API's module, by the function in
// IShaderAPI's Bind slot; found once.
const Materials &materials(const void *bindFunction);

// The shader API's module, given; found once.
const Transitions &transitions(HMODULE shaderApi);

// For the checker (tools/gmod_build_check.cpp): everything found, one line
// each, and the number of groups that failed.
int report(const Engine &engine, const Client *client, const Materials *materials, const Transitions *transitions,
           void (*line)(const char *text));

// The hooks that are off in this build because their code was not as
// expected, comma separated ("" when none): what the on-screen warning says.
// Groups not looked for yet are not counted.
const char *failedSummary();

} // namespace proxy::gmod_build
