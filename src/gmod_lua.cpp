// Garry's Mod: the `sourcept` table in the client's Lua state, what scripts
// reach the wrapper through (the light tools' entities: gmod/addon).
//
//   sourcept.Version                    a number, raised as the table grows
//   sourcept.LightTypes                 { "sphere", "rect", "disk", "cylinder", "distant", "dome" }
//   sourcept.SetLight(id, light)        makes the light `id` or changes it; false when it cannot be made
//   sourcept.RemoveLight(id)
//   sourcept.ClearLights()
//   sourcept.LightCount()
//   sourcept.GetSkyState()              NUMOS sky state table (available, enabled, light, lightDirection, ...), or nil
//   sourcept.IsSkyEnabled()             true when NUMOS sky rendered last frame
//   sourcept.SetSkyLights(lights)       sets NUMOS sun/moon directions ({ sun = Vector, moon = Vector, moonPhase = n }), or nil to restore time of day
//   sourcept.SetSkySun(dir)             sets NUMOS sun direction (Vector toward the sun), or nil to restore time of day
//
// id: a number or a string. light: a table,
//   type        one of LightTypes ("sphere")
//   pos         Vector, Source units
//   radiance    Vector (the runtime's units), or color (0..255) and brightness
//   angles      Angle: the direction is its forward, the axes its right and up
//   dir, xAxis, yAxis   Vectors, in place of angles (a cylinder's length runs along xAxis)
//   radius      sphere, cylinder
//   width, height       rect: its sizes; disk: its two diameters
//   length      cylinder
//   angle       distant: angular diameter, degrees
//   coneAngle, coneSoftness, focus   shaping (sphere, rect, disk): a spot light
//   volumetric  volumetric radiance scale (1)
//   texture, yaw        dome: a lat-long image (a path, absolute or under garrysmod/) and its turn in degrees
//   ies         the text of an IES profile
// A light stays until it is removed, the map changes or the client's Lua
// state goes.
//
// The state is reached through lua_shared.dll: ILuaShared (LUASHARED003) gives
// the client's ILuaBase, whose PushCFunction and Call (slots binary modules
// are built against) run registerTable with the lua_State, and everything else
// is lua_shared's exported Lua C API. Main thread only.
//
// OPENREMIX_PROXY_LUA=0 leaves the state alone.
#include "gmod_lua.h"

#include "api_lights.h"
#include "diag.h"
#include "engine_hooks.h"
#include "game.h"

#include <remix/remix_c.h>
#if __has_include(<remix/remix_sky_ext.h>)
#include <remix/remix_sky_ext.h>
#else
#define REMIXAPI_SKY_LIGHTS_SUN_EXT 0x1u
#define REMIXAPI_SKY_LIGHTS_MOON_EXT 0x2u
typedef struct remixapi_SkyLightsEXT {
  uint32_t structSize;
  uint32_t version;
  uint32_t flags;
  float sunDirection[3];
  float moonDirection[3];
  float moonPhase;
} remixapi_SkyLightsEXT;
typedef struct remixapi_SkyStateEXT {
  uint32_t structSize;
  uint32_t version;
  uint32_t flags;
  uint32_t light;
  float lightDirection[3];
  float timeOfDayHours;
  float weatherTransition;
  float cloudCoverage;
  float precipitation;
  float reserved;
  char weatherPreset[32];
} remixapi_SkyStateEXT;
typedef remixapi_ErrorCode(REMIXAPI_PTR *PFN_remixapi_SetSkyLightsEXT)(const remixapi_SkyLightsEXT *lights);
typedef remixapi_ErrorCode(REMIXAPI_PTR *PFN_remixapi_GetSkyStateEXT)(remixapi_SkyStateEXT *state);
#endif

#include <windows.h>

#include <atomic>
#include <cstring>
#include <string>
#include <type_traits>

namespace proxy::gmod_lua {
namespace {
struct lua_State;
using lua_CFunction = int (*)(lua_State *);
constexpr int kGlobals = -10002; // LUA_GLOBALSINDEX
constexpr int kTypeNil = 0, kTypeString = 4;
constexpr double kVersion = 2;

struct Api {
  int (*gettop)(lua_State *);
  void (*settop)(lua_State *, int);
  void (*pushstring)(lua_State *, const char *);
  void (*pushboolean)(lua_State *, int);
  void (*pushnumber)(lua_State *, double);
  void (*pushcclosure)(lua_State *, lua_CFunction, int);
  void (*createtable)(lua_State *, int, int);
  void (*rawget)(lua_State *, int);
  void (*setfield)(lua_State *, int, const char *);
  double (*tonumber)(lua_State *, int);
  const char *(*tolstring)(lua_State *, int, size_t *);
  int (*type)(lua_State *, int);
  int (*loadbuffer)(lua_State *, const char *, size_t, const char *);
  int (*pcall)(lua_State *, int, int, int);
} g_lua;
void *g_shared = nullptr; // ILuaShared
std::atomic<uint32_t> g_registered{0};
std::atomic<int> g_state{0}; // 0 not tried, 1 ready, -1 unavailable
std::atomic<bool> g_skyLightsSet{false};
char g_error[200] = {};

PFN_remixapi_GetSkyStateEXT skyStateFn() {
  static PFN_remixapi_GetSkyStateEXT fn = nullptr;
  if (!fn) {
    if (HMODULE m = game::runtimeModule())
      fn = reinterpret_cast<PFN_remixapi_GetSkyStateEXT>(GetProcAddress(m, "remixapi_GetSkyStateEXT"));
  }
  return fn;
}

PFN_remixapi_SetSkyLightsEXT skyLightsFn() {
  static PFN_remixapi_SetSkyLightsEXT fn = nullptr;
  if (!fn) {
    if (HMODULE m = game::runtimeModule())
      fn = reinterpret_cast<PFN_remixapi_SetSkyLightsEXT>(GetProcAddress(m, "remixapi_SetSkyLightsEXT"));
  }
  return fn;
}

void clearSkyLights() {
  if (!g_skyLightsSet.exchange(false))
    return;
  if (auto fn = skyLightsFn())
    fn(nullptr);
}

// The script side of the table: SetLight's table in SetLightRaw's terms.
const char kScript[] = R"lua(
local st = sourcept
local raw, rawRemove = st.SetLightRaw, st.RemoveLightRaw
local kinds = { sphere = 1, rect = 2, disk = 3, cylinder = 4, distant = 5, dome = 6 }
st.LightTypes = { "sphere", "rect", "disk", "cylinder", "distant", "dome" }
local zero, down = Vector(0, 0, 0), Vector(0, 0, -1)
local function key(id)
  if isstring(id) then return 4294967296 + tonumber(util.CRC(id)) end
  return id
end
function st.SetLight(id, t)
  local kind = kinds[t.type or "sphere"]
  if not kind then error("sourcept.SetLight: unknown light type " .. tostring(t.type), 2) end
  local p, r = t.pos or zero, t.radiance
  if not r then
    local c, b = t.color or color_white, t.brightness or 1
    r = Vector(c.r / 255 * b, c.g / 255 * b, c.b / 255 * b)
  end
  local d, x, y, a = t.dir, t.xAxis, t.yAxis, t.angles
  if a then d, x, y = d or a:Forward(), x or a:Right(), y or a:Up() end
  d, x, y = d or down, x or zero, y or zero
  local cone, focus = t.coneAngle or 180, t.focus or 0
  return raw(key(id), kind, t.texture, t.ies, p.x, p.y, p.z, r.x, r.y, r.z, d.x, d.y, d.z, x.x, x.y, x.z,
    y.x, y.y, y.z, t.radius or 4, t.width or 16, t.height or 16, t.length or 32, t.angle or 0.53,
    (cone < 180 or focus > 0) and 1 or 0, cone, t.coneSoftness or 0, focus, t.volumetric or 1, t.yaw or 0)
end
function st.RemoveLight(id) rawRemove(key(id)) end
local rawSkyState, rawSkyLights = st.GetSkyStateRaw, st.SetSkyLightsRaw
function st.GetSkyState()
  local available, enabled, light, lx, ly, lz, tod, trans, cloud, precip, preset = rawSkyState()
  if available == nil then return nil end
  return {
    available = available,
    enabled = enabled,
    light = light,
    lightDirection = Vector(lx, ly, lz),
    timeOfDayHours = tod,
    weatherTransition = trans,
    cloudCoverage = cloud,
    precipitation = precip,
    weatherPreset = preset,
  }
end
function st.IsSkyEnabled()
  local _, enabled = rawSkyState()
  return enabled == true
end
function st.SetSkyLights(t)
  if not t then return rawSkyLights(0) end
  local flags = 0
  local s, m = t.sun, t.moon
  if s then flags = flags + 1 else s = zero end
  if m then flags = flags + 2 else m = zero end
  if flags == 0 then return rawSkyLights(0) end
  return rawSkyLights(flags, s.x, s.y, s.z, m.x, m.y, m.z, t.moonPhase or -1)
end
function st.SetSkySun(dir)
  if not dir then return rawSkyLights(0) end
  return rawSkyLights(1, dir.x, dir.y, dir.z, 0, 0, 0, -1)
end
local rawPrimaryHidden = st.SetPrimaryHiddenRaw
function st.SetPrimaryHidden(enable)
  rawPrimaryHidden(enable and 1 or 0)
end
)lua";

uint64_t lightId(lua_State *L, int index) { return static_cast<uint64_t>(static_cast<int64_t>(g_lua.tonumber(L, index))); }

std::string text(lua_State *L, int index) {
  if (g_lua.type(L, index) != kTypeString)
    return {};
  size_t size = 0;
  const char *data = g_lua.tolstring(L, index, &size);
  return data ? std::string(data, size) : std::string();
}

// SetLightRaw(id, type, texture, ies, 26 numbers): see kScript.
int setLightRaw(lua_State *L) {
  api_lights::Light light;
  bool ok = g_lua.gettop(L) >= 30;
  if (ok) {
    light.type = static_cast<int32_t>(g_lua.tonumber(L, 2));
    light.texture = text(L, 3);
    light.ies = text(L, 4);
    float n[26];
    for (int i = 0; i < 26; ++i)
      n[i] = static_cast<float>(g_lua.tonumber(L, 5 + i));
    std::memcpy(light.position, n, 12);
    std::memcpy(light.radiance, n + 3, 12);
    std::memcpy(light.direction, n + 6, 12);
    std::memcpy(light.xAxis, n + 9, 12);
    std::memcpy(light.yAxis, n + 12, 12);
    light.radius = n[15];
    light.width = n[16];
    light.height = n[17];
    light.length = n[18];
    light.angle = n[19];
    light.shaped = n[20] != 0;
    light.coneAngle = n[21];
    light.coneSoftness = n[22];
    light.focus = n[23];
    light.volumetric = n[24];
    light.yaw = n[25];
    ok = api_lights::set(lightId(L, 1), light);
  }
  g_lua.pushboolean(L, ok);
  return 1;
}

int removeLightRaw(lua_State *L) {
  if (g_lua.gettop(L) >= 1)
    api_lights::remove(lightId(L, 1));
  return 0;
}

int clearLights(lua_State *) {
  api_lights::clear();
  return 0;
}

int lightCount(lua_State *L) {
  g_lua.pushnumber(L, api_lights::count());
  return 1;
}

int getSkyStateRaw(lua_State *L) {
  auto fn = skyStateFn();
  if (!fn)
    return 0;
  remixapi_SkyStateEXT state = {};
  state.structSize = sizeof(state);
  state.version = 1;
  if (fn(&state) != REMIXAPI_ERROR_CODE_SUCCESS)
    return 0;
  state.weatherPreset[sizeof(state.weatherPreset) - 1] = '\0';
  g_lua.pushboolean(L, (state.flags & 1u) != 0);
  g_lua.pushboolean(L, (state.flags & 2u) != 0);
  g_lua.pushnumber(L, state.light);
  g_lua.pushnumber(L, state.lightDirection[0]);
  g_lua.pushnumber(L, state.lightDirection[1]);
  g_lua.pushnumber(L, state.lightDirection[2]);
  g_lua.pushnumber(L, state.timeOfDayHours);
  g_lua.pushnumber(L, state.weatherTransition);
  g_lua.pushnumber(L, state.cloudCoverage);
  g_lua.pushnumber(L, state.precipitation);
  g_lua.pushstring(L, state.weatherPreset);
  return 11;
}

int setSkyLightsRaw(lua_State *L) {
  auto fn = skyLightsFn();
  if (!fn) {
    g_lua.pushboolean(L, 0);
    return 1;
  }
  const uint32_t flags = g_lua.gettop(L) >= 1 ? static_cast<uint32_t>(g_lua.tonumber(L, 1)) : 0u;
  if (flags == 0) {
    const bool ok = fn(nullptr) == REMIXAPI_ERROR_CODE_SUCCESS;
    if (ok)
      g_skyLightsSet = false;
    g_lua.pushboolean(L, ok);
    return 1;
  }
  bool ok = false;
  if (g_lua.gettop(L) >= 8) {
    remixapi_SkyLightsEXT lights = {};
    lights.structSize = sizeof(lights);
    lights.version = 1;
    lights.flags = flags & (REMIXAPI_SKY_LIGHTS_SUN_EXT | REMIXAPI_SKY_LIGHTS_MOON_EXT);
    lights.sunDirection[0] = static_cast<float>(g_lua.tonumber(L, 2));
    lights.sunDirection[1] = static_cast<float>(g_lua.tonumber(L, 3));
    lights.sunDirection[2] = static_cast<float>(g_lua.tonumber(L, 4));
    lights.moonDirection[0] = static_cast<float>(g_lua.tonumber(L, 5));
    lights.moonDirection[1] = static_cast<float>(g_lua.tonumber(L, 6));
    lights.moonDirection[2] = static_cast<float>(g_lua.tonumber(L, 7));
    lights.moonPhase = static_cast<float>(g_lua.tonumber(L, 8));
    ok = fn(&lights) == REMIXAPI_ERROR_CODE_SUCCESS;
    if (ok)
      g_skyLightsSet = true;
  }
  g_lua.pushboolean(L, ok);
  return 1;
}

int setPrimaryHiddenRaw(lua_State *L) {
  const bool on = g_lua.gettop(L) >= 1 && g_lua.tonumber(L, 1) != 0;
  engine::marker(on ? "openremix:primary_hidden 1" : "openremix:primary_hidden 0");
  return 0;
}

// Run in the client's state each view: makes the table where there is none
// (a new state: a map was loaded).
int registerTable(lua_State *L) {
  g_lua.pushstring(L, "sourcept");
  g_lua.rawget(L, kGlobals);
  const bool present = g_lua.type(L, -1) != kTypeNil;
  g_lua.settop(L, 0);
  if (present)
    return 0;
  api_lights::clear(); // the last state's
  clearSkyLights();
  g_lua.createtable(L, 0, 14);
  const auto function = [&](const char *name, lua_CFunction f) {
    g_lua.pushcclosure(L, f, 0);
    g_lua.setfield(L, -2, name);
  };
  function("SetLightRaw", setLightRaw);
  function("RemoveLightRaw", removeLightRaw);
  function("ClearLights", clearLights);
  function("LightCount", lightCount);
  function("GetSkyStateRaw", getSkyStateRaw);
  function("SetSkyLightsRaw", setSkyLightsRaw);
  function("SetPrimaryHiddenRaw", setPrimaryHiddenRaw);
  g_lua.pushnumber(L, kVersion);
  g_lua.setfield(L, -2, "Version");
  g_lua.setfield(L, kGlobals, "sourcept");
  if (g_lua.loadbuffer(L, kScript, sizeof(kScript) - 1, "sourcept") != 0 || g_lua.pcall(L, 0, 0, 0) != 0) {
    const char *message = g_lua.tolstring(L, -1, nullptr);
    std::snprintf(g_error, sizeof(g_error), "%s", message ? message : "?");
    diag::stage("gmod_lua: the sourcept script failed: %s", g_error);
  }
  g_lua.settop(L, 0);
  ++g_registered;
  return 0;
}

bool resolve() {
  char v[8] = {};
  if (GetEnvironmentVariableA("OPENREMIX_PROXY_LUA", v, sizeof(v)) && v[0] == '0')
    return false;
  const HMODULE module = GetModuleHandleA("lua_shared.dll");
  if (!module)
    return false;
  bool all = true;
  const auto get = [&](auto &function, const char *name) {
    function = reinterpret_cast<std::remove_reference_t<decltype(function)>>(GetProcAddress(module, name));
    all &= function != nullptr;
  };
  get(g_lua.gettop, "lua_gettop");
  get(g_lua.settop, "lua_settop");
  get(g_lua.pushstring, "lua_pushstring");
  get(g_lua.pushboolean, "lua_pushboolean");
  get(g_lua.pushnumber, "lua_pushnumber");
  get(g_lua.pushcclosure, "lua_pushcclosure");
  get(g_lua.createtable, "lua_createtable");
  get(g_lua.rawget, "lua_rawget");
  get(g_lua.setfield, "lua_setfield");
  get(g_lua.tonumber, "lua_tonumber");
  get(g_lua.tolstring, "lua_tolstring");
  get(g_lua.type, "lua_type");
  get(g_lua.loadbuffer, "luaL_loadbuffer");
  get(g_lua.pcall, "lua_pcall");
  using CreateInterfaceFn = void *(*)(const char *, int *);
  const auto factory = reinterpret_cast<CreateInterfaceFn>(GetProcAddress(module, "CreateInterface"));
  g_shared = all && factory ? factory("LUASHARED003", nullptr) : nullptr;
  diag::stage("gmod_lua: lua_shared.dll %s", g_shared ? "ready" : "unavailable");
  return g_shared != nullptr;
}
} // namespace

void poll() {
  int state = g_state.load();
  if (state == 0) {
    state = resolve() ? 1 : -1;
    g_state = state;
  }
  if (state < 0)
    return;
  // ILuaShared slot 6: ILuaInterface *GetLuaInterface(unsigned char state);
  // 0 is the client's. Null between maps.
  using GetFn = void *(*)(void *, unsigned char);
  void *lua = reinterpret_cast<GetFn>((*static_cast<void ***>(g_shared))[6])(g_shared, 0);
  if (!lua) {
    if (api_lights::count())
      api_lights::clear();
    clearSkyLights();
    return;
  }
  // ILuaBase slot 32: PushCFunction(lua_CFunction); slot 10: Call(args, results).
  void **vtable = *static_cast<void ***>(lua);
  reinterpret_cast<void (*)(void *, lua_CFunction)>(vtable[32])(lua, registerTable);
  reinterpret_cast<void (*)(void *, int, int)>(vtable[10])(lua, 0, 0);
}

void dumpStatistics(FILE *out) {
  const int state = g_state.load();
  fprintf(out, "Lua (the sourcept table): %s, registered in %u states%s%s; sky API %s/%s (sun override %s)\n",
          state > 0 ? "ready" : state < 0 ? "unavailable" : "not tried", g_registered.load(),
          g_error[0] ? "; script error: " : "", g_error, skyStateFn() ? "state" : "no-state",
          skyLightsFn() ? "lights" : "no-lights", g_skyLightsSet.load() ? "on" : "off");
}

} // namespace proxy::gmod_lua
