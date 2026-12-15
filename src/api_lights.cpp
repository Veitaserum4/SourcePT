#include "api_lights.h"

#include <remix/remix_native_ext.h>

#include <windows.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <filesystem>
#include <mutex>
#include <unordered_map>
#include <vector>

namespace proxy::api_lights {
namespace {
struct Entry {
  Light light;
  uint64_t revision = 0, made = 0; // made: the revision the handle is of
  remixapi_LightHandle handle = nullptr;
  bool failed = false; // the runtime refused this revision
};

std::mutex g_mutex;
std::unordered_map<uint64_t, Entry> g_lights;
std::vector<remixapi_LightHandle> g_retired; // removed: destroyed by submit
uint64_t g_revision = 0;
std::atomic<uint32_t> g_drawn{0}, g_refused{0}, g_sets{0};

struct Vec {
  float x = 0, y = 0, z = 0;
};
Vec vec(const float v[3]) { return {v[0], v[1], v[2]}; }
remixapi_Float3D out(Vec v) { return {v.x, v.y, v.z}; }
float dot(Vec a, Vec b) { return a.x * b.x + a.y * b.y + a.z * b.z; }
Vec cross(Vec a, Vec b) { return {a.y * b.z - a.z * b.y, a.z * b.x - a.x * b.z, a.x * b.y - a.y * b.x}; }
Vec scaled(Vec a, float s) { return {a.x * s, a.y * s, a.z * s}; }
Vec minus(Vec a, Vec b) { return {a.x - b.x, a.y - b.y, a.z - b.z}; }
bool unit(Vec &v) {
  const float length = std::sqrt(dot(v, v));
  if (!std::isfinite(length) || !(length > 1e-6f))
    return false;
  v = scaled(v, 1 / length);
  return true;
}
// A unit vector across `d`.
Vec across(Vec d) {
  Vec v = cross(d, std::abs(d.z) < .9f ? Vec{0, 0, 1} : Vec{1, 0, 0});
  unit(v);
  return v;
}

// The light's frame: its direction, and the two axes across it (as given
// where they can be, made orthogonal).
struct Frame {
  Vec direction, x, y;
};
Frame frame(const Light &light) {
  Frame f;
  f.direction = vec(light.direction);
  if (!unit(f.direction))
    f.direction = {0, 0, -1};
  f.x = vec(light.xAxis);
  f.x = minus(f.x, scaled(f.direction, dot(f.x, f.direction)));
  if (!unit(f.x))
    f.x = across(f.direction);
  f.y = cross(f.direction, f.x);
  if (dot(f.y, vec(light.yAxis)) < 0)
    f.y = scaled(f.y, -1);
  return f;
}

bool finite(std::initializer_list<float> values) {
  for (float v : values)
    if (!std::isfinite(v))
      return false;
  return true;
}

bool valid(const Light &l) {
  if (l.type < kSphere || l.type >= kTypes)
    return false;
  if (!finite({l.position[0], l.position[1], l.position[2], l.radiance[0], l.radiance[1], l.radiance[2],
               l.direction[0], l.direction[1], l.direction[2], l.xAxis[0], l.xAxis[1], l.xAxis[2], l.yAxis[0],
               l.yAxis[1], l.yAxis[2], l.radius, l.width, l.height, l.length, l.angle, l.coneAngle, l.coneSoftness,
               l.focus, l.volumetric, l.yaw}))
    return false;
  for (float c : l.radiance)
    if (c < 0 || c > 1e12f)
      return false;
  if (l.volumetric < 0 || l.focus < 0)
    return false;
  switch (l.type) {
  case kSphere: return l.radius > 0;
  case kRect:
  case kDisk: return l.width > 0 && l.height > 0;
  case kCylinder: return l.radius > 0 && l.length > 0;
  case kDistant: return l.angle >= 0;
  default: return true;
  }
}

bool same(const Light &a, const Light &b) {
  const auto equal = [](const float *x, const float *y) { return x[0] == y[0] && x[1] == y[1] && x[2] == y[2]; };
  return a.type == b.type && equal(a.position, b.position) && equal(a.radiance, b.radiance) &&
         equal(a.direction, b.direction) && equal(a.xAxis, b.xAxis) && equal(a.yAxis, b.yAxis) &&
         a.radius == b.radius && a.width == b.width && a.height == b.height && a.length == b.length &&
         a.angle == b.angle && a.shaped == b.shaped && a.coneAngle == b.coneAngle &&
         a.coneSoftness == b.coneSoftness && a.focus == b.focus && a.volumetric == b.volumetric && a.yaw == b.yaw &&
         a.texture == b.texture && a.ies == b.ies;
}

// A dome's image: an absolute path as it is, another under the game's
// directory (garrysmod/, as the map light editor finds it).
std::wstring texturePath(const std::string &name) {
  if (name.empty())
    return {};
  std::wstring wide(name.size(), L'\0');
  const int count =
      MultiByteToWideChar(CP_UTF8, 0, name.data(), static_cast<int>(name.size()), wide.data(), static_cast<int>(wide.size()));
  wide.resize(count > 0 ? count : 0);
  std::filesystem::path path(wide);
  if (path.is_absolute())
    return path.wstring();
  wchar_t exe[MAX_PATH] = {};
  GetModuleFileNameW(nullptr, exe, MAX_PATH);
  std::filesystem::path root = std::filesystem::path(exe).parent_path();
  std::error_code ec;
  // (64-bit builds run from bin/win64.)
  for (int up = 0; up < 3 && !std::filesystem::is_directory(root / L"garrysmod", ec); ++up)
    root = root.parent_path();
  return (root / L"garrysmod" / path).wstring();
}

uint64_t hashOf(uint64_t id, int32_t type) {
  uint64_t x = (id ^ (static_cast<uint64_t>(type) << 56)) + 0x4c55414c49474854ull; // splitmix64
  x = (x ^ (x >> 30)) * 0xbf58476d1ce4e5b9ull;
  x = (x ^ (x >> 27)) * 0x94d049bb133111ebull;
  return (x ^ (x >> 31)) | 1;
}

remixapi_LightHandle create(remixapi_Interface &api, uint64_t id, const Light &l) {
  const Frame f = frame(l);
  remixapi_LightInfoLightShaping shaping = {};
  shaping.direction = out(f.direction);
  shaping.coneAngleDegrees = std::clamp(l.coneAngle, 0.f, 180.f);
  shaping.coneSoftness = std::clamp(l.coneSoftness, 0.f, 1.f);
  shaping.focusExponent = l.focus;
  const remixapi_Bool shaped = l.shaped ? 1 : 0;
  const remixapi_Float3D position = {l.position[0], l.position[1], l.position[2]};

  remixapi_LightInfoIesProfileEXT ies = {};
  ies.sType = REMIXAPI_STRUCT_TYPE_LIGHT_INFO_IES_PROFILE_EXT;
  ies.data = l.ies.data();
  ies.size = l.ies.size();
  void *tail = !l.ies.empty() && l.type != kDistant && l.type != kDome ? &ies : nullptr;

  remixapi_LightInfoSphereEXT sphere = {};
  remixapi_LightInfoRectEXT rect = {};
  remixapi_LightInfoDiskEXT disk = {};
  remixapi_LightInfoCylinderEXT cylinder = {};
  remixapi_LightInfoDistantEXT distant = {};
  remixapi_LightInfoDomeEXT dome = {};
  std::wstring texture;
  remixapi_LightInfo info = {};
  info.sType = REMIXAPI_STRUCT_TYPE_LIGHT_INFO;
  info.hash = hashOf(id, l.type);
  info.radiance = {l.radiance[0], l.radiance[1], l.radiance[2]};
  switch (l.type) {
  case kSphere:
    sphere.sType = REMIXAPI_STRUCT_TYPE_LIGHT_INFO_SPHERE_EXT;
    sphere.pNext = tail;
    sphere.position = position;
    sphere.radius = l.radius;
    sphere.shaping_hasvalue = shaped;
    sphere.shaping_value = shaping;
    sphere.volumetricRadianceScale = l.volumetric;
    info.pNext = &sphere;
    break;
  case kRect:
    rect.sType = REMIXAPI_STRUCT_TYPE_LIGHT_INFO_RECT_EXT;
    rect.pNext = tail;
    rect.position = position;
    rect.xAxis = out(f.x);
    rect.xSize = l.width;
    rect.yAxis = out(f.y);
    rect.ySize = l.height;
    rect.direction = out(f.direction);
    rect.shaping_hasvalue = shaped;
    rect.shaping_value = shaping;
    rect.volumetricRadianceScale = l.volumetric;
    info.pNext = &rect;
    break;
  case kDisk:
    disk.sType = REMIXAPI_STRUCT_TYPE_LIGHT_INFO_DISK_EXT;
    disk.pNext = tail;
    disk.position = position;
    disk.xAxis = out(f.x);
    disk.xRadius = l.width * .5f;
    disk.yAxis = out(f.y);
    disk.yRadius = l.height * .5f;
    disk.direction = out(f.direction);
    disk.shaping_hasvalue = shaped;
    disk.shaping_value = shaping;
    disk.volumetricRadianceScale = l.volumetric;
    info.pNext = &disk;
    break;
  case kCylinder: {
    Vec axis = vec(l.xAxis);
    if (!unit(axis))
      axis = {1, 0, 0};
    cylinder.sType = REMIXAPI_STRUCT_TYPE_LIGHT_INFO_CYLINDER_EXT;
    cylinder.pNext = tail;
    cylinder.position = position;
    cylinder.radius = l.radius;
    cylinder.axis = out(axis);
    cylinder.axisLength = l.length;
    cylinder.volumetricRadianceScale = l.volumetric;
    info.pNext = &cylinder;
    break;
  }
  case kDistant:
    distant.sType = REMIXAPI_STRUCT_TYPE_LIGHT_INFO_DISTANT_EXT;
    distant.direction = out(f.direction);
    distant.angularDiameterDegrees = std::clamp(l.angle, .01f, 45.f);
    distant.volumetricRadianceScale = l.volumetric;
    info.pNext = &distant;
    break;
  case kDome: {
    // The image's up is Source's: as the wrapper's own sky dome, turned by
    // the yaw.
    const float a = l.yaw * 3.14159265f / 180, c = std::cos(a), s = std::sin(a);
    dome.sType = REMIXAPI_STRUCT_TYPE_LIGHT_INFO_DOME_EXT;
    dome.transform = {{{c, 0, -s, 0}, {s, 0, c, 0}, {0, 1, 0, 0}}};
    texture = texturePath(l.texture);
    dome.colorTexture = texture.empty() ? nullptr : texture.c_str();
    info.pNext = &dome;
    break;
  }
  default: return nullptr;
  }
  remixapi_LightHandle handle = nullptr;
  return api.CreateLight && api.CreateLight(&info, &handle) == REMIXAPI_ERROR_CODE_SUCCESS ? handle : nullptr;
}
} // namespace

bool set(uint64_t id, const Light &light) {
  if (!valid(light))
    return false;
  std::lock_guard lock(g_mutex);
  ++g_sets;
  const auto [found, added] = g_lights.try_emplace(id);
  Entry &entry = found->second;
  if (!added && same(entry.light, light))
    return true; // set again as it is (a script's every frame)
  if (!added && entry.light.type != light.type && entry.handle) {
    // Another kind of light under the id (an entity index used again): a
    // light of its own, not the old one changed in place.
    g_retired.push_back(entry.handle);
    entry.handle = nullptr;
    entry.made = 0;
  }
  entry.light = light;
  entry.revision = ++g_revision;
  entry.failed = false;
  return true;
}

void remove(uint64_t id) {
  std::lock_guard lock(g_mutex);
  const auto found = g_lights.find(id);
  if (found == g_lights.end())
    return;
  if (found->second.handle)
    g_retired.push_back(found->second.handle);
  g_lights.erase(found);
}

void clear() {
  std::lock_guard lock(g_mutex);
  for (auto &[id, entry] : g_lights)
    if (entry.handle)
      g_retired.push_back(entry.handle);
  g_lights.clear();
}

uint32_t count() {
  std::lock_guard lock(g_mutex);
  return static_cast<uint32_t>(g_lights.size());
}

bool submit(remixapi_Interface &api) {
  std::lock_guard lock(g_mutex);
  for (remixapi_LightHandle handle : g_retired)
    if (api.DestroyLight)
      api.DestroyLight(handle);
  g_retired.clear();
  bool dome = false;
  uint32_t drawn = 0;
  for (auto &[id, entry] : g_lights) {
    if (entry.made != entry.revision && !entry.failed) {
      // CreateLight under a hash it has replaces that light in place (the
      // same handle).
      if (const remixapi_LightHandle handle = create(api, id, entry.light)) {
        entry.handle = handle;
        entry.made = entry.revision;
      } else {
        entry.failed = true; // as it was until it is set again
        ++g_refused;
      }
    }
    if (!entry.handle)
      continue;
    api.DrawLightInstance(entry.handle);
    dome |= entry.light.type == kDome && entry.made == entry.revision;
    ++drawn;
  }
  g_drawn = drawn;
  return dome;
}

void dumpStatistics(FILE *out) {
  fprintf(out, "Script lights (sourcept.SetLight): %u held, %u drawn in the last frame, %u set calls, %u refused by the runtime\n",
          count(), g_drawn.load(), g_sets.load(), g_refused.load());
}

} // namespace proxy::api_lights
