// HL2VR (Half-Life 2: VR Mod) on SourcePT: an OpenVR runtime of its own
// (bin/openvr_api.dll) over the OpenRemix runtime's OpenXR session.
//
// The mod is an OpenVR application: it reads the headset and controllers,
// renders both eyes and hands them to SteamVR. On SourcePT the runtime renders
// the headset's eyes itself, from one path-traced view: its OpenXR session is
// the only one, owned by the bridge host (bridge/src/host/xr.cpp), and this
// library answers the mod's OpenVR calls from it (bridge/src/common/xr.h).
//
// - Both eyes are reported at the head (no interpupillary distance) with the
//   union of the eyes' fields of view: the mod's left eye pass is then the
//   head's one view the runtime traces (src/d3d_hooks.cpp takes it).
// - Frames: the mod's DXVK stand-in (dxvk_d3d9.cpp) asks for each frame's head
//   poses (SourcePT_OpenVRPoses); that begins the headset's frame (paced by it)
//   and samples it, so the poses the game renders with are the frame's. Without
//   the stand-in, WaitGetPoses does.
// - Input: the mod's action manifest and the binding file it ships for the
//   controllers bound, evaluated here (the binding modes the mod uses).
// - Submit and the overlays do nothing: the runtime shows its own eyes.
//
// Every method of every interface exists (openvr_stubs.h, generated): those
// not answered here log their first call (openvr_shim.log) and return zero.
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <map>
#include <mutex>
#include <set>
#include <sstream>
#include <string>
#include <vector>
#include <share.h>

#define VR_API_EXPORT 1 // openvr.h declares the exports as this library's own
#include "openvr.h"

#include "common/xr.h"
#include "json.h"

namespace shim {
void log(const char *format, ...);
void firstCall(const char *name);
} // namespace shim
#define SHIM_FIRST_CALL(name) shim::firstCall(name)
#include "openvr_stubs.h"

static_assert(sizeof(vr::TrackedDevicePose_t) == 80, "HL2VR's interop passes 80-byte poses");

namespace shim {
namespace {

// --- log -------------------------------------------------------------------

std::mutex g_logMutex;
FILE *g_log = nullptr;

std::string moduleDir() {
  char path[MAX_PATH] = {};
  HMODULE self = nullptr;
  GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                     reinterpret_cast<LPCSTR>(&moduleDir), &self);
  GetModuleFileNameA(self, path, MAX_PATH);
  std::string dir = path;
  const size_t slash = dir.find_last_of("\\/");
  return slash == std::string::npos ? std::string() : dir.substr(0, slash + 1);
}

} // namespace

void log(const char *format, ...) {
  std::lock_guard lock(g_logMutex);
  if (!g_log) {
    g_log = _fsopen((moduleDir() + "openvr_shim.log").c_str(), "w", _SH_DENYNO);
    if (!g_log)
      return;
  }
  fprintf(g_log, "%8lu ", GetTickCount());
  va_list args;
  va_start(args, format);
  vfprintf(g_log, format, args);
  va_end(args);
  fputc('\n', g_log);
  fflush(g_log);
}

void firstCall(const char *name) {
  static std::mutex mutex;
  static std::set<std::string> seen;
  {
    std::lock_guard lock(mutex);
    if (!seen.insert(name).second)
      return;
  }
  log("first call: %s (not answered)", name);
}

namespace {

// --- the bridge ------------------------------------------------------------

using XrStartFn = int(__stdcall *)(bridge::xr::StartReply *);
using XrFrameFn = int(__stdcall *)(bridge::xr::Snapshot *);
using XrHapticFn = int(__stdcall *)(uint32_t, float, float, float);
using XrUiLayerFn = int(__stdcall *)(const bridge::xr::UiLayerArgs *);

struct Bridge {
  XrStartFn start = nullptr;
  XrFrameFn frame = nullptr;
  XrHapticFn haptic = nullptr;
  XrUiLayerFn uiLayer = nullptr;
  bool resolve() {
    if (start)
      return true;
    const HMODULE module = GetModuleHandleA("remix_bridge.dll");
    if (!module)
      return false;
    start = reinterpret_cast<XrStartFn>(GetProcAddress(module, "openremix_bridge_XrStart"));
    frame = reinterpret_cast<XrFrameFn>(GetProcAddress(module, "openremix_bridge_XrFrame"));
    haptic = reinterpret_cast<XrHapticFn>(GetProcAddress(module, "openremix_bridge_XrHaptic"));
    uiLayer = reinterpret_cast<XrUiLayerFn>(GetProcAddress(module, "openremix_bridge_XrUiLayer"));
    if (!start || !frame || !haptic) {
      start = nullptr;
      return false;
    }
    return true;
  }
} g_bridge;

// --- state -----------------------------------------------------------------

constexpr vr::TrackedDeviceIndex_t kHmd = 0, kLeft = 1, kRight = 2;
constexpr vr::VRInputValueHandle_t kSourceLeft = 1, kSourceRight = 2, kSourceHead = 3;
constexpr uint32_t kDefaultEye = 2048;

std::recursive_mutex g_mutex; // everything below
bool g_started = false;
uint32_t g_startTries = 0;
bridge::xr::StartReply g_start{};
bridge::xr::Snapshot g_snap{};
std::atomic<bool> g_stubDriven{false};
uint32_t g_lastIndex = ~0u;
vr::ETrackingUniverseOrigin g_universe = vr::TrackingUniverseStanding;
double g_refreshRate = 90;
int64_t g_lastDisplayTime = 0;
uint64_t g_frames = 0;
uint32_t g_initToken = 0;
// Bring-up: how the game reads poses (counted, said with the frame log).
std::atomic<uint32_t> g_waitPoses{0}, g_lastPoses{0}, g_absolutePoses{0}, g_poseActions{0}, g_devicePose{0},
    g_poseRequests{0};

bool ensureStarted() {
  if (g_started)
    return true;
  // Tried a few times early, then once a second's worth of frames.
  if (g_startTries > 8 && (g_startTries % 90) != 0) {
    ++g_startTries;
    return false;
  }
  ++g_startTries;
  if (!g_bridge.resolve())
    return false;
  bridge::xr::StartReply reply{};
  reply.structSize = sizeof(reply);
  const int result = g_bridge.start(&reply);
  if (result != 0 || !reply.ok) {
    if (g_startTries <= 2)
      log("XrStart: %d (the bridge not started yet, or no XR session: rtx.native.xr.enable)", result);
    return false;
  }
  g_start = reply;
  g_started = true;
  log("XrStart: %s, %ux%u per eye", reply.system, reply.eyeWidth, reply.eyeHeight);
  return true;
}

void beginFrame() {
  std::lock_guard lock(g_mutex);
  if (!ensureStarted())
    return;
  bridge::xr::Snapshot snap{};
  snap.structSize = sizeof(snap);
  const int result = g_bridge.frame(&snap);
  static uint32_t calls = 0;
  if ((calls++ % 300) == 0)
    log("frame %u: XrFrame %d, valid %u, render %u, time %lld, head %.3f %.3f %.3f | reads: WaitGetPoses %u, "
        "GetLastPoses %u, DeviceToAbsolute %u, pose actions %u, device pose %u", calls, result, snap.valid,
        snap.shouldRender, static_cast<long long>(snap.displayTime), snap.head[0], snap.head[1], snap.head[2],
        g_waitPoses.load(), g_lastPoses.load(), g_absolutePoses.load(), g_poseActions.load(), g_devicePose.load());
  if (result != 0 && !snap.valid)
    return;
  if (g_lastDisplayTime && snap.displayTime > g_lastDisplayTime) {
    const double hz = 1e9 / double(snap.displayTime - g_lastDisplayTime);
    if (hz > 30 && hz < 400)
      g_refreshRate = g_refreshRate * 0.95 + hz * 0.05;
  }
  g_lastDisplayTime = snap.displayTime;
  g_snap = snap;
  if (g_frames++ == 0)
    log("first frame: head %.2f %.2f %.2f, fov %.2f %.2f %.2f %.2f, profile %u", snap.head[0], snap.head[1],
        snap.head[2], snap.fov[0][0], snap.fov[0][1], snap.fov[0][2], snap.fov[0][3], snap.profile);
}

// --- math ------------------------------------------------------------------

vr::HmdMatrix34_t identity34() {
  vr::HmdMatrix34_t m{};
  m.m[0][0] = m.m[1][1] = m.m[2][2] = 1;
  return m;
}

vr::HmdMatrix34_t matrix(const float p[7]) {
  const float x = p[3], y = p[4], z = p[5], w = p[6];
  vr::HmdMatrix34_t m{};
  m.m[0][0] = 1 - 2 * (y * y + z * z), m.m[0][1] = 2 * (x * y - z * w), m.m[0][2] = 2 * (x * z + y * w);
  m.m[1][0] = 2 * (x * y + z * w), m.m[1][1] = 1 - 2 * (x * x + z * z), m.m[1][2] = 2 * (y * z - x * w);
  m.m[2][0] = 2 * (x * z - y * w), m.m[2][1] = 2 * (y * z + x * w), m.m[2][2] = 1 - 2 * (x * x + y * y);
  m.m[0][3] = p[0], m.m[1][3] = p[1], m.m[2][3] = p[2];
  return m;
}

vr::TrackedDevicePose_t pose(const float p[7], const float *linear, const float *angular, bool valid,
                             bool connected) {
  vr::TrackedDevicePose_t out{};
  out.bDeviceIsConnected = connected;
  out.bPoseIsValid = valid;
  out.eTrackingResult = valid ? vr::TrackingResult_Running_OK : vr::TrackingResult_Running_OutOfRange;
  out.mDeviceToAbsoluteTracking = valid ? matrix(p) : identity34();
  for (int i = 0; i < 3; ++i) {
    out.vVelocity.v[i] = linear ? linear[i] : 0.f;
    out.vAngularVelocity.v[i] = angular ? angular[i] : 0.f;
  }
  return out;
}

const bridge::xr::Hand *handOf(vr::TrackedDeviceIndex_t device) {
  return device == kLeft ? &g_snap.hands[0] : device == kRight ? &g_snap.hands[1] : nullptr;
}

bool connected(vr::TrackedDeviceIndex_t device) {
  if (device == kHmd)
    return true;
  const auto *hand = handOf(device);
  return hand && (hand->flags & (bridge::xr::HandActive | bridge::xr::HandGripValid));
}

vr::TrackedDevicePose_t devicePose(vr::TrackedDeviceIndex_t device) {
  if (device == kHmd)
    return pose(g_snap.head, g_snap.headLinear, g_snap.headAngular, g_snap.valid != 0, true);
  if (const auto *hand = handOf(device)) {
    const bool valid = (hand->flags & bridge::xr::HandGripValid) != 0;
    const bool velocity = (hand->flags & bridge::xr::HandVelocityValid) != 0;
    return pose(hand->grip, velocity ? hand->linear : nullptr, velocity ? hand->angular : nullptr, valid,
                connected(device));
  }
  return {};
}

void fillPoses(vr::TrackedDevicePose_t *poses, uint32_t count) {
  if (!poses)
    return;
  for (uint32_t i = 0; i < count; ++i)
    poses[i] = i <= kRight ? devicePose(i) : vr::TrackedDevicePose_t{};
}

// The union of the eyes' fields of view (OpenVR's raw tangents: top negative),
// widened as the runtime's center view is (rtx.native.xr.parallaxMargin).
void unionTangents(float &left, float &right, float &top, float &bottom) {
  const auto &f = g_snap.fov;
  if (!g_snap.valid) {
    left = -1.f, right = 1.f, top = -1.f, bottom = 1.f;
    return;
  }
  constexpr float margin = .08f;
  left = std::min(std::tan(f[0][0]), std::tan(f[1][0])) - margin;
  right = std::max(std::tan(f[0][1]), std::tan(f[1][1])) + margin;
  top = -std::max(std::tan(f[0][2]), std::tan(f[1][2]));
  bottom = -std::min(std::tan(f[0][3]), std::tan(f[1][3]));
}

// --- device properties ------------------------------------------------------

struct ProfileInfo {
  const char *controllerType, *trackingSystem, *manufacturer, *modelLeft, *modelRight, *renderLeft, *renderRight;
};
ProfileInfo profileInfo() {
  switch (g_snap.profile) {
  case bridge::xr::ProfileIndex:
    return {"knuckles", "lighthouse", "Valve", "Knuckles Left", "Knuckles Right", "{indexcontroller}valve_controller_knu_1_0_left",
            "{indexcontroller}valve_controller_knu_1_0_right"};
  case bridge::xr::ProfileVive:
    return {"vive_controller", "lighthouse", "HTC", "Vive. Controller MV", "Vive. Controller MV", "vr_controller_vive_1_5",
            "vr_controller_vive_1_5"};
  case bridge::xr::ProfileWmr:
    return {"holographic_controller", "holographic", "WindowsMR", "WindowsMR: 0x045E/0x065B/0/1",
            "WindowsMR: 0x045E/0x065B/0/2", "", ""};
  default:
    return {"oculus_touch", "oculus", "Oculus", "Oculus Quest2 (Left Controller)", "Oculus Quest2 (Right Controller)",
            "oculus_quest2_controller_left", "oculus_quest2_controller_right"};
  }
}

uint32_t copyString(const std::string &value, char *out, uint32_t size) {
  const uint32_t needed = uint32_t(value.size() + 1);
  if (out && size) {
    const uint32_t n = std::min(needed, size);
    std::memcpy(out, value.c_str(), n - 1);
    out[n - 1] = 0;
  }
  return needed;
}

// --- input -----------------------------------------------------------------

enum class ActionType { Boolean, Vector1, Vector2, Vector3, Pose, Skeleton, Vibration };

struct Action {
  std::string name;
  std::string set;
  ActionType type = ActionType::Boolean;
};

struct Binding {
  int hand = -1;         // 0 left, 1 right
  std::string component; // trigger, grip, joystick, thumbstick, trackpad, a, b, x, y, application_menu, system
  std::string mode;      // button, trigger, joystick, dpad, grab, scroll, toggle_button
  std::string input;     // click, touch, pull, position, north, east, south, west, center, grab, held
  uint64_t action = 0;
  // Parameters (parameters of the source).
  float activate = .8f, deactivate = .7f; // analog click thresholds
  float deadzone = 0, exponent = 1;
  bool touchSubMode = false, sticky = false;
  float grabHold = .9f, grabRelease = .8f;
  bool latched = false; // click hysteresis, sticky dpad
};

struct PoseBinding {
  int hand = -1;
  bool aim = false; // "tip" (the pointer), else the grip
};

struct ActionState {
  bool active = false;
  bool state = false, previous = false;
  float x = 0, y = 0, z = 0, px = 0, py = 0, pz = 0;
  vr::VRInputValueHandle_t origin = 0;
  double changedAt = 0;
};

struct Input {
  std::vector<Action> actions;             // handle - 1
  std::map<std::string, uint64_t> handles; // lower-case name
  std::vector<std::string> sets;           // handle - 1
  std::map<std::string, uint64_t> setHandles;
  std::map<std::string, std::vector<Binding>> bindings; // set
  std::map<uint64_t, std::vector<PoseBinding>> poses;  // action
  std::map<uint64_t, std::vector<int>> haptics;        // action: hands
  std::map<uint64_t, int> skeletons;                   // action: hand
  std::map<std::string, std::string> bindingFiles;    // controller type: file
  std::string manifestDir;
  std::string loadedFor;
  // [hand + 1]: combined (0), left (1), right (2).
  std::map<uint64_t, std::array<ActionState, 3>> states;
  std::set<std::string> activeSets;
} g_input;

std::string lower(std::string s) {
  for (char &c : s)
    c = char(std::tolower(static_cast<unsigned char>(c)));
  return s;
}

std::string readFile(const std::string &path) {
  std::ifstream in(path, std::ios::binary);
  std::stringstream text;
  text << in.rdbuf();
  return text.str();
}

uint64_t actionHandle(const std::string &name) {
  const std::string key = lower(name);
  const auto it = g_input.handles.find(key);
  if (it != g_input.handles.end())
    return it->second;
  Action a;
  a.name = key;
  const size_t in = key.find("/in/");
  a.set = in == std::string::npos ? std::string() : key.substr(0, in);
  g_input.actions.push_back(a);
  return g_input.handles[key] = g_input.actions.size();
}

uint64_t setHandle(const std::string &name) {
  const std::string key = lower(name);
  const auto it = g_input.setHandles.find(key);
  if (it != g_input.setHandles.end())
    return it->second;
  g_input.sets.push_back(key);
  return g_input.setHandles[key] = g_input.sets.size();
}

int handOfPath(const std::string &path) {
  if (path.rfind("/user/hand/left", 0) == 0)
    return 0;
  if (path.rfind("/user/hand/right", 0) == 0)
    return 1;
  return -1;
}

void loadManifest(const std::string &path) {
  const auto manifest = hl2vr::json::parse(readFile(path));
  const size_t slash = path.find_last_of("\\/");
  g_input.manifestDir = slash == std::string::npos ? std::string() : path.substr(0, slash + 1);
  for (const auto &a : manifest["actions"].array) {
    const uint64_t handle = actionHandle(a["name"].text());
    const std::string type = lower(a["type"].text());
    auto &action = g_input.actions[handle - 1];
    action.type = type == "vector1"     ? ActionType::Vector1
                  : type == "vector2"   ? ActionType::Vector2
                  : type == "vector3"   ? ActionType::Vector3
                  : type == "pose"      ? ActionType::Pose
                  : type == "skeleton"  ? ActionType::Skeleton
                  : type == "vibration" ? ActionType::Vibration
                                        : ActionType::Boolean;
  }
  for (const auto &b : manifest["default_bindings"].array) {
    const std::string type = lower(b["controller_type"].text()), file = b["binding_url"].text();
    // The mod ships an old vehicle layout too: the current one.
    if (!g_input.bindingFiles.count(type) || g_input.bindingFiles[type].find("_old") != std::string::npos)
      g_input.bindingFiles[type] = file;
  }
  log("manifest %s: %zu actions, %zu binding files", path.c_str(), g_input.actions.size(), g_input.bindingFiles.size());
}

void loadBindings(const std::string &controllerType) {
  g_input.loadedFor = controllerType;
  g_input.bindings.clear();
  g_input.poses.clear();
  g_input.haptics.clear();
  g_input.skeletons.clear();
  auto it = g_input.bindingFiles.find(controllerType);
  if (it == g_input.bindingFiles.end())
    it = g_input.bindingFiles.find("oculus_touch");
  if (it == g_input.bindingFiles.end()) {
    log("no binding file for %s", controllerType.c_str());
    return;
  }
  const auto file = hl2vr::json::parse(readFile(g_input.manifestDir + it->second));
  size_t sources = 0;
  for (const auto &[setName, set] : file["bindings"].object) {
    const std::string setKey = lower(setName);
    for (const auto &source : set["sources"].array) {
      const std::string path = lower(source["path"].text());
      const int hand = handOfPath(path);
      const size_t input = path.find("/input/");
      if (hand < 0 || input == std::string::npos)
        continue;
      const auto &params = source["parameters"];
      for (const auto &[inputName, mapping] : source["inputs"].object) {
        Binding b;
        b.hand = hand;
        b.component = path.substr(input + 7);
        b.mode = lower(source["mode"].text());
        b.input = lower(inputName);
        b.action = actionHandle(mapping["output"].text());
        b.activate = float(params["click_activate_threshold"].numberOr(b.activate));
        b.deactivate = float(params["click_deactivate_threshold"].numberOr(b.activate * .9));
        b.deadzone = float(params["deadzone_pct"].numberOr(0) / 100);
        b.exponent = float(params["exponent"].numberOr(1));
        b.touchSubMode = lower(params["sub_mode"].text()) == "touch";
        b.sticky = lower(params["sticky"].text()) == "true";
        b.grabHold = float(params["value_hold_threshold"].numberOr(b.grabHold));
        b.grabRelease = float(params["value_release_threshold"].numberOr(b.grabRelease));
        g_input.bindings[setKey].push_back(b);
        ++sources;
      }
    }
    for (const auto &p : set["poses"].array) {
      const std::string path = lower(p["path"].text());
      g_input.poses[actionHandle(p["output"].text())].push_back(
          {handOfPath(path), path.find("/pose/tip") != std::string::npos});
    }
    for (const auto &h : set["haptics"].array)
      g_input.haptics[actionHandle(h["output"].text())].push_back(handOfPath(lower(h["path"].text())));
    for (const auto &s : set["skeleton"].array)
      g_input.skeletons[actionHandle(s["output"].text())] = handOfPath(lower(s["path"].text()));
  }
  log("bindings %s (%s): %zu inputs", it->second.c_str(), controllerType.c_str(), sources);
}

// A component's values for a hand.
struct Component {
  bool known = false, click = false, touch = false;
  float value = 0, x = 0, y = 0;
  bool analog = false; // value is a pull (trigger, grip)
};

Component component(int hand, const std::string &name) {
  const auto &h = g_snap.hands[hand];
  using namespace bridge::xr;
  Component c;
  c.known = true;
  const auto bit = [&](uint32_t b) { return (h.buttons & b) != 0; };
  if (name == "trigger") {
    c.value = h.trigger, c.analog = true, c.click = bit(ButtonTriggerClick), c.touch = bit(ButtonTriggerTouch) || h.trigger > .02f;
  } else if (name == "grip") {
    c.value = h.squeeze, c.analog = true, c.click = bit(ButtonSqueezeClick), c.touch = h.squeeze > .02f;
  } else if (name == "joystick" || name == "thumbstick") {
    c.x = h.stick[0], c.y = h.stick[1], c.click = bit(ButtonStickClick),
    c.touch = bit(ButtonStickTouch) || std::hypot(h.stick[0], h.stick[1]) > .1f;
  } else if (name == "trackpad") {
    c.x = h.trackpad[0], c.y = h.trackpad[1], c.click = bit(ButtonTrackpadClick), c.touch = bit(ButtonTrackpadTouch);
  } else if ((name == "a" && hand == 1) || (name == "x" && hand == 0) || (name == "a" && g_snap.profile == ProfileIndex)) {
    c.click = bit(ButtonPrimaryClick), c.touch = bit(ButtonPrimaryTouch);
  } else if ((name == "b" && hand == 1) || (name == "y" && hand == 0) || (name == "b" && g_snap.profile == ProfileIndex)) {
    c.click = bit(ButtonSecondaryClick), c.touch = bit(ButtonSecondaryTouch);
  } else if (name == "application_menu") {
    c.click = bit(ButtonMenuClick);
  } else if (name == "system") {
    c.click = bit(ButtonSystemClick);
  } else {
    c.known = false;
  }
  return c;
}

// One binding's value: a boolean, a pull, or a position.
struct Value {
  bool on = false;
  float x = 0, y = 0;
};

Value evaluate(Binding &b) {
  const Component c = component(b.hand, b.component);
  Value v;
  if (!c.known)
    return v;
  const auto analogClick = [&](float value) {
    b.latched = b.latched ? value > b.deactivate : value >= b.activate;
    return b.latched;
  };
  if (b.mode == "dpad") {
    const float magnitude = std::hypot(c.x, c.y);
    const bool engaged = b.touchSubMode ? c.touch : c.click;
    const float threshold = b.sticky && b.latched ? b.deadzone * .5f : b.deadzone;
    bool on = false;
    if (engaged && magnitude > threshold) {
      const float angle = std::atan2(c.y, c.x); // 0 east, +pi/2 north
      const float pi = 3.14159265f;
      if (b.input == "east")
        on = std::fabs(angle) < pi / 4;
      else if (b.input == "north")
        on = angle >= pi / 4 && angle <= 3 * pi / 4;
      else if (b.input == "west")
        on = std::fabs(angle) > 3 * pi / 4;
      else if (b.input == "south")
        on = angle <= -pi / 4 && angle >= -3 * pi / 4;
    } else if (b.input == "center") {
      on = engaged && magnitude <= threshold;
    }
    b.latched = on;
    v.on = on;
    return v;
  }
  if (b.input == "position") {
    float x = c.x, y = c.y;
    const float magnitude = std::hypot(x, y);
    if (magnitude <= b.deadzone) {
      x = y = 0;
    } else if (b.deadzone > 0 || b.exponent != 1) {
      const float scaled = std::pow(std::min(1.f, (magnitude - b.deadzone) / (1 - b.deadzone)), b.exponent);
      x = x / magnitude * scaled, y = y / magnitude * scaled;
    }
    v.x = x, v.y = y, v.on = x != 0 || y != 0;
    return v;
  }
  if (b.input == "pull") {
    v.x = c.value, v.on = c.value > 0;
    return v;
  }
  if (b.input == "touch") {
    v.on = c.touch;
    return v;
  }
  if (b.mode == "grab" || b.input == "grab") {
    b.latched = b.latched ? c.value >= b.grabRelease * .8f : c.value >= std::min(b.grabHold, .85f);
    v.on = c.analog ? b.latched : c.click;
    return v;
  }
  // click, held, single, long, double: the click.
  v.on = c.analog ? analogClick(c.value) : c.click;
  v.x = v.on ? 1.f : 0.f;
  return v;
}

double now() {
  LARGE_INTEGER t, f;
  QueryPerformanceCounter(&t);
  QueryPerformanceFrequency(&f);
  return double(t.QuadPart) / double(f.QuadPart);
}

void updateActions() {
  // The bindings of the controllers bound (loaded once they are known).
  const std::string type = profileInfo().controllerType;
  if (g_input.loadedFor != type && !g_input.bindingFiles.empty())
    loadBindings(type);
  for (auto &[handle, states] : g_input.states)
    for (auto &s : states) {
      s.previous = s.state, s.px = s.x, s.py = s.y, s.pz = s.z;
      s.state = false, s.x = s.y = s.z = 0, s.active = false, s.origin = 0;
    }
  for (const auto &set : g_input.activeSets) {
    auto it = g_input.bindings.find(set);
    if (it == g_input.bindings.end())
      continue;
    for (auto &b : it->second) {
      const Value v = evaluate(b);
      auto &states = g_input.states[b.action];
      const auto &action = g_input.actions[b.action - 1];
      for (int slot : {0, b.hand + 1}) {
        auto &s = states[slot];
        s.active = true;
        if (!s.origin)
          s.origin = b.hand == 0 ? kSourceLeft : kSourceRight;
        if (action.type == ActionType::Boolean) {
          if (v.on) {
            s.state = true;
            s.origin = b.hand == 0 ? kSourceLeft : kSourceRight;
          }
        } else if (std::hypot(v.x, v.y) > std::hypot(s.x, s.y)) {
          s.x = v.x, s.y = v.y;
          s.origin = b.hand == 0 ? kSourceLeft : kSourceRight;
        }
      }
    }
  }
  const double t = now();
  for (auto &[handle, states] : g_input.states)
    for (auto &s : states)
      if (s.state != s.previous)
        s.changedAt = t;
}

int restrictHand(vr::VRInputValueHandle_t device) {
  return device == kSourceLeft ? 0 : device == kSourceRight ? 1 : -1;
}

// --- interfaces --------------------------------------------------------------

struct System : vr::StubIVRSystem {
  void GetRecommendedRenderTargetSize(uint32_t *pnWidth, uint32_t *pnHeight) override {
    std::lock_guard lock(g_mutex);
    ensureStarted();
    if (pnWidth)
      *pnWidth = g_started ? g_start.eyeWidth : kDefaultEye;
    if (pnHeight)
      *pnHeight = g_started ? g_start.eyeHeight : kDefaultEye;
    static bool said = false;
    if (!said) {
      said = true;
      log("eye size %ux%u%s", g_started ? g_start.eyeWidth : kDefaultEye, g_started ? g_start.eyeHeight : kDefaultEye,
          g_started ? "" : " (the bridge not started yet: a default)");
    }
  }
  vr::HmdMatrix44_t GetProjectionMatrix(vr::EVREye eEye, float fNearZ, float fFarZ) override {
    float l, r, t, b;
    GetProjectionRaw(eEye, &l, &r, &t, &b);
    // As SteamVR's: D3D depth (0..1), right-handed view (-z forward).
    const float idx = 1 / (r - l), idy = 1 / (b - t), idz = 1 / (fFarZ - fNearZ);
    vr::HmdMatrix44_t m{};
    m.m[0][0] = 2 * idx, m.m[0][2] = (r + l) * idx;
    m.m[1][1] = 2 * idy, m.m[1][2] = (b + t) * idy;
    m.m[2][2] = -fFarZ * idz, m.m[2][3] = -fFarZ * fNearZ * idz;
    m.m[3][2] = -1;
    return m;
  }
  void GetProjectionRaw(vr::EVREye, float *pfLeft, float *pfRight, float *pfTop, float *pfBottom) override {
    std::lock_guard lock(g_mutex);
    float l, r, t, b;
    unionTangents(l, r, t, b);
    if (pfLeft)
      *pfLeft = l;
    if (pfRight)
      *pfRight = r;
    if (pfTop)
      *pfTop = t;
    if (pfBottom)
      *pfBottom = b;
  }
  bool ComputeDistortion(vr::EVREye, float fU, float fV, vr::DistortionCoordinates_t *out) override {
    if (out)
      for (int i = 0; i < 2; ++i)
        out->rfRed[i] = out->rfGreen[i] = out->rfBlue[i] = i ? fV : fU;
    return true;
  }
  vr::HmdMatrix34_t GetEyeToHeadTransform(vr::EVREye) override { return identity34(); }
  bool GetTimeSinceLastVsync(float *seconds, uint64_t *frame) override {
    if (seconds)
      *seconds = 0;
    if (frame)
      *frame = g_frames;
    return true;
  }
  int32_t GetD3D9AdapterIndex() override { return 0; }
  void GetDXGIOutputInfo(int32_t *pnAdapterIndex) override {
    if (pnAdapterIndex)
      *pnAdapterIndex = 0;
  }
  void GetOutputDevice(uint64_t *pnDevice, vr::ETextureType, VkInstance_T *) override {
    if (pnDevice)
      *pnDevice = 0;
  }
  bool IsDisplayOnDesktop() override { return false; }
  bool SetDisplayVisibility(bool) override { return true; }
  void GetDeviceToAbsoluteTrackingPose(vr::ETrackingUniverseOrigin, float, vr::TrackedDevicePose_t *poses,
                                       uint32_t count) override {
    ++g_absolutePoses;
    std::lock_guard lock(g_mutex);
    fillPoses(poses, count);
  }
  vr::HmdMatrix34_t GetSeatedZeroPoseToStandingAbsoluteTrackingPose() override { return identity34(); }
  vr::HmdMatrix34_t GetRawZeroPoseToStandingAbsoluteTrackingPose() override { return identity34(); }
  uint32_t GetSortedTrackedDeviceIndicesOfClass(vr::ETrackedDeviceClass cls, vr::TrackedDeviceIndex_t *out,
                                                uint32_t count, vr::TrackedDeviceIndex_t) override {
    std::lock_guard lock(g_mutex);
    uint32_t n = 0;
    for (vr::TrackedDeviceIndex_t i = kHmd; i <= kRight; ++i)
      if (GetTrackedDeviceClass(i) == cls && connected(i)) {
        if (out && n < count)
          out[n] = i;
        ++n;
      }
    return n;
  }
  vr::EDeviceActivityLevel GetTrackedDeviceActivityLevel(vr::TrackedDeviceIndex_t) override {
    return vr::k_EDeviceActivityLevel_UserInteraction;
  }
  vr::TrackedDeviceIndex_t GetTrackedDeviceIndexForControllerRole(vr::ETrackedControllerRole role) override {
    return role == vr::TrackedControllerRole_LeftHand    ? kLeft
           : role == vr::TrackedControllerRole_RightHand ? kRight
                                                         : vr::k_unTrackedDeviceIndexInvalid;
  }
  vr::ETrackedControllerRole GetControllerRoleForTrackedDeviceIndex(vr::TrackedDeviceIndex_t device) override {
    return device == kLeft    ? vr::TrackedControllerRole_LeftHand
           : device == kRight ? vr::TrackedControllerRole_RightHand
                              : vr::TrackedControllerRole_Invalid;
  }
  vr::ETrackedDeviceClass GetTrackedDeviceClass(vr::TrackedDeviceIndex_t device) override {
    return device == kHmd                          ? vr::TrackedDeviceClass_HMD
           : device == kLeft || device == kRight ? vr::TrackedDeviceClass_Controller
                                                   : vr::TrackedDeviceClass_Invalid;
  }
  bool IsTrackedDeviceConnected(vr::TrackedDeviceIndex_t device) override {
    std::lock_guard lock(g_mutex);
    return device <= kRight && connected(device);
  }
  bool GetBoolTrackedDeviceProperty(vr::TrackedDeviceIndex_t device, vr::ETrackedDeviceProperty prop,
                                    vr::ETrackedPropertyError *error) override {
    if (error)
      *error = device <= kRight ? vr::TrackedProp_Success : vr::TrackedProp_InvalidDevice;
    switch (prop) {
    case vr::Prop_DeviceProvidesBatteryStatus_Bool: return device != kHmd;
    case vr::Prop_DeviceIsWireless_Bool: return true;
    case vr::Prop_DeviceIsCharging_Bool: return false;
    case vr::Prop_HasDisplayComponent_Bool: return device == kHmd;
    case vr::Prop_HasControllerComponent_Bool: return device != kHmd;
    case vr::Prop_HasCamera_Bool: return false;
    default:
      if (error)
        *error = vr::TrackedProp_UnknownProperty;
      return false;
    }
  }
  float GetFloatTrackedDeviceProperty(vr::TrackedDeviceIndex_t device, vr::ETrackedDeviceProperty prop,
                                      vr::ETrackedPropertyError *error) override {
    if (error)
      *error = device <= kRight ? vr::TrackedProp_Success : vr::TrackedProp_InvalidDevice;
    switch (prop) {
    case vr::Prop_DisplayFrequency_Float: return float(g_refreshRate);
    case vr::Prop_UserIpdMeters_Float: return 0.f; // both eyes at the head (see above)
    case vr::Prop_SecondsFromVsyncToPhotons_Float: return .011f;
    case vr::Prop_UserHeadToEyeDepthMeters_Float: return 0.f;
    case vr::Prop_DeviceBatteryPercentage_Float: return 1.f;
    default:
      if (error)
        *error = vr::TrackedProp_UnknownProperty;
      return 0.f;
    }
  }
  int32_t GetInt32TrackedDeviceProperty(vr::TrackedDeviceIndex_t device, vr::ETrackedDeviceProperty prop,
                                        vr::ETrackedPropertyError *error) override {
    if (error)
      *error = device <= kRight ? vr::TrackedProp_Success : vr::TrackedProp_InvalidDevice;
    switch (prop) {
    case vr::Prop_ControllerRoleHint_Int32: return GetControllerRoleForTrackedDeviceIndex(device);
    case vr::Prop_DeviceClass_Int32: return GetTrackedDeviceClass(device);
    case vr::Prop_Axis0Type_Int32: return vr::k_eControllerAxis_Joystick;
    case vr::Prop_Axis1Type_Int32: return vr::k_eControllerAxis_Trigger;
    case vr::Prop_Axis2Type_Int32: return vr::k_eControllerAxis_Trigger;
    default:
      if (error)
        *error = vr::TrackedProp_UnknownProperty;
      return 0;
    }
  }
  uint64_t GetUint64TrackedDeviceProperty(vr::TrackedDeviceIndex_t device, vr::ETrackedDeviceProperty prop,
                                          vr::ETrackedPropertyError *error) override {
    if (error)
      *error = device <= kRight ? vr::TrackedProp_Success : vr::TrackedProp_InvalidDevice;
    switch (prop) {
    case vr::Prop_SupportedButtons_Uint64:
      return vr::ButtonMaskFromId(vr::k_EButton_System) | vr::ButtonMaskFromId(vr::k_EButton_ApplicationMenu) |
             vr::ButtonMaskFromId(vr::k_EButton_Grip) | vr::ButtonMaskFromId(vr::k_EButton_A) |
             vr::ButtonMaskFromId(vr::k_EButton_Axis0) | vr::ButtonMaskFromId(vr::k_EButton_Axis1);
    default:
      if (error)
        *error = vr::TrackedProp_UnknownProperty;
      return 0;
    }
  }
  uint32_t GetStringTrackedDeviceProperty(vr::TrackedDeviceIndex_t device, vr::ETrackedDeviceProperty prop,
                                          char *value, uint32_t size, vr::ETrackedPropertyError *error) override {
    std::lock_guard lock(g_mutex);
    const ProfileInfo p = profileInfo();
    std::string text;
    bool known = true;
    switch (prop) {
    case vr::Prop_TrackingSystemName_String: text = p.trackingSystem; break;
    case vr::Prop_ManufacturerName_String: text = p.manufacturer; break;
    case vr::Prop_ModelNumber_String:
      text = device == kHmd ? (g_started ? g_start.system : "SourcePT OpenXR") : device == kLeft ? p.modelLeft : p.modelRight;
      break;
    case vr::Prop_SerialNumber_String:
      text = device == kHmd ? "SOURCEPT-HMD" : device == kLeft ? "SOURCEPT-LEFT" : "SOURCEPT-RIGHT";
      break;
    case vr::Prop_RenderModelName_String:
      text = device == kHmd ? "generic_hmd" : device == kLeft ? p.renderLeft : p.renderRight;
      break;
    case vr::Prop_ControllerType_String: text = device == kHmd ? "" : p.controllerType; break;
    case vr::Prop_InputProfilePath_String: text = std::string("{") + p.trackingSystem + "}/input/" + p.controllerType + "_profile.json"; break;
    case vr::Prop_RegisteredDeviceType_String:
      text = std::string(p.trackingSystem) + "/" + (device == kHmd ? "hmd" : device == kLeft ? "left" : "right");
      break;
    default: known = false; break;
    }
    if (error)
      *error = device > kRight ? vr::TrackedProp_InvalidDevice
               : known         ? (copyString(text, nullptr, 0) > size ? vr::TrackedProp_BufferTooSmall
                                                                      : vr::TrackedProp_Success)
                               : vr::TrackedProp_UnknownProperty;
    if (!known || device > kRight) {
      if (value && size)
        value[0] = 0;
      return 0;
    }
    return copyString(text, value, size);
  }
  bool PollNextEvent(vr::VREvent_t *, uint32_t) override { return false; }
  bool PollNextEventWithPose(vr::ETrackingUniverseOrigin, vr::VREvent_t *, uint32_t,
                             vr::TrackedDevicePose_t *) override {
    return false;
  }
  vr::HiddenAreaMesh_t GetHiddenAreaMesh(vr::EVREye, vr::EHiddenAreaMeshType) override { return {nullptr, 0}; }
  bool GetControllerState(vr::TrackedDeviceIndex_t device, vr::VRControllerState_t *state, uint32_t size) override {
    std::lock_guard lock(g_mutex);
    const auto *hand = handOf(device);
    if (!hand || !state || size < sizeof(vr::VRControllerState_t))
      return false;
    *state = {};
    state->unPacketNum = uint32_t(g_frames);
    using namespace bridge::xr;
    const auto set = [&](bool on, vr::EVRButtonId id, uint64_t &mask) {
      if (on)
        mask |= vr::ButtonMaskFromId(id);
    };
    set(hand->buttons & ButtonMenuClick, vr::k_EButton_ApplicationMenu, state->ulButtonPressed);
    set(hand->buttons & ButtonSqueezeClick, vr::k_EButton_Grip, state->ulButtonPressed);
    set(hand->buttons & ButtonPrimaryClick, vr::k_EButton_A, state->ulButtonPressed);
    set(hand->buttons & ButtonStickClick, vr::k_EButton_Axis0, state->ulButtonPressed);
    set(hand->buttons & ButtonTriggerClick, vr::k_EButton_Axis1, state->ulButtonPressed);
    set(hand->buttons & ButtonStickTouch, vr::k_EButton_Axis0, state->ulButtonTouched);
    set(hand->buttons & ButtonTriggerTouch, vr::k_EButton_Axis1, state->ulButtonTouched);
    state->rAxis[0] = {hand->stick[0], hand->stick[1]};
    state->rAxis[1] = {hand->trigger, 0};
    state->rAxis[2] = {hand->squeeze, 0};
    return true;
  }
  bool GetControllerStateWithPose(vr::ETrackingUniverseOrigin, vr::TrackedDeviceIndex_t device,
                                  vr::VRControllerState_t *state, uint32_t size,
                                  vr::TrackedDevicePose_t *pose) override {
    std::lock_guard lock(g_mutex);
    if (pose)
      *pose = devicePose(device);
    return GetControllerState(device, state, size);
  }
  void TriggerHapticPulse(vr::TrackedDeviceIndex_t device, uint32_t, unsigned short micros) override {
    if ((device == kLeft || device == kRight) && g_bridge.resolve())
      g_bridge.haptic(device == kRight, .5f, micros / 1e6f, 0);
  }
  bool IsInputAvailable() override { return true; }
  bool IsSteamVRDrawingControllers() override { return false; }
  bool ShouldApplicationPause() override { return false; }
  bool ShouldApplicationReduceRenderingWork() override { return false; }
  const char *GetRuntimeVersion() override { return "2.15.6 (SourcePT OpenXR)"; }
} g_system;

struct Compositor : vr::StubIVRCompositor {
  void SetTrackingSpace(vr::ETrackingUniverseOrigin origin) override { g_universe = origin; }
  vr::ETrackingUniverseOrigin GetTrackingSpace() override { return g_universe; }
  vr::EVRCompositorError WaitGetPoses(vr::TrackedDevicePose_t *render, uint32_t renderCount,
                                      vr::TrackedDevicePose_t *game, uint32_t gameCount) override {
    ++g_waitPoses;
    if (!g_stubDriven)
      beginFrame();
    std::lock_guard lock(g_mutex);
    fillPoses(render, renderCount);
    fillPoses(game, gameCount);
    return vr::VRCompositorError_None;
  }
  vr::EVRCompositorError GetLastPoses(vr::TrackedDevicePose_t *render, uint32_t renderCount,
                                      vr::TrackedDevicePose_t *game, uint32_t gameCount) override {
    ++g_lastPoses;
    std::lock_guard lock(g_mutex);
    fillPoses(render, renderCount);
    fillPoses(game, gameCount);
    return vr::VRCompositorError_None;
  }
  vr::EVRCompositorError GetLastPoseForTrackedDeviceIndex(vr::TrackedDeviceIndex_t device,
                                                          vr::TrackedDevicePose_t *pose,
                                                          vr::TrackedDevicePose_t *gamePose) override {
    ++g_devicePose;
    std::lock_guard lock(g_mutex);
    if (device > kRight)
      return vr::VRCompositorError_IndexOutOfRange;
    if (pose)
      *pose = devicePose(device);
    if (gamePose)
      *gamePose = devicePose(device);
    return vr::VRCompositorError_None;
  }
  vr::EVRCompositorError Submit(vr::EVREye, const vr::Texture_t *, const vr::VRTextureBounds_t *,
                                vr::EVRSubmitFlags) override {
    return vr::VRCompositorError_None;
  }
  void PostPresentHandoff() override {}
  bool GetFrameTiming(vr::Compositor_FrameTiming *timing, uint32_t) override {
    if (!timing || timing->m_nSize < sizeof(vr::Compositor_FrameTiming))
      return false;
    const uint32_t size = timing->m_nSize;
    std::memset(timing, 0, sizeof(*timing));
    timing->m_nSize = size;
    timing->m_nFrameIndex = uint32_t(g_frames);
    timing->m_nNumFramePresents = 1;
    return true;
  }
  float GetFrameTimeRemaining() override { return 0.f; }
  bool CanRenderScene() override { return true; }
  bool IsFullscreen() override { return true; }
  uint32_t GetVulkanInstanceExtensionsRequired(char *value, uint32_t size) override {
    return copyString("", value, size);
  }
  uint32_t GetVulkanDeviceExtensionsRequired(VkPhysicalDevice_T *, char *value, uint32_t size) override {
    return copyString("", value, size);
  }
  bool IsMotionSmoothingEnabled() override { return false; }
  bool IsMotionSmoothingSupported() override { return false; }
} g_compositor;

struct InputImpl : vr::StubIVRInput {
  vr::EVRInputError SetActionManifestPath(const char *path) override {
    std::lock_guard lock(g_mutex);
    if (!path)
      return vr::VRInputError_InvalidParam;
    loadManifest(path);
    return vr::VRInputError_None;
  }
  vr::EVRInputError GetActionSetHandle(const char *name, vr::VRActionSetHandle_t *handle) override {
    std::lock_guard lock(g_mutex);
    if (!name || !handle)
      return vr::VRInputError_InvalidParam;
    *handle = setHandle(name);
    return vr::VRInputError_None;
  }
  vr::EVRInputError GetActionHandle(const char *name, vr::VRActionHandle_t *handle) override {
    std::lock_guard lock(g_mutex);
    if (!name || !handle)
      return vr::VRInputError_InvalidParam;
    *handle = actionHandle(name);
    return vr::VRInputError_None;
  }
  vr::EVRInputError GetInputSourceHandle(const char *path, vr::VRInputValueHandle_t *handle) override {
    if (!path || !handle)
      return vr::VRInputError_InvalidParam;
    const std::string p = lower(path);
    *handle = p == "/user/hand/left"    ? kSourceLeft
              : p == "/user/hand/right" ? kSourceRight
              : p == "/user/head"       ? kSourceHead
                                        : 100 + std::hash<std::string>()(p) % 100000;
    return vr::VRInputError_None;
  }
  vr::EVRInputError UpdateActionState(vr::VRActiveActionSet_t *sets, uint32_t size, uint32_t count) override {
    std::lock_guard lock(g_mutex);
    if (!sets || size < sizeof(vr::VRActiveActionSet_t) - sizeof(int32_t))
      return vr::VRInputError_InvalidParam;
    g_input.activeSets.clear();
    for (uint32_t i = 0; i < count; ++i) {
      const auto &s = *reinterpret_cast<const vr::VRActiveActionSet_t *>(reinterpret_cast<const char *>(sets) + i * size);
      if (s.ulActionSet >= 1 && s.ulActionSet <= g_input.sets.size())
        g_input.activeSets.insert(g_input.sets[size_t(s.ulActionSet - 1)]);
    }
    updateActions();
    return vr::VRInputError_None;
  }
  const ActionState *stateOf(vr::VRActionHandle_t action, vr::VRInputValueHandle_t device) {
    const auto it = g_input.states.find(action);
    if (it == g_input.states.end())
      return nullptr;
    return &it->second[size_t(restrictHand(device) + 1)];
  }
  vr::EVRInputError GetDigitalActionData(vr::VRActionHandle_t action, vr::InputDigitalActionData_t *data,
                                         uint32_t size, vr::VRInputValueHandle_t device) override {
    std::lock_guard lock(g_mutex);
    if (!data || size < sizeof(*data))
      return vr::VRInputError_InvalidParam;
    if (action < 1 || action > g_input.actions.size())
      return vr::VRInputError_InvalidHandle;
    *data = {};
    if (const auto *s = stateOf(action, device)) {
      data->bActive = s->active;
      data->activeOrigin = s->origin;
      data->bState = s->state;
      data->bChanged = s->state != s->previous;
      data->fUpdateTime = float(s->changedAt - now());
    }
    return vr::VRInputError_None;
  }
  vr::EVRInputError GetAnalogActionData(vr::VRActionHandle_t action, vr::InputAnalogActionData_t *data, uint32_t size,
                                        vr::VRInputValueHandle_t device) override {
    std::lock_guard lock(g_mutex);
    if (!data || size < sizeof(*data))
      return vr::VRInputError_InvalidParam;
    if (action < 1 || action > g_input.actions.size())
      return vr::VRInputError_InvalidHandle;
    *data = {};
    if (const auto *s = stateOf(action, device)) {
      data->bActive = s->active;
      data->activeOrigin = s->origin;
      data->x = s->x, data->y = s->y, data->z = s->z;
      data->deltaX = s->x - s->px, data->deltaY = s->y - s->py, data->deltaZ = s->z - s->pz;
    }
    return vr::VRInputError_None;
  }
  vr::EVRInputError poseData(vr::VRActionHandle_t action, vr::InputPoseActionData_t *data, uint32_t size,
                             vr::VRInputValueHandle_t device) {
    ++g_poseActions;
    std::lock_guard lock(g_mutex);
    if (!data || size < sizeof(*data))
      return vr::VRInputError_InvalidParam;
    *data = {};
    const auto it = g_input.poses.find(action);
    if (it == g_input.poses.end())
      return vr::VRInputError_None;
    const int restrict = restrictHand(device);
    for (const auto &p : it->second) {
      if (p.hand < 0 || (restrict >= 0 && p.hand != restrict))
        continue;
      const auto &hand = g_snap.hands[p.hand];
      const bool valid = (hand.flags & (p.aim ? bridge::xr::HandAimValid : bridge::xr::HandGripValid)) != 0;
      const bool velocity = (hand.flags & bridge::xr::HandVelocityValid) != 0;
      data->bActive = true;
      data->activeOrigin = p.hand == 0 ? kSourceLeft : kSourceRight;
      data->pose = pose(p.aim ? hand.aim : hand.grip, velocity ? hand.linear : nullptr,
                        velocity ? hand.angular : nullptr, valid, connected(p.hand == 0 ? kLeft : kRight));
      break;
    }
    return vr::VRInputError_None;
  }
  vr::EVRInputError GetPoseActionDataRelativeToNow(vr::VRActionHandle_t action, vr::ETrackingUniverseOrigin, float,
                                                   vr::InputPoseActionData_t *data, uint32_t size,
                                                   vr::VRInputValueHandle_t device) override {
    return poseData(action, data, size, device);
  }
  vr::EVRInputError GetPoseActionDataForNextFrame(vr::VRActionHandle_t action, vr::ETrackingUniverseOrigin,
                                                  vr::InputPoseActionData_t *data, uint32_t size,
                                                  vr::VRInputValueHandle_t device) override {
    return poseData(action, data, size, device);
  }
  vr::EVRInputError GetSkeletalActionData(vr::VRActionHandle_t, vr::InputSkeletalActionData_t *data,
                                          uint32_t size) override {
    if (!data || size < sizeof(*data))
      return vr::VRInputError_InvalidParam;
    *data = {}; // no skeletons: the mod animates its hands from the buttons
    return vr::VRInputError_None;
  }
  vr::EVRInputError GetSkeletalSummaryData(vr::VRActionHandle_t action, vr::EVRSummaryType,
                                           vr::VRSkeletalSummaryData_t *data) override {
    std::lock_guard lock(g_mutex);
    if (!data)
      return vr::VRInputError_InvalidParam;
    *data = {};
    const auto it = g_input.skeletons.find(action);
    if (it == g_input.skeletons.end() || it->second < 0)
      return vr::VRInputError_NoData;
    const auto &h = g_snap.hands[it->second];
    using namespace bridge::xr;
    data->flFingerCurl[vr::VRFinger_Thumb] =
        (h.buttons & (ButtonPrimaryTouch | ButtonSecondaryTouch | ButtonStickTouch)) ? 1.f : 0.f;
    data->flFingerCurl[vr::VRFinger_Index] = std::max(h.trigger, (h.buttons & ButtonTriggerTouch) ? .3f : 0.f);
    data->flFingerCurl[vr::VRFinger_Middle] = data->flFingerCurl[vr::VRFinger_Ring] =
        data->flFingerCurl[vr::VRFinger_Pinky] = h.squeeze;
    return vr::VRInputError_None;
  }
  vr::EVRInputError GetSkeletalBoneData(vr::VRActionHandle_t, vr::EVRSkeletalTransformSpace,
                                        vr::EVRSkeletalMotionRange, vr::VRBoneTransform_t *, uint32_t) override {
    return vr::VRInputError_NoData;
  }
  vr::EVRInputError TriggerHapticVibrationAction(vr::VRActionHandle_t action, float, float seconds, float frequency,
                                                 float amplitude, vr::VRInputValueHandle_t device) override {
    std::lock_guard lock(g_mutex);
    if (!g_bridge.resolve())
      return vr::VRInputError_None;
    int hand = restrictHand(device);
    if (hand < 0) {
      const auto it = g_input.haptics.find(action);
      if (it != g_input.haptics.end() && it->second.size() == 1)
        hand = it->second[0];
    }
    for (int h : {0, 1})
      if (hand < 0 || hand == h)
        g_bridge.haptic(uint32_t(h), amplitude, seconds, frequency);
    return vr::VRInputError_None;
  }
  vr::EVRInputError GetActionOrigins(vr::VRActionSetHandle_t, vr::VRActionHandle_t action,
                                     vr::VRInputValueHandle_t *origins, uint32_t count) override {
    std::lock_guard lock(g_mutex);
    if (!origins)
      return vr::VRInputError_InvalidParam;
    std::set<vr::VRInputValueHandle_t> found;
    for (const auto &[set, bindings] : g_input.bindings)
      for (const auto &b : bindings)
        if (b.action == action)
          found.insert(b.hand == 0 ? kSourceLeft : kSourceRight);
    uint32_t i = 0;
    for (auto o : found)
      if (i < count)
        origins[i++] = o;
    for (; i < count; ++i)
      origins[i] = vr::k_ulInvalidInputValueHandle;
    return vr::VRInputError_None;
  }
  vr::EVRInputError GetOriginLocalizedName(vr::VRInputValueHandle_t origin, char *name, uint32_t size,
                                           int32_t) override {
    copyString(origin == kSourceLeft ? "Left Hand" : origin == kSourceRight ? "Right Hand" : "Head", name, size);
    return vr::VRInputError_None;
  }
  vr::EVRInputError GetOriginTrackedDeviceInfo(vr::VRInputValueHandle_t origin, vr::InputOriginInfo_t *info,
                                               uint32_t size) override {
    if (!info || size < sizeof(*info))
      return vr::VRInputError_InvalidParam;
    *info = {};
    info->devicePath = origin;
    info->trackedDeviceIndex = origin == kSourceLeft    ? kLeft
                               : origin == kSourceRight ? kRight
                               : origin == kSourceHead  ? kHmd
                                                        : vr::k_unTrackedDeviceIndexInvalid;
    return vr::VRInputError_None;
  }
  bool IsUsingLegacyInput() override { return false; }
  vr::EVRInputError GetDominantHand(vr::ETrackedControllerRole *hand) override {
    if (hand)
      *hand = vr::TrackedControllerRole_RightHand;
    return vr::VRInputError_None;
  }
  vr::EVRInputError SetDominantHand(vr::ETrackedControllerRole) override { return vr::VRInputError_None; }
  vr::EVRInputError GetSkeletalTrackingLevel(vr::VRActionHandle_t, vr::EVRSkeletalTrackingLevel *level) override {
    if (level)
      *level = vr::VRSkeletalTracking_Estimated;
    return vr::VRInputError_None;
  }
  vr::EVRInputError GetBoneCount(vr::VRActionHandle_t, uint32_t *count) override {
    if (count)
      *count = 0;
    return vr::VRInputError_NoData;
  }
} g_inputImpl;

struct Applications : vr::StubIVRApplications {};
Applications g_applications;
// The game's overlays (its menus): the one shown last is the runtime's UI quad
// (the runtime's UI layer holds what the game draws into the overlay's
// texture: src/d3d_hooks.cpp takes it as UI).
struct OverlayState {
  std::string key;
  bool visible = false;
  bool headLocked = false;
  float width = 1.f;
  float pose[7] = {0, 1.5f, -1.5f, 0, 0, 0, 1};
  uint64_t shownAt = 0;
};

void quaternion(const vr::HmdMatrix34_t &m, float out[4]) {
  const float trace = m.m[0][0] + m.m[1][1] + m.m[2][2];
  float x, y, z, w;
  if (trace > 0) {
    const float s = std::sqrt(trace + 1.f) * 2;
    w = .25f * s, x = (m.m[2][1] - m.m[1][2]) / s, y = (m.m[0][2] - m.m[2][0]) / s, z = (m.m[1][0] - m.m[0][1]) / s;
  } else if (m.m[0][0] > m.m[1][1] && m.m[0][0] > m.m[2][2]) {
    const float s = std::sqrt(1.f + m.m[0][0] - m.m[1][1] - m.m[2][2]) * 2;
    w = (m.m[2][1] - m.m[1][2]) / s, x = .25f * s, y = (m.m[0][1] + m.m[1][0]) / s, z = (m.m[0][2] + m.m[2][0]) / s;
  } else if (m.m[1][1] > m.m[2][2]) {
    const float s = std::sqrt(1.f + m.m[1][1] - m.m[0][0] - m.m[2][2]) * 2;
    w = (m.m[0][2] - m.m[2][0]) / s, x = (m.m[0][1] + m.m[1][0]) / s, y = .25f * s, z = (m.m[1][2] + m.m[2][1]) / s;
  } else {
    const float s = std::sqrt(1.f + m.m[2][2] - m.m[0][0] - m.m[1][1]) * 2;
    w = (m.m[1][0] - m.m[0][1]) / s, x = (m.m[0][2] + m.m[2][0]) / s, y = (m.m[1][2] + m.m[2][1]) / s, z = .25f * s;
  }
  const float n = std::sqrt(x * x + y * y + z * z + w * w);
  out[0] = x / n, out[1] = y / n, out[2] = z / n, out[3] = w / n;
}

struct Overlay : vr::StubIVROverlay {
  std::map<vr::VROverlayHandle_t, OverlayState> overlays;
  uint64_t shows = 0;
  bridge::xr::UiLayerArgs sent{};

  void publish() {
    const OverlayState *top = nullptr;
    for (const auto &[handle, o] : overlays)
      if (o.visible && (!top || o.shownAt > top->shownAt))
        top = &o;
    bridge::xr::UiLayerArgs args{};
    if (top) {
      args.enabled = 1;
      args.headLocked = top->headLocked;
      std::memcpy(args.pose, top->pose, sizeof(args.pose));
      args.width = top->width;
    }
    if (std::memcmp(&args, &sent, sizeof(args)) == 0 || !g_bridge.resolve() || !g_bridge.uiLayer)
      return;
    sent = args;
    g_bridge.uiLayer(&args);
    log("UI layer: %s%s, width %.2f, at %.2f %.2f %.2f", args.enabled ? top->key.c_str() : "none",
        args.headLocked ? " (head-locked)" : "", args.width, args.pose[0], args.pose[1], args.pose[2]);
  }
  vr::EVROverlayError CreateOverlay(const char *key, const char *name, vr::VROverlayHandle_t *handle) override {
    std::lock_guard lock(g_mutex);
    if (!handle)
      return vr::VROverlayError_InvalidParameter;
    *handle = 0x1000 + overlays.size();
    overlays[*handle].key = key ? key : "";
    log("overlay %llx: %s (%s)", static_cast<unsigned long long>(*handle), key ? key : "", name ? name : "");
    return vr::VROverlayError_None;
  }
  vr::EVROverlayError FindOverlay(const char *key, vr::VROverlayHandle_t *handle) override {
    std::lock_guard lock(g_mutex);
    for (const auto &[h, o] : overlays)
      if (key && o.key == key) {
        if (handle)
          *handle = h;
        return vr::VROverlayError_None;
      }
    return vr::VROverlayError_UnknownOverlay;
  }
  vr::EVROverlayError DestroyOverlay(vr::VROverlayHandle_t handle) override {
    std::lock_guard lock(g_mutex);
    overlays.erase(handle);
    publish();
    return vr::VROverlayError_None;
  }
  vr::EVROverlayError ShowOverlay(vr::VROverlayHandle_t handle) override {
    std::lock_guard lock(g_mutex);
    auto it = overlays.find(handle);
    if (it == overlays.end())
      return vr::VROverlayError_UnknownOverlay;
    if (!it->second.visible)
      it->second.shownAt = ++shows;
    it->second.visible = true;
    publish();
    return vr::VROverlayError_None;
  }
  vr::EVROverlayError HideOverlay(vr::VROverlayHandle_t handle) override {
    std::lock_guard lock(g_mutex);
    auto it = overlays.find(handle);
    if (it == overlays.end())
      return vr::VROverlayError_UnknownOverlay;
    it->second.visible = false;
    publish();
    return vr::VROverlayError_None;
  }
  bool IsOverlayVisible(vr::VROverlayHandle_t handle) override {
    std::lock_guard lock(g_mutex);
    auto it = overlays.find(handle);
    return it != overlays.end() && it->second.visible;
  }
  vr::EVROverlayError SetOverlayWidthInMeters(vr::VROverlayHandle_t handle, float width) override {
    std::lock_guard lock(g_mutex);
    auto it = overlays.find(handle);
    if (it == overlays.end())
      return vr::VROverlayError_UnknownOverlay;
    it->second.width = width;
    publish();
    return vr::VROverlayError_None;
  }
  vr::EVROverlayError SetOverlayTransformAbsolute(vr::VROverlayHandle_t handle, vr::ETrackingUniverseOrigin,
                                                  const vr::HmdMatrix34_t *m) override {
    std::lock_guard lock(g_mutex);
    auto it = overlays.find(handle);
    if (it == overlays.end() || !m)
      return vr::VROverlayError_UnknownOverlay;
    auto &o = it->second;
    o.headLocked = false;
    o.pose[0] = m->m[0][3], o.pose[1] = m->m[1][3], o.pose[2] = m->m[2][3];
    quaternion(*m, o.pose + 3);
    publish();
    return vr::VROverlayError_None;
  }
  vr::EVROverlayError SetOverlayTransformTrackedDeviceRelative(vr::VROverlayHandle_t handle,
                                                               vr::TrackedDeviceIndex_t device,
                                                               const vr::HmdMatrix34_t *m) override {
    std::lock_guard lock(g_mutex);
    auto it = overlays.find(handle);
    if (it == overlays.end() || !m)
      return vr::VROverlayError_UnknownOverlay;
    auto &o = it->second;
    o.headLocked = device == kHmd;
    o.pose[0] = m->m[0][3], o.pose[1] = m->m[1][3], o.pose[2] = m->m[2][3];
    quaternion(*m, o.pose + 3);
    publish();
    return vr::VROverlayError_None;
  }
  vr::EVROverlayError SetOverlayFlag(vr::VROverlayHandle_t, vr::VROverlayFlags, bool) override {
    return vr::VROverlayError_None;
  }
};
Overlay g_overlay;
struct Chaperone : vr::StubIVRChaperone {};
Chaperone g_chaperone;
struct RenderModels : vr::StubIVRRenderModels {};
RenderModels g_renderModels;
struct Settings : vr::StubIVRSettings {};
Settings g_settings;

void *interfaceFor(const char *version) {
  if (!version)
    return nullptr;
  const std::string v = version;
  if (v == vr::IVRSystem_Version)
    return static_cast<vr::IVRSystem *>(&g_system);
  if (v == vr::IVRCompositor_Version)
    return static_cast<vr::IVRCompositor *>(&g_compositor);
  if (v == vr::IVRInput_Version)
    return static_cast<vr::IVRInput *>(&g_inputImpl);
  if (v == vr::IVRApplications_Version)
    return static_cast<vr::IVRApplications *>(&g_applications);
  if (v == vr::IVROverlay_Version)
    return static_cast<vr::IVROverlay *>(&g_overlay);
  if (v == vr::IVRChaperone_Version)
    return static_cast<vr::IVRChaperone *>(&g_chaperone);
  if (v == vr::IVRRenderModels_Version)
    return static_cast<vr::IVRRenderModels *>(&g_renderModels);
  if (v == vr::IVRSettings_Version)
    return static_cast<vr::IVRSettings *>(&g_settings);
  return nullptr;
}

} // namespace
} // namespace shim

// --- exports (openvr_api.dll's) ---------------------------------------------

extern "C" {

uint32_t VR_InitInternal2(vr::EVRInitError *error, vr::EVRApplicationType type, const char *) {
  std::lock_guard lock(shim::g_mutex);
  shim::log("VR_InitInternal2(type %d)", int(type));
  shim::ensureStarted();
  if (error)
    *error = vr::VRInitError_None;
  return ++shim::g_initToken;
}

uint32_t VR_InitInternal(vr::EVRInitError *error, vr::EVRApplicationType type) {
  return VR_InitInternal2(error, type, nullptr);
}

void VR_ShutdownInternal() { shim::log("VR_ShutdownInternal"); }

bool VR_IsHmdPresent() { return true; }
bool VR_IsRuntimeInstalled() { return true; }

bool VR_GetRuntimePath(char *path, uint32_t size, uint32_t *required) {
  const std::string dir = shim::moduleDir();
  const uint32_t needed = shim::copyString(dir, path, size);
  if (required)
    *required = needed;
  return needed <= size;
}

const char *VR_RuntimePath() {
  static std::string dir = shim::moduleDir();
  return dir.c_str();
}

const char *VR_GetVRInitErrorAsSymbol(vr::EVRInitError error) {
  return error == vr::VRInitError_None ? "VRInitError_None" : "VRInitError_Unknown";
}

const char *VR_GetVRInitErrorAsEnglishDescription(vr::EVRInitError error) {
  return error == vr::VRInitError_None ? "No error" : "SourcePT OpenXR: an error";
}

void *VR_GetGenericInterface(const char *version, vr::EVRInitError *error) {
  void *found = shim::interfaceFor(version);
  shim::log("VR_GetGenericInterface(%s) -> %s", version ? version : "(null)", found ? "answered" : "none");
  if (error)
    *error = found ? vr::VRInitError_None : vr::VRInitError_Init_InterfaceNotFound;
  return found;
}

bool VR_IsInterfaceVersionValid(const char *version) { return shim::interfaceFor(version) != nullptr; }

uint32_t VR_GetInitToken() { return shim::g_initToken; }

// SourcePT: HL2VR's DXVK stand-in (dxvk_d3d9.cpp) as each game frame starts.
void SourcePT_OpenVRFrame(uint32_t index) {
  shim::g_stubDriven = true;
  {
    std::lock_guard lock(shim::g_mutex);
    if (index == shim::g_lastIndex)
      return;
    shim::g_lastIndex = index;
  }
  shim::beginFrame();
}

// SourcePT: HL2VR's DXVK stand-in, for frame `lo, hi`'s head poses (one
// TrackedDevicePose_t each, for rendering and for the game): the headset's
// frame begins here, once per frame number.
void SourcePT_OpenVRPoses(void *render, void *game, uint32_t lo, uint32_t hi) {
  shim::g_stubDriven = true;
  static uint64_t lastFrame = ~0ull;
  const uint64_t frame = uint64_t(hi) << 32 | lo;
  if (frame != lastFrame) {
    lastFrame = frame;
    shim::beginFrame();
  }
  std::lock_guard lock(shim::g_mutex);
  if (render)
    shim::fillPoses(static_cast<vr::TrackedDevicePose_t *>(render), 1);
  if (game)
    shim::fillPoses(static_cast<vr::TrackedDevicePose_t *>(game), 1);
}

} // extern "C"

BOOL WINAPI DllMain(HINSTANCE, DWORD, LPVOID) { return TRUE; }
