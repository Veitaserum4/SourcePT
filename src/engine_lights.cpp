#include "engine_lights.h"

#ifdef PROXY_GAME_SOURCE_ENGINE
#include "source_engine.h"
#endif

#include "engine_materials.h"
#include "game.h"
#if defined(PROXY_GAME_GMOD)
#include "gmod_build.h"
#elif defined(PROXY_GAME_SOURCE_ENGINE)
#include "pe_module.h"
#else
#include "x86_engine.h"
#endif

#include <windows.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstddef>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <mutex>
#include <unordered_map>

// Built for GMod and the source-built engine (x64), Portal 2 and Source
// Filmmaker (x86): projected textures in all, the lightstyles and dlights in
// the x64 ones only. L4D2 has its own flashlights
// (l4d2_lights) and Half-Life 2 RTX none: gmod_only_stubs there.
#if !defined(PROXY_GAME_GMOD) && !defined(PROXY_PORTAL2_BRANCH) && !defined(PROXY_GAME_SFM) && \
    !defined(PROXY_GAME_SOURCE_ENGINE)
#error "engine_lights is built for GMod, the source-built engine, Portal 2, INFRA and Source Filmmaker only"
#endif
#if defined(PROXY_GAME_GMOD) || defined(PROXY_GAME_SOURCE_ENGINE)
#define LIGHTS_X64 1 // engine_hooks.cpp's engines: lightstyles and dlights too
#endif

#ifdef LIGHTS_X64
namespace proxy::engine {
// engine_hooks.cpp: a marker through the render context, ordered with the
// frame's draws when the material system queues rendering.
void marker(const char *text);
} // namespace proxy::engine
#endif

namespace proxy::engine_lights {
namespace {

#ifdef LIGHTS_X64
void announce(const char *text) { engine::marker(text); }
#else
// x86_engine.cpp's marker: the same, through the thread's render context.
void announce(const char *text) { x86::marker(text); }
#endif

#ifdef LIGHTS_X64
// GMod: each interface's class and the function in each slot used are found in the
// running build by gmod_build.cpp (by RTTI name and by how the function
// starts); a source whose code is not as read stays off.
//   CEngineClient (VEngineClient013): 44 LightStyleValue(int) -> float,
//     51 GetLevelName() -> const char *
//   CVEfx (VEngineEffects001): 6 int CL_GetActiveDLights(dlight_t *list[32])
//   CShadowMgr (VEngineShadowMgr002): 1 DestroyShadow(ShadowHandle_t),
//     16 UpdateFlashlightState(ShadowHandle_t, const FlashlightState_t &),
//     23 GMOD_StartFlashLight() -> first flashlight to render (0xffff: none;
//        what r_flashlightrender 0 returns)
// The source-built engine has the same slots but the last (its own passes go
// with r_flashlightrender 0, source_engine.cpp). Its code changes with every
// build: the classes are told by their RTTI, and tools/source_engine_check.cpp
// checks the slots by name.
constexpr unsigned kSlotStartFlashlight = 23;
constexpr unsigned kSlotLightStyleValue = 44, kSlotGetLevelName = 51, kSlotGetActiveDLights = 6, kSlotDestroyShadow = 1,
                   kSlotUpdateFlashlightState = 16;
constexpr int kMaxDLights = 32;

// dlight_t (public/dlight.h): 0x48 bytes in GMod, whose `die` is a double;
// 0x40 where it is the SDK's float.
struct DLight {
  int32_t flags; // 1 no world illumination, 2 no model illumination
  float origin[3], radius;
  uint8_t color[3];
  int8_t exponent;
#ifdef PROXY_GAME_GMOD
  double die;
#else
  float die;
#endif
  float decay, minlight;
  int32_t key, style;
  float direction[3], innerAngle, outerAngle;
};
#ifdef PROXY_GAME_GMOD
static_assert(sizeof(DLight) == 0x48 && offsetof(DLight, die) == 0x18 && offsetof(DLight, direction) == 0x30);
#else
static_assert(sizeof(DLight) == 0x40 && offsetof(DLight, die) == 0x18 && offsetof(DLight, direction) == 0x2c);
#endif

// FlashlightState_t: the part every build shares (the struct is 0x98 bytes
// here, 0x88 in the SDK headers); only this much is ever copied.
struct FlashlightState {
  float origin[3], orientation[4]; // quaternion x, y, z, w
  float nearZ, farZ, horizontalFov, verticalFov;
  float quadratic, linear, constant;
  float color[4];
  void *spotlightTexture;
  int32_t spotlightFrame;
};
constexpr size_t kFlashlightStateSize = 0x54;
static_assert(offsetof(FlashlightState, color) == 0x38 && offsetof(FlashlightState, spotlightTexture) == 0x48 &&
              offsetof(FlashlightState, spotlightFrame) + 4 == kFlashlightStateSize);
// What fromProjected reads beyond the shared fields: none here.
float brightnessScale(const FlashlightState &) { return 1; }
bool projectsLight(const FlashlightState &) { return true; }

#else // PROXY_GAME_PORTAL2, PROXY_GAME_INFRA (the same slots and code), PROXY_GAME_SFM

// Portal 2 (engine.dll and client.dll of Sep 2026): the projected textures
// only. Lightstyles and dlights stay off (bsp_world then leaves the styled
// map lights to the draws' SetLights, as before).
//   CShadowMgr (VEngineShadowMgr002: the singleton at engine+0x63D180, which
//   a static constructor gives the vtable +0x37373C, the one its RTTI
//   ".?AVCShadowMgr@@" names); both slots are SDK 2013's, and the client
//   (CClientShadowMgr) calls them through the interface's vtable, the engine
//   never directly:
//     1 DestroyShadow(ShadowHandle_t) (+0x125D00, pops 4): frees the shadow
//       and its flashlight entry.
//     16 UpdateFlashlightState(ShadowHandle_t, const FlashlightState_t &)
//       (+0x11C130, pops 8): copies 0x3F dwords (the 0xFC-byte struct
//       below) into the shadow's flashlight entry, +0x140; slot 20 returns
//       that copy, slot 6 the entry.
//   r_flashlightrender is read where the engine renders flashlights (the
//   loop at +0x1203C0, slots 10 and 42), not by UpdateFlashlightState and not
//   by the client (C_EnvProjectedTexture::UpdateLight, client+0x9E6C0, then
//   CClientShadowMgr slot 19, client+0xF0C30): with it forced 0
//   (x86_engine.cpp) every env_projectedtexture is still pushed here, and the
//   engine draws no flashlight pass (nothing to suppress, as GMod's slot 23).
//   IVEngineClient (VEngineClient015) 53 GetLevelName, checked by its code as
//   x86_engine.cpp checks it.
#ifdef PROXY_GAME_SFM
// Source Filmmaker (engine.dll of 2014): the tool's lights are projected
// textures too. CShadowMgr (VEngineShadowMgr003; vtable +0x34435C, 57 slots):
//     1 DestroyShadow (+0x10AD60, pops 4)
//     17 UpdateFlashlightState (+0x1032F0, pops 8): copies 0x57 dwords (a
//       0x15C-byte FlashlightState_t: the tool's own fields after Portal 2's,
//       whose layout a session's light was read to have)
//       into the shadow's flashlight entry (slot 16 sets a byte of the shadow).
//   IVEngineClient (VEngineClient013) 52 GetLevelName. No cvar is forced: the
//   engine's flashlight passes are dropped where they are drawn
//   (game::kEngineFlashlightPasses).
constexpr char kSlotDestroyShadowCode[] = "55 8B EC 53 56 8B F1 8B 0D ? ? ? ? 8B 01 8B 90 9C 01 00 00";
constexpr uintptr_t kDestroyShadowReturn = 0x78; // ret 4
constexpr char kSlotUpdateFlashlightStateCode[] =
    "55 8B EC 0F B7 45 08 8B 51 1C 69 C0 50 01 00 00 0F B7 84 10 DC 00 00 00";
constexpr uintptr_t kUpdateFlashlightStateCopy = 0x30; // mov ecx,0x57; rep movsd; ...; ret 8
constexpr char kUpdateFlashlightStateCopyCode[] = "B9 57 00 00 00 F3 A5 5F 5E 5D C2 08 00";
constexpr unsigned kSlotDestroyShadow = 1, kSlotUpdateFlashlightState = 17, kSlotGetLevelName = 52;
constexpr char kEngineClientInterface[] = "VEngineClient013";
constexpr char kShadowMgrInterface[] = "VEngineShadowMgr003";
#else
constexpr char kSlotDestroyShadowCode[] = "55 8B EC 83 EC 08 53 0F B7 5D 08 89 5D F8 69 DB 50 01 00 00";
constexpr uintptr_t kDestroyShadowReturn = 0xC2; // ret 4
constexpr char kSlotUpdateFlashlightStateCode[] =
    "55 8B EC 0F B7 45 08 8B 51 08 69 C0 50 01 00 00 0F B7 84 10 DC 00 00 00";
constexpr uintptr_t kUpdateFlashlightStateCopy = 0x30; // mov ecx,0x3f; rep movsd; ...; ret 8
constexpr char kUpdateFlashlightStateCopyCode[] = "B9 3F 00 00 00 F3 A5 5F 5E 5D C2 08 00";
constexpr unsigned kSlotDestroyShadow = 1, kSlotUpdateFlashlightState = 16, kSlotGetLevelName = 53;
constexpr char kEngineClientInterface[] = "VEngineClient015";
constexpr char kShadowMgrInterface[] = "VEngineShadowMgr002";
#endif
constexpr char kGetLevelNameCode[] = "80 3D ? ? ? ? 00 74 06 B8";

// FlashlightState_t of this branch (Alien Swarm's and later): 0xFC bytes.
// Laid out as C_EnvProjectedTexture::UpdateLight fills it (its local at
// ebp-0x238: m_flNearZ, m_flFarZ, m_flLightFOV twice, the attenuations 0,
// 100, 0 and m_flFarZ again, m_LightColor / 255 * alpha / 255 * lightstyle,
// m_flBrightnessScale, the texture or, with m_bSimpleProjection, a material,
// m_nSpotlightTextureFrame, m_bEnableShadows at +0x70; m_bOrtho at +0x2C
// picks CClientShadowMgr's orthographic matrix) and as the flashlight shaders
// read it (stdshader_dx9 of Jun 2026 copies the 0xFC bytes and scales m_Color
// by r_flashlightbrightness, 0.25, and m_fBrightnessScale). Only the part up
// to the frame is copied.
struct FlashlightState {
  float origin[3], orientation[4]; // quaternion x, y, z, w
  float nearZ, farZ, horizontalFov, verticalFov;
  uint8_t ortho; // m_bOrtho
  float orthoLeft, orthoRight, orthoTop, orthoBottom;
  float quadratic, linear, constant, farZAtten;
  float color[4];
  float brightness; // m_fBrightnessScale
  void *spotlightTexture;
  void *projectedMaterial; // m_bSimpleProjection's
  int32_t spotlightFrame;
};
constexpr size_t kFlashlightStateSize = 0x70;
static_assert(offsetof(FlashlightState, ortho) == 0x2C && offsetof(FlashlightState, quadratic) == 0x40 &&
              offsetof(FlashlightState, color) == 0x50 && offsetof(FlashlightState, brightness) == 0x60 &&
              offsetof(FlashlightState, spotlightTexture) == 0x64 &&
              offsetof(FlashlightState, spotlightFrame) + 4 == kFlashlightStateSize);
float brightnessScale(const FlashlightState &s) {
  return std::isfinite(s.brightness) ? std::max(s.brightness, 0.0f) : 1.0f;
}
// An orthographic projection is not a cone, and a simple projection
// (m_bSimpleProjection: a material projected unlit, no texture) lights
// nothing: neither is submitted.
bool projectsLight(const FlashlightState &s) { return !s.ortho && !s.projectedMaterial; }

x86::Module g_engineModule;

#endif

uintptr_t g_engine = 0, g_engineEnd = 0;
void *g_client = nullptr, *g_shadowMgr = nullptr;
#ifdef LIGHTS_X64
void *g_effects = nullptr;
#endif
std::atomic<bool> g_installed{false}, g_styles{false}, g_level{false}, g_dlights{false}, g_projected{false};
std::atomic<const char *> g_stylesStatus{"not installed"}, g_dlightsStatus{"not installed"},
    g_projectedStatus{"not installed"};

// Projected textures by engine shadow handle, as the client last pushed them.
// sample: g_samples when it was pushed (see the level change in sample()).
struct Projected {
  FlashlightState state;
  uint64_t sample;
};
std::mutex g_projectedLock;
std::unordered_map<uint16_t, Projected> g_projectedStates;
std::atomic<uint64_t> g_samples{0};
std::atomic<void *> g_updateOriginal{nullptr}, g_destroyOriginal{nullptr};

// Main thread to render thread: snapshots waiting for their marker.
std::mutex g_snapshotLock;
std::deque<std::pair<uint32_t, std::shared_ptr<const Snapshot>>> g_pending;
std::shared_ptr<const Snapshot> g_current;
std::shared_ptr<const Snapshot> g_published; // main thread
uint32_t g_sequence = 0;                     // main thread
char g_levelName[256] = {};                  // main thread

struct Statistics {
  std::atomic<uint32_t> samples{0}, published{0}, updates{0}, destroys{0}, invalidProjected{0}, staleProjected{0},
      notLights{0};
  std::atomic<uint32_t> frames{0}, styled{0}, styledOff{0}, duplicates{0};
} g_stats;

void *slot(void *object, unsigned index) { return (*static_cast<void ***>(object))[index]; }
#ifdef PROXY_GAME_GMOD
bool vtableAt(void *object, uintptr_t rva) { return rva && *static_cast<uintptr_t *>(object) == g_engine + rva; }
bool slotAt(void *object, unsigned index, uintptr_t rva) {
  return reinterpret_cast<uintptr_t>(slot(object, index)) == g_engine + rva;
}
#endif

float envScale(const char *name, float fallback) {
  char v[32] = {};
  const float value = GetEnvironmentVariableA(name, v, sizeof(v)) ? float(atof(v)) : 0;
  return value > 0 ? value : fallback;
}

// IShadowMgr hooks (main thread: the client's Simulate, Lua). ShadowHandle_t
// is an unsigned short in DX. The return value is passed through untouched
// (both are void; their error paths tail-call a message function). Portal 2:
// thiscall (the handle in a 4-byte stack slot; the callee pops), void.
#ifdef LIGHTS_X64
using Passed = uintptr_t;
#define LIGHTS_HOOK
#else
using Passed = void;
#define LIGHTS_HOOK [[gnu::force_align_arg_pointer]]
#endif
LIGHTS_HOOK Passed PROXY_THISCALL updateFlashlightState(void *self, uint16_t handle, const void *state) {
  if (state && handle != 0xffff) {
    Projected p;
    std::memcpy(&p.state, state, kFlashlightStateSize);
    p.sample = g_samples.load(std::memory_order_relaxed);
    std::lock_guard<std::mutex> lock(g_projectedLock);
    g_projectedStates[handle] = p;
  }
  ++g_stats.updates;
  using Fn = Passed(PROXY_THISCALL *)(void *, uint16_t, const void *);
  return reinterpret_cast<Fn>(g_updateOriginal.load(std::memory_order_relaxed))(self, handle, state);
}
#ifdef PROXY_GAME_GMOD
// The engine's own flashlight rendering re-draws every lit surface additively
// with the cookie as its first texture; captured, those draws pasted the
// cookie over the meshes. The projected textures are path traced, so the
// engine iterates none (as with r_flashlightrender 0, without the cvar).
// OPENREMIX_PROXY_FLASHLIGHT_RASTER=1 keeps the engine's passes. (Portal 2:
// r_flashlightrender 0 itself, x86_engine.cpp.)
std::atomic<void *> g_startFlashlightOriginal{nullptr};
std::atomic<uint32_t> g_flashlightIterationsSuppressed{0};
uintptr_t startFlashlight(void *self) {
  static const bool keep = [] {
    char v[8] = {};
    return GetEnvironmentVariableA("OPENREMIX_PROXY_FLASHLIGHT_RASTER", v, sizeof(v)) && v[0] == '1';
  }();
  if (keep) {
    using Fn = uintptr_t (*)(void *);
    return reinterpret_cast<Fn>(g_startFlashlightOriginal.load(std::memory_order_relaxed))(self);
  }
  g_flashlightIterationsSuppressed.fetch_add(1, std::memory_order_relaxed);
  return 0xffff;
}
#endif

LIGHTS_HOOK Passed PROXY_THISCALL destroyShadow(void *self, uint16_t handle) {
  {
    std::lock_guard<std::mutex> lock(g_projectedLock);
    g_stats.destroys += uint32_t(g_projectedStates.erase(handle));
  }
  using Fn = Passed(PROXY_THISCALL *)(void *, uint16_t);
  return reinterpret_cast<Fn>(g_destroyOriginal.load(std::memory_order_relaxed))(self, handle);
}

// One pointer write: safe while another thread calls through the vtable.
// The original is stored first, so the hook never runs without it.
bool hookSlot(void *object, unsigned index, void *hook, std::atomic<void *> &original) {
  void **entry = &(*static_cast<void ***>(object))[index];
  original = *entry;
  DWORD old;
  if (!VirtualProtect(entry, sizeof(void *), PAGE_READWRITE, &old))
    return false;
  InterlockedExchangePointer(entry, hook);
  VirtualProtect(entry, sizeof(void *), old, &old);
  return true;
}

bool finite3(const float *v) { return std::isfinite(v[0]) && std::isfinite(v[1]) && std::isfinite(v[2]); }

#ifdef LIGHTS_X64
// As the engine hands a dlight to models (WorldLightFromDynamicLight, engine
// 0x1e52c0): colour = byte * 2^exponent / 255, quadratic falloff only,
// 1 / (max(minlight, 1) * max(radius, 0.1)^2); a spot when m_OuterAngle > 0.
// The world (lightmaps: AddSingleDynamicLight, engine/gl_lightmap.cpp) is
// lit by that falloff less a little, minlight * (radius^2 / d^2 - 1), no more
// than twice the colour and nothing past the radius. The limit is kept
// (holdDistance: where the inverse square's falloff is 2), without which a
// surface a few units from a light tool's light was lit hundreds of times
// what the game shows; the end at the radius is not (a light that stops
// short looks wrong traced): past the limit the light falls off by the
// inverse square. OPENREMIX_PROXY_DLIGHT_FALLOFF=0: no limit either.
// The game shadows nothing by a dynamic light, and what carries one stands
// about it: a light tool's lamp has its light within its shade, which then
// shadowed all but a disc under it. Nothing within
// OPENREMIX_PROXY_DLIGHT_CLEARANCE units of the light (24; no more than a
// quarter of its radius) shadows it.
// `style` is the value of the light's lightstyle (light_dynamic's `style`),
// which the engine scales the colour by for the world and models alike.
bool fromDLight(const DLight &d, float style, Light &l) {
  if ((d.flags & 3) == 3 || !(d.radius > 0) || !std::isfinite(d.radius) || !finite3(d.origin))
    return false; // lights neither the world nor models
  if (!(d.color[0] | d.color[1] | d.color[2]) || !(style > 0))
    return false;
  const float scale = style * std::ldexp(1.0f / 255.0f, std::clamp<int>(d.exponent, -16, 16));
  for (int i = 0; i < 3; ++i)
    l.color[i] = d.color[i] * scale;
  std::memcpy(l.position, d.origin, 12);
  l.radius = d.radius;
  const float radius = std::max(d.radius, 0.1f), minlight = std::max(std::isfinite(d.minlight) ? d.minlight : 1, 1.0f);
  l.attenuation[2] = 1 / (minlight * radius * radius);
  static const bool falloff = [] {
    char v[8] = {};
    return !(GetEnvironmentVariableA("OPENREMIX_PROXY_DLIGHT_FALLOFF", v, sizeof(v)) && v[0] == '0');
  }();
  if (falloff) {
    l.holdDistance = radius * std::sqrt(minlight / 2);
  }
  static const float clearance = envScale("OPENREMIX_PROXY_DLIGHT_CLEARANCE", 24.0f);
  l.shadowClearance = std::min(clearance, .25f * radius);
  l.type = 1;
  if (d.outerAngle > 0 && d.outerAngle < 180 && std::isfinite(d.innerAngle) && finite3(d.direction)) {
    l.type = 3;
    std::memcpy(l.direction, d.direction, 12);
    l.thetaDot = std::cos(d.innerAngle * 0.01745329252f);
    l.phiDot = std::cos(d.outerAngle * 0.01745329252f);
  }
  return true;
}
#endif

// A projected texture as a spot light. Source's flashlight shaders light a
// surface with
//   scale * m_Color * cookie * saturate(constant + linear / d + quadratic / d^2) * N.L
// (SetFlashLightColorFromState: scale 0.25 with HDR), fading out over the
// last 40% of m_FarZ. The path tracer has inverse-square lights only: the
// irradiance is matched at a reference distance (a quarter of m_FarZ, 64 to
// 256 units, 100 in the source-built engine;
// OPENREMIX_PROXY_PROJECTED_REFERENCE) and falls off by 1/d^2
// around it. The cookie texture (env_projectedtexture's, a lamp tool's) is
// passed with the projection's up vector and FOV; until the runtime has it,
// the frustum becomes its inscribed cone (half the larger FOV) with the outer
// half fading. Nothing ends the light at m_FarZ. Shadows are the path
// tracer's. The game's shadow depth sees nothing nearer than m_NearZ, and a
// lamp tool's projection starts within its lamp's model (nearz 12), all but
// the default one of which closed the traced light in: the light stands
// m_NearZ along its direction from the projection's origin (Light::forward;
// no more than a quarter of m_FarZ), on the near plane and out of the model.
// Not the player's own flashlight, which the game draws back from a wall
// near before him, the near plane kept where it was, for the spot to stay
// wide: that one stays at its origin (remix_output.cpp, which has the eye).
// OPENREMIX_PROXY_PROJECTED_SCALE scales the brightness. Portal 2's
// shaders scale by r_flashlightbrightness (0.25, its default) and the state's
// m_fBrightnessScale (env_projectedtexture's brightnessscale) as well.
bool fromProjected(const FlashlightState &s, Light &l) {
  static const float userScale = envScale("OPENREMIX_PROXY_PROJECTED_SCALE", 1.0f);
#ifdef PROXY_GAME_SOURCE_ENGINE
  const float brightness = source_engine::projectedLightScale() * userScale; // by the map
#else
  const float brightness = 0.25f * userScale;
#endif
#ifdef PROXY_GAME_SOURCE_ENGINE
  // Where the flashlight's 100 / d reaches the shaders' limit of 1: matched
  // farther out, 1/d^2 went well past it on what is near, washed out at the
  // scale of 2 of a map without HDR lighting.
  constexpr float kReference = 100.0f;
#else
  constexpr float kReference = 0.0f; // by m_FarZ
#endif
  static const float fixedReference = envScale("OPENREMIX_PROXY_PROJECTED_REFERENCE", kReference);
  const float *q = s.orientation;
  const float norm = q[0] * q[0] + q[1] * q[1] + q[2] * q[2] + q[3] * q[3];
  if (!finite3(s.origin) || !(norm > 0.9f && norm < 1.1f) || !(s.farZ > 0) || !std::isfinite(s.farZ))
    return false;
  const float fov = std::max(s.horizontalFov, s.verticalFov);
  if (!(fov > 0 && fov < 180) || !finite3(s.color) || !finite3(&s.quadratic))
    return false;
  const float reference = fixedReference > 0 ? fixedReference : std::clamp(s.farZ * 0.25f, 64.0f, 256.0f);
  const float attenuation = std::clamp(
      s.constant + s.linear / reference + s.quadratic / (reference * reference), 0.0f, 1.0f);
  float sum = 0;
  for (int i = 0; i < 3; ++i)
    sum += l.color[i] = std::max(s.color[i], 0.0f) * brightness * brightnessScale(s) * attenuation;
  if (!(sum > 0))
    return false; // dark: nothing to submit
  l.type = 3;
  std::memcpy(l.position, s.origin, 12);
  // Forward: +X of the rotated basis.
  l.direction[0] = 1 - 2 * (q[1] * q[1] + q[2] * q[2]);
  l.direction[1] = 2 * (q[0] * q[1] + q[3] * q[2]);
  l.direction[2] = 2 * (q[0] * q[2] - q[3] * q[1]);
  // Up: +Z of the rotated basis (Source's flashlight frame is forward +X,
  // left +Y, up +Z).
  l.up[0] = 2 * (q[0] * q[2] + q[3] * q[1]);
  l.up[1] = 2 * (q[1] * q[2] - q[3] * q[0]);
  l.up[2] = 1 - 2 * (q[0] * q[0] + q[1] * q[1]);
  l.fov = s.horizontalFov;
  l.cookie = engine_materials::textureNameOf(s.spotlightTexture);
  l.cookieFrame = std::max(s.spotlightFrame, 0);
  l.attenuation[2] = 1 / (reference * reference);
  const float outer = std::clamp(fov * 0.5f, 1.0f, 89.0f) * 0.01745329252f;
  l.phiDot = std::cos(outer);
  l.thetaDot = std::cos(outer * 0.5f);
  if (s.nearZ > 0 && std::isfinite(s.nearZ)) {
    l.forward = std::min(s.nearZ, s.farZ * 0.25f);
  }
  return true;
}

bool sameLights(const std::vector<Light> &a, const std::vector<Light> &b) {
  if (a.size() != b.size())
    return false;
  const auto floats = [](const float *x, const float *y, size_t n) { return !std::memcmp(x, y, n * sizeof(float)); };
  for (size_t i = 0; i < a.size(); ++i) {
    const Light &x = a[i], &y = b[i];
    if (x.hash != y.hash || x.type != y.type || x.cookie != y.cookie || x.cookieFrame != y.cookieFrame ||
        !floats(x.color, y.color, 3) ||
        !floats(x.position, y.position, 3) || !floats(x.direction, y.direction, 3) ||
        !floats(x.attenuation, y.attenuation, 3) || x.thetaDot != y.thetaDot || x.phiDot != y.phiDot ||
        !floats(x.up, y.up, 3) || x.fov != y.fov || x.holdDistance != y.holdDistance ||
        x.fadeRange != y.fadeRange || x.radius != y.radius || x.shadowClearance != y.shadowClearance || x.forward != y.forward)
      return false;
  }
  return true;
}

// Entries a destroy was missed for must not outlive their map. Lua projected
// textures are pushed only when they change, so age says nothing; but the
// previous map's were all pushed before its last sample(), and this map's
// after it.
void noteLevel() {
  using Fn = const char *(PROXY_THISCALL *)(void *);
  const char *level = reinterpret_cast<Fn>(slot(g_client, kSlotGetLevelName))(g_client);
  if (!level || std::strncmp(level, g_levelName, sizeof(g_levelName) - 1) == 0)
    return;
  std::snprintf(g_levelName, sizeof(g_levelName), "%s", level);
  const uint64_t now = g_samples.load(std::memory_order_relaxed);
  std::lock_guard<std::mutex> lock(g_projectedLock);
  for (auto it = g_projectedStates.begin(); it != g_projectedStates.end();) {
    if (it->second.sample < now) {
      it = g_projectedStates.erase(it);
      ++g_stats.staleProjected;
    } else {
      ++it;
    }
  }
}

} // namespace

bool install() {
  static std::atomic<bool> done{false};
  if (done.exchange(true))
    return g_installed;
  char v[8] = {};
  if (GetEnvironmentVariableA("OPENREMIX_PROXY_ENGINE_LIGHTS", v, sizeof(v)) && v[0] == '0') {
    g_stylesStatus = g_dlightsStatus = g_projectedStatus = "disabled (OPENREMIX_PROXY_ENGINE_LIGHTS=0)";
    return false;
  }
  HMODULE engine = GetModuleHandleA("engine.dll");
  using CreateInterfaceFn = void *(*)(const char *name, int *returnCode);
  auto factory = engine ? reinterpret_cast<CreateInterfaceFn>(
                              reinterpret_cast<void *>(GetProcAddress(engine, "CreateInterface")))
                        : nullptr;
  if (!factory) {
    g_stylesStatus = g_dlightsStatus = g_projectedStatus = "no engine.dll";
    return false;
  }
  g_engine = reinterpret_cast<uintptr_t>(engine);
  const auto *dos = reinterpret_cast<const IMAGE_DOS_HEADER *>(engine);
  const auto *nt = reinterpret_cast<const IMAGE_NT_HEADERS *>(g_engine + dos->e_lfanew);
  g_engineEnd = g_engine + nt->OptionalHeader.SizeOfImage;

#ifdef PROXY_GAME_GMOD
  const gmod_build::Engine &build = gmod_build::engine();
  g_client = factory("VEngineClient013", nullptr);
  if (!g_client)
    g_stylesStatus = "no interface";
  else if (build.lightStylesFailure)
    g_stylesStatus = build.lightStylesFailure;
  else if (!vtableAt(g_client, build.engineClientVtable))
    g_stylesStatus = "vtable mismatch";
  else if (!slotAt(g_client, kSlotLightStyleValue, build.lightStyleValue))
    g_stylesStatus = "slot mismatch";
  else {
    g_stylesStatus = "ok";
    g_level = build.getLevelName && slotAt(g_client, kSlotGetLevelName, build.getLevelName);
    g_styles = true;
  }

  g_effects = factory("VEngineEffects001", nullptr);
  if (!g_effects)
    g_dlightsStatus = "no interface";
  else if (build.dlightsFailure)
    g_dlightsStatus = build.dlightsFailure;
  else if (!vtableAt(g_effects, build.effectsVtable))
    g_dlightsStatus = "vtable mismatch";
  else if (!slotAt(g_effects, kSlotGetActiveDLights, build.getActiveDLights))
    g_dlightsStatus = "slot mismatch";
  else {
    g_dlightsStatus = "ok";
    g_dlights = true;
  }

  // The slots must still hold the engine's own functions: anything else
  // (another hook) is not what was verified.
  g_shadowMgr = factory("VEngineShadowMgr002", nullptr);
  if (!g_shadowMgr)
    g_projectedStatus = "no interface";
  else if (build.projectedFailure)
    g_projectedStatus = build.projectedFailure;
  else if (!vtableAt(g_shadowMgr, build.shadowMgrVtable))
    g_projectedStatus = "vtable mismatch";
  else if (!slotAt(g_shadowMgr, kSlotDestroyShadow, build.destroyShadow) ||
           !slotAt(g_shadowMgr, kSlotUpdateFlashlightState, build.updateFlashlightState))
    g_projectedStatus = "slot mismatch";
  // Destroy first: an update is never recorded without its destroy.
  else if (!hookSlot(g_shadowMgr, kSlotDestroyShadow, reinterpret_cast<void *>(&destroyShadow), g_destroyOriginal) ||
           !hookSlot(g_shadowMgr, kSlotUpdateFlashlightState, reinterpret_cast<void *>(&updateFlashlightState),
                     g_updateOriginal))
    g_projectedStatus = "hook failed";
  else {
    g_projectedStatus = "ok (hooked)";
    g_projected = true;
    // Only once the lights are taken at the source.
    if (!build.startFlashlight || !slotAt(g_shadowMgr, kSlotStartFlashlight, build.startFlashlight) ||
        !hookSlot(g_shadowMgr, kSlotStartFlashlight, reinterpret_cast<void *>(&startFlashlight),
                  g_startFlashlightOriginal))
      g_projectedStatus = "ok (hooked; engine flashlight passes not suppressed)";
  }
#elif defined(PROXY_GAME_SOURCE_ENGINE)
  pe::Module module;
  if (!module.open("engine.dll")) {
    g_stylesStatus = g_dlightsStatus = g_projectedStatus = "engine.dll not readable";
    return false;
  }
  const auto isClass = [&](void *object, const char *typeName) {
    void **const vtable = pe::rttiVtable(module, typeName);
    return vtable && *static_cast<void ***>(object) == vtable;
  };
  const auto ownSlot = [&](void *object, unsigned index) { return module.inCode(slot(object, index)); };
  g_client = factory("VEngineClient013", nullptr);
  if (!g_client)
    g_stylesStatus = "no interface";
  else if (!isClass(g_client, ".?AVCEngineClient@@"))
    g_stylesStatus = "vtable mismatch (not CEngineClient's)";
  else {
    g_stylesStatus = "ok";
    g_level = g_styles = true;
  }
  g_effects = factory("VEngineEffects001", nullptr);
  if (!g_effects)
    g_dlightsStatus = "no interface";
  else if (!isClass(g_effects, ".?AVCVEfx@@"))
    g_dlightsStatus = "vtable mismatch (not CVEfx's)";
  else {
    g_dlightsStatus = "ok";
    g_dlights = true;
  }
  g_shadowMgr = factory("VEngineShadowMgr002", nullptr);
  if (!g_shadowMgr)
    g_projectedStatus = "no interface";
  else if (!isClass(g_shadowMgr, ".?AVCShadowMgr@@"))
    g_projectedStatus = "vtable mismatch (not CShadowMgr's)";
  else if (!ownSlot(g_shadowMgr, kSlotDestroyShadow) || !ownSlot(g_shadowMgr, kSlotUpdateFlashlightState))
    g_projectedStatus = "slot mismatch (hooked by something else)";
  // Destroy first: an update is never recorded without its destroy.
  else if (!hookSlot(g_shadowMgr, kSlotDestroyShadow, reinterpret_cast<void *>(&destroyShadow), g_destroyOriginal) ||
           !hookSlot(g_shadowMgr, kSlotUpdateFlashlightState, reinterpret_cast<void *>(&updateFlashlightState),
                     g_updateOriginal))
    g_projectedStatus = "hook failed";
  else {
    g_projectedStatus = "ok (hooked)";
    g_projected = true;
  }
#else // PROXY_GAME_PORTAL2, PROXY_GAME_INFRA, PROXY_GAME_SFM
  g_stylesStatus = g_dlightsStatus = "off (not read in this engine)";
  if (!g_engineModule.open("engine.dll")) {
    g_projectedStatus = "engine.dll not readable";
    return false;
  }
  const auto codeAt = [](void *object, unsigned index, uintptr_t offset, const char *bytes) {
    const void *fn = slot(object, index);
    return g_engineModule.inCode(fn) &&
           x86::bytesAt(g_engineModule, reinterpret_cast<uintptr_t>(fn) - g_engineModule.base + offset, bytes);
  };
  // The level name, for the map change in sample() (without it, entries a
  // destroy was missed for stay until their handle is reused).
  g_client = factory(kEngineClientInterface, nullptr);
  g_level = g_client && codeAt(g_client, kSlotGetLevelName, 0, kGetLevelNameCode);
  // The slots must still hold the engine's own functions (by their code):
  // anything else (another hook) is not what was verified.
  g_shadowMgr = factory(kShadowMgrInterface, nullptr);
  void **const shadowMgrVtable = x86::rttiVtable(g_engineModule, ".?AVCShadowMgr@@");
  if (!g_shadowMgr)
    g_projectedStatus = "no interface";
  else if (!shadowMgrVtable || *static_cast<void ***>(g_shadowMgr) != shadowMgrVtable)
    g_projectedStatus = "vtable mismatch (not CShadowMgr's)";
  else if (!codeAt(g_shadowMgr, kSlotDestroyShadow, 0, kSlotDestroyShadowCode) ||
           !codeAt(g_shadowMgr, kSlotDestroyShadow, kDestroyShadowReturn, "C2 04 00") ||
           !codeAt(g_shadowMgr, kSlotUpdateFlashlightState, 0, kSlotUpdateFlashlightStateCode) ||
           !codeAt(g_shadowMgr, kSlotUpdateFlashlightState, kUpdateFlashlightStateCopy,
                   kUpdateFlashlightStateCopyCode))
    g_projectedStatus = "slot mismatch (bytes differ)";
  // Destroy first: an update is never recorded without its destroy.
  else if (!hookSlot(g_shadowMgr, kSlotDestroyShadow, reinterpret_cast<void *>(&destroyShadow), g_destroyOriginal) ||
           !hookSlot(g_shadowMgr, kSlotUpdateFlashlightState, reinterpret_cast<void *>(&updateFlashlightState),
                     g_updateOriginal))
    g_projectedStatus = "hook failed";
  else {
    g_projectedStatus = g_level ? "ok (hooked)" : "ok (hooked; no level name: kept across maps)";
    g_projected = true;
  }
#endif
  g_installed = g_styles || g_dlights || g_projected;
  return g_installed;
}

bool stylesActive() { return g_styles; }

// Cheap and idempotent (128 + 1 trivial engine calls, a few dozen lights):
// it runs for every view, nested ones included, and announces a snapshot
// only when it differs from the last.
void sample() {
  if (!g_installed)
    return;
  ++g_stats.samples;
  auto snapshot = std::make_shared<Snapshot>();
#ifdef LIGHTS_X64
  if (g_styles) {
    using Fn = float (*)(void *, int);
    const Fn value = reinterpret_cast<Fn>(slot(g_client, kSlotLightStyleValue));
    for (int i = 0; i < 128; ++i) {
      const float v = value(g_client, i);
      snapshot->style[i] = std::isfinite(v) && v >= 0 ? v : 1.0f;
    }
    snapshot->styles = true;
  }
  // The dlight array belongs to the main thread (CL_DecayLights).
  if (g_dlights) {
    using Fn = int (*)(void *, DLight **);
    DLight *list[kMaxDLights] = {};
    const int count = reinterpret_cast<Fn>(slot(g_effects, kSlotGetActiveDLights))(g_effects, list);
    bool valid = count >= 0 && count <= kMaxDLights;
    for (int i = 0; valid && i < count; ++i) {
      const uintptr_t p = reinterpret_cast<uintptr_t>(list[i]);
      valid = p >= g_engine && p + sizeof(DLight) <= g_engineEnd && p % 4 == 0; // cl_dlights is engine data
    }
    if (!valid) {
      g_dlights = false;
      g_dlightsStatus = "unexpected list (disabled)";
    } else {
      for (int i = 0; i < count; ++i) {
        Light l;
        // The array slot is the identity: keys are 0 for anonymous lights.
        l.hash = 0x646c696768740000ull ^ (reinterpret_cast<uintptr_t>(list[i]) * 0x9e3779b97f4a7c15ull);
        const int style = list[i]->style;
        if (fromDLight(*list[i], g_styles && style > 0 && style < 128 ? snapshot->style[style] : 1.0f, l))
          snapshot->dlights.push_back(l);
      }
    }
  }
#endif
  if (g_projected) {
    if (g_level)
      noteLevel();
    std::lock_guard<std::mutex> lock(g_projectedLock);
    for (const auto &[handle, p] : g_projectedStates) {
      Light l;
      l.hash = 0x70726f6a74657800ull ^ (uint64_t(handle) * 0x9e3779b97f4a7c15ull);
      if (!projectsLight(p.state))
        ++g_stats.notLights;
      else if (fromProjected(p.state, l))
        snapshot->projected.push_back(l);
      else
        ++g_stats.invalidProjected;
    }
    // unordered_map order is not stable across inserts.
    std::sort(snapshot->projected.begin(), snapshot->projected.end(),
              [](const Light &a, const Light &b) { return a.hash < b.hash; });
  }
  ++g_samples;
  if (g_published && g_published->styles == snapshot->styles &&
      std::memcmp(g_published->style, snapshot->style, sizeof(snapshot->style)) == 0 &&
      sameLights(g_published->dlights, snapshot->dlights) && sameLights(g_published->projected, snapshot->projected))
    return;
  g_published = snapshot;
  ++g_stats.published;
  const uint32_t sequence = ++g_sequence;
  {
    std::lock_guard<std::mutex> lock(g_snapshotLock);
    g_pending.emplace_back(sequence, std::move(snapshot));
    if (g_pending.size() > 64) // markers not arriving: the newest still win
      g_pending.pop_front();
  }
  char text[48];
  std::snprintf(text, sizeof(text), "openremix:lights %u", sequence);
  announce(text);
}

void activate(uint32_t sequence) {
  std::lock_guard<std::mutex> lock(g_snapshotLock);
  while (!g_pending.empty() && int32_t(sequence - g_pending.front().first) >= 0) {
    g_current = std::move(g_pending.front().second);
    g_pending.pop_front();
  }
}

std::shared_ptr<const Snapshot> current() {
  std::lock_guard<std::mutex> lock(g_snapshotLock);
  return g_current;
}

void report(uint32_t styled, uint32_t styledOff, uint32_t duplicates) {
  ++g_stats.frames;
  g_stats.styled += styled;
  g_stats.styledOff += styledOff;
  g_stats.duplicates += duplicates;
}

void dumpStatistics(FILE *out) {
  size_t dlights = 0, projected = 0, pending = 0, tracked = 0;
  {
    std::lock_guard<std::mutex> lock(g_snapshotLock);
    if (g_current) {
      dlights = g_current->dlights.size();
      projected = g_current->projected.size();
    }
    pending = g_pending.size();
  }
  {
    std::lock_guard<std::mutex> lock(g_projectedLock);
    tracked = g_projectedStates.size();
  }
  const float frames = float(std::max<uint32_t>(g_stats.frames.exchange(0), 1));
  fprintf(out, "engine lights: styles %s; dlights %s; projected textures %s\n", g_stylesStatus.load(),
          g_dlightsStatus.load(), g_projectedStatus.load());
  fprintf(out,
          "   per frame: styled map lights %.1f (off %.1f), SetLight copies of dlights dropped %.2f; now: dlights %zu, "
          "projected textures %zu (tracked %zu)\n",
          g_stats.styled.exchange(0) / frames, g_stats.styledOff.exchange(0) / frames,
          g_stats.duplicates.exchange(0) / frames, dlights, projected, tracked);
  fprintf(out,
          "   samples %u, snapshots published %u (pending %zu); flashlight updates %u, destroys %u, invalid states %u, "
          "dropped at map change %u\n",
          g_stats.samples.exchange(0), g_stats.published.exchange(0), pending, g_stats.updates.exchange(0),
          g_stats.destroys.exchange(0), g_stats.invalidProjected.exchange(0), g_stats.staleProjected.load());
#ifdef PROXY_GAME_GMOD
  fprintf(out, "   engine flashlight render iterations suppressed %u\n",
          g_flashlightIterationsSuppressed.exchange(0));
#else
  // Ortho and simple projections (projectsLight), counted per sample.
  fprintf(out, "   projections that are no light (orthographic, simple) %u; engine flashlight passes: off by "
               "r_flashlightrender 0 (the engine side's cvars)\n",
          g_stats.notLights.exchange(0));
#endif
}

} // namespace proxy::engine_lights
