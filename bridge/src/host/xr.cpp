// The game's VR through the runtime's OpenXR session (common/xr.h).
//
// The runtime (OpenRemix) owns the session and renders both eyes from the
// game's one view; a host module claims it (remix_xr_ext.h), attaches its own
// action set and begins each frame. Here that module is the bridge host: the
// game (x86) cannot use the session's handles across processes, so it asks for
// each frame's poses and controller states (XrFrame) instead.
#include "host/xr.h"

#include <openxr/openxr.h>
#include <remix/remix_c.h>
#include <remix/remix_xr_ext.h>

#include <array>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

namespace bridge::host {
namespace {

using Vec3 = std::array<float, 3>;
using Quat = std::array<float, 4>; // x, y, z, w

Quat multiply(const Quat &a, const Quat &b) {
  return {a[3] * b[0] + a[0] * b[3] + a[1] * b[2] - a[2] * b[1], a[3] * b[1] - a[0] * b[2] + a[1] * b[3] + a[2] * b[0],
          a[3] * b[2] + a[0] * b[1] - a[1] * b[0] + a[2] * b[3], a[3] * b[3] - a[0] * b[0] - a[1] * b[1] - a[2] * b[2]};
}
Quat conjugate(const Quat &q) { return {-q[0], -q[1], -q[2], q[3]}; }
Vec3 rotate(const Quat &q, const Vec3 &v) {
  const Quat p = multiply(multiply(q, {v[0], v[1], v[2], 0}), conjugate(q));
  return {p[0], p[1], p[2]};
}
void pose7(const XrPosef &p, float out[7]) {
  out[0] = p.position.x, out[1] = p.position.y, out[2] = p.position.z;
  out[3] = p.orientation.x, out[4] = p.orientation.y, out[5] = p.orientation.z, out[6] = p.orientation.w;
}

// remix_xr_ext.h's exports (no typedefs of its own).
using PFN_remixapi_XrIsActiveEXT = uint32_t(REMIXAPI_CALL *)(void);
using PFN_remixapi_XrGetHandlesEXT = remixapi_ErrorCode(REMIXAPI_CALL *)(remixapi_XrHandlesEXT *);
using PFN_remixapi_XrClaimSessionEXT = remixapi_ErrorCode(REMIXAPI_CALL *)(uint32_t *);
using PFN_remixapi_XrBeginFrameEXT = remixapi_ErrorCode(REMIXAPI_CALL *)(remixapi_XrFrameEXT *);

} // namespace

struct Xr::State {
  // remix_xr_ext.h
  PFN_remixapi_XrIsActiveEXT isActive = nullptr;
  PFN_remixapi_XrGetHandlesEXT getHandles = nullptr;
  PFN_remixapi_XrClaimSessionEXT claim = nullptr;
  PFN_remixapi_XrBeginFrameEXT beginFrame = nullptr;

  XrInstance instance = XR_NULL_HANDLE;
  XrSession session = XR_NULL_HANDLE;
  XrSystemId system = XR_NULL_SYSTEM_ID;
  PFN_xrGetInstanceProcAddr getProcAddr = nullptr;
#define XR_FUNCTIONS(X)                                                                                                \
  X(xrStringToPath)                                                                                                    \
  X(xrPathToString)                                                                                                    \
  X(xrCreateActionSet)                                                                                                 \
  X(xrCreateAction)                                                                                                    \
  X(xrSuggestInteractionProfileBindings)                                                                               \
  X(xrAttachSessionActionSets)                                                                                         \
  X(xrCreateActionSpace)                                                                                               \
  X(xrCreateReferenceSpace)                                                                                            \
  X(xrDestroySpace)                                                                                                    \
  X(xrSyncActions)                                                                                                     \
  X(xrGetActionStateFloat)                                                                                             \
  X(xrGetActionStateBoolean)                                                                                           \
  X(xrGetActionStateVector2f)                                                                                          \
  X(xrGetActionStatePose)                                                                                              \
  X(xrLocateSpace)                                                                                                     \
  X(xrApplyHapticFeedback)                                                                                             \
  X(xrGetCurrentInteractionProfile)                                                                                    \
  X(xrGetSystemProperties)
#define DECLARE(name) PFN_##name name = nullptr;
  XR_FUNCTIONS(DECLARE)
#undef DECLARE

  // The actions (every one per hand: subaction paths left, right).
  enum Action {
    GripPose, AimPose, Trigger, TriggerTouch, TriggerClick, Squeeze, SqueezeClick, Stick, StickClick, StickTouch,
    PrimaryClick, PrimaryTouch, SecondaryClick, SecondaryTouch, MenuClick, SystemClick, Trackpad, TrackpadClick,
    TrackpadTouch, Haptic, ActionCount
  };
  XrActionSet set = XR_NULL_HANDLE;
  std::array<XrAction, ActionCount> actions{};
  std::array<XrPath, 2> hands{};
  std::array<XrSpace, 2> gripSpaces{}, aimSpaces{};
  XrSpace stage = XR_NULL_HANDLE, view = XR_NULL_HANDLE;
  XrSpace local = XR_NULL_HANDLE; // the runtime's space (its quad layer's)
  XrTime lastTime = 0;
  bool stageIsLocal = false; // no STAGE: LOCAL raised by kStandingHeight
  bool attached = false;
  uint64_t frames = 0;
  uint32_t profile = xr::ProfileNone;
  uint32_t eyeWidth = 0, eyeHeight = 0;
  char systemName[128] = {};

  template <typename T> bool load(const char *name, T &out) {
    return getProcAddr(instance, name, reinterpret_cast<PFN_xrVoidFunction *>(&out)) == XR_SUCCESS && out;
  }
  XrPath path(const char *text) {
    XrPath p = XR_NULL_PATH;
    xrStringToPath(instance, text, &p);
    return p;
  }
  XrAction action(const char *name, const char *localized, XrActionType type) {
    XrActionCreateInfo info{XR_TYPE_ACTION_CREATE_INFO};
    std::snprintf(info.actionName, sizeof(info.actionName), "%s", name);
    std::snprintf(info.localizedActionName, sizeof(info.localizedActionName), "%s", localized);
    info.actionType = type;
    info.countSubactionPaths = 2;
    info.subactionPaths = hands.data();
    XrAction result = XR_NULL_HANDLE;
    if (XR_FAILED(xrCreateAction(set, &info, &result)))
      std::fprintf(stderr, "host: XR action %s not created\n", name);
    return result;
  }
  void suggest(const char *profile, const std::vector<std::pair<int, std::string>> &paths) {
    std::vector<XrActionSuggestedBinding> list;
    for (const auto &[a, p] : paths)
      if (actions[a])
        list.push_back({actions[a], path(p.c_str())});
    XrInteractionProfileSuggestedBinding info{XR_TYPE_INTERACTION_PROFILE_SUGGESTED_BINDING};
    info.interactionProfile = path(profile);
    info.countSuggestedBindings = uint32_t(list.size());
    info.suggestedBindings = list.data();
    const XrResult r = xrSuggestInteractionProfileBindings(instance, &info);
    if (XR_FAILED(r))
      std::fprintf(stderr, "host: XR bindings for %s refused (%d)\n", profile, int(r));
  }
  bool createActions();
  bool createSpaces();
  void destroySpaces();
  float floatState(Action a, int hand) {
    XrActionStateGetInfo info{XR_TYPE_ACTION_STATE_GET_INFO};
    info.action = actions[a];
    info.subactionPath = hands[hand];
    XrActionStateFloat state{XR_TYPE_ACTION_STATE_FLOAT};
    return actions[a] && XR_SUCCEEDED(xrGetActionStateFloat(session, &info, &state)) && state.isActive
               ? state.currentState
               : 0.f;
  }
  bool boolState(Action a, int hand) {
    XrActionStateGetInfo info{XR_TYPE_ACTION_STATE_GET_INFO};
    info.action = actions[a];
    info.subactionPath = hands[hand];
    XrActionStateBoolean state{XR_TYPE_ACTION_STATE_BOOLEAN};
    return actions[a] && XR_SUCCEEDED(xrGetActionStateBoolean(session, &info, &state)) && state.isActive &&
           state.currentState;
  }
  void vectorState(Action a, int hand, float out[2]) {
    XrActionStateGetInfo info{XR_TYPE_ACTION_STATE_GET_INFO};
    info.action = actions[a];
    info.subactionPath = hands[hand];
    XrActionStateVector2f state{XR_TYPE_ACTION_STATE_VECTOR2F};
    const bool ok = actions[a] && XR_SUCCEEDED(xrGetActionStateVector2f(session, &info, &state)) && state.isActive;
    out[0] = ok ? state.currentState.x : 0.f;
    out[1] = ok ? state.currentState.y : 0.f;
  }
  // A space in the stage space at `time`: its pose and, if asked, velocities.
  uint32_t locate(XrSpace space, XrTime time, float pose[7], float *linear = nullptr, float *angular = nullptr);
};

bool Xr::State::createActions() {
  hands = {path("/user/hand/left"), path("/user/hand/right")};
  XrActionSetCreateInfo setInfo{XR_TYPE_ACTION_SET_CREATE_INFO};
  std::snprintf(setInfo.actionSetName, sizeof(setInfo.actionSetName), "sourcept_vr");
  std::snprintf(setInfo.localizedActionSetName, sizeof(setInfo.localizedActionSetName), "SourcePT VR");
  setInfo.priority = 0;
  if (XR_FAILED(xrCreateActionSet(instance, &setInfo, &set)))
    return false;
  const struct {
    Action action;
    const char *name, *localized;
    XrActionType type;
  } list[] = {
      {GripPose, "grip_pose", "Hand", XR_ACTION_TYPE_POSE_INPUT},
      {AimPose, "aim_pose", "Pointer", XR_ACTION_TYPE_POSE_INPUT},
      {Trigger, "trigger", "Trigger", XR_ACTION_TYPE_FLOAT_INPUT},
      {TriggerTouch, "trigger_touch", "Trigger touch", XR_ACTION_TYPE_BOOLEAN_INPUT},
      {TriggerClick, "trigger_click", "Trigger click", XR_ACTION_TYPE_BOOLEAN_INPUT},
      {Squeeze, "squeeze", "Grip", XR_ACTION_TYPE_FLOAT_INPUT},
      {SqueezeClick, "squeeze_click", "Grip click", XR_ACTION_TYPE_BOOLEAN_INPUT},
      {Stick, "stick", "Thumbstick", XR_ACTION_TYPE_VECTOR2F_INPUT},
      {StickClick, "stick_click", "Thumbstick click", XR_ACTION_TYPE_BOOLEAN_INPUT},
      {StickTouch, "stick_touch", "Thumbstick touch", XR_ACTION_TYPE_BOOLEAN_INPUT},
      {PrimaryClick, "primary_click", "A or X", XR_ACTION_TYPE_BOOLEAN_INPUT},
      {PrimaryTouch, "primary_touch", "A or X touch", XR_ACTION_TYPE_BOOLEAN_INPUT},
      {SecondaryClick, "secondary_click", "B or Y", XR_ACTION_TYPE_BOOLEAN_INPUT},
      {SecondaryTouch, "secondary_touch", "B or Y touch", XR_ACTION_TYPE_BOOLEAN_INPUT},
      {MenuClick, "menu_click", "Menu", XR_ACTION_TYPE_BOOLEAN_INPUT},
      {SystemClick, "system_click", "System", XR_ACTION_TYPE_BOOLEAN_INPUT},
      {Trackpad, "trackpad", "Trackpad", XR_ACTION_TYPE_VECTOR2F_INPUT},
      {TrackpadClick, "trackpad_click", "Trackpad click", XR_ACTION_TYPE_BOOLEAN_INPUT},
      {TrackpadTouch, "trackpad_touch", "Trackpad touch", XR_ACTION_TYPE_BOOLEAN_INPUT},
      {Haptic, "haptic", "Haptics", XR_ACTION_TYPE_VIBRATION_OUTPUT},
  };
  for (const auto &a : list)
    actions[a.action] = action(a.name, a.localized, a.type);

  using P = std::vector<std::pair<int, std::string>>;
  auto both = [](int a, const char *component) {
    return P{{a, std::string("/user/hand/left/") + component}, {a, std::string("/user/hand/right/") + component}};
  };
  auto join = [](std::initializer_list<P> parts) {
    P all;
    for (const auto &part : parts)
      all.insert(all.end(), part.begin(), part.end());
    return all;
  };
  const P common = join({both(GripPose, "input/grip/pose"), both(AimPose, "input/aim/pose"),
                         both(Haptic, "output/haptic")});
  suggest("/interaction_profiles/oculus/touch_controller",
          join({common, both(Trigger, "input/trigger/value"), both(TriggerTouch, "input/trigger/touch"),
                both(Squeeze, "input/squeeze/value"), both(Stick, "input/thumbstick"),
                both(StickClick, "input/thumbstick/click"), both(StickTouch, "input/thumbstick/touch"),
                P{{PrimaryClick, "/user/hand/right/input/a/click"}, {PrimaryClick, "/user/hand/left/input/x/click"},
                  {PrimaryTouch, "/user/hand/right/input/a/touch"}, {PrimaryTouch, "/user/hand/left/input/x/touch"},
                  {SecondaryClick, "/user/hand/right/input/b/click"}, {SecondaryClick, "/user/hand/left/input/y/click"},
                  {SecondaryTouch, "/user/hand/right/input/b/touch"}, {SecondaryTouch, "/user/hand/left/input/y/touch"},
                  {MenuClick, "/user/hand/left/input/menu/click"}}}));
  suggest("/interaction_profiles/valve/index_controller",
          join({common, both(Trigger, "input/trigger/value"), both(TriggerTouch, "input/trigger/touch"),
                both(TriggerClick, "input/trigger/click"), both(Squeeze, "input/squeeze/value"),
                both(Stick, "input/thumbstick"), both(StickClick, "input/thumbstick/click"),
                both(StickTouch, "input/thumbstick/touch"), both(PrimaryClick, "input/a/click"),
                both(PrimaryTouch, "input/a/touch"), both(SecondaryClick, "input/b/click"),
                both(SecondaryTouch, "input/b/touch"), both(SystemClick, "input/system/click"),
                both(Trackpad, "input/trackpad"), both(TrackpadTouch, "input/trackpad/touch")}));
  suggest("/interaction_profiles/htc/vive_controller",
          join({common, both(Trigger, "input/trigger/value"), both(TriggerClick, "input/trigger/click"),
                both(SqueezeClick, "input/squeeze/click"), both(Trackpad, "input/trackpad"),
                both(TrackpadClick, "input/trackpad/click"), both(TrackpadTouch, "input/trackpad/touch"),
                both(MenuClick, "input/menu/click"), both(SystemClick, "input/system/click")}));
  suggest("/interaction_profiles/microsoft/motion_controller",
          join({common, both(Trigger, "input/trigger/value"), both(SqueezeClick, "input/squeeze/click"),
                both(Stick, "input/thumbstick"), both(StickClick, "input/thumbstick/click"),
                both(Trackpad, "input/trackpad"), both(TrackpadClick, "input/trackpad/click"),
                both(TrackpadTouch, "input/trackpad/touch"), both(MenuClick, "input/menu/click")}));
  suggest("/interaction_profiles/khr/simple_controller",
          join({common, both(TriggerClick, "input/select/click"), both(MenuClick, "input/menu/click")}));
  return true;
}

bool Xr::State::createSpaces() {
  for (int hand = 0; hand < 2; ++hand) {
    XrActionSpaceCreateInfo info{XR_TYPE_ACTION_SPACE_CREATE_INFO};
    info.poseInActionSpace.orientation.w = 1;
    info.subactionPath = hands[hand];
    info.action = actions[GripPose];
    xrCreateActionSpace(session, &info, &gripSpaces[hand]);
    info.action = actions[AimPose];
    xrCreateActionSpace(session, &info, &aimSpaces[hand]);
  }
  XrReferenceSpaceCreateInfo info{XR_TYPE_REFERENCE_SPACE_CREATE_INFO};
  info.poseInReferenceSpace.orientation.w = 1;
  info.referenceSpaceType = XR_REFERENCE_SPACE_TYPE_STAGE;
  stageIsLocal = XR_FAILED(xrCreateReferenceSpace(session, &info, &stage));
  if (stageIsLocal) {
    // No STAGE: LOCAL (the head where it started) with the floor below it.
    info.referenceSpaceType = XR_REFERENCE_SPACE_TYPE_LOCAL;
    info.poseInReferenceSpace.position.y = -xr::kStandingHeight;
    if (XR_FAILED(xrCreateReferenceSpace(session, &info, &stage)))
      return false;
  }
  info = {XR_TYPE_REFERENCE_SPACE_CREATE_INFO};
  info.poseInReferenceSpace.orientation.w = 1;
  info.referenceSpaceType = XR_REFERENCE_SPACE_TYPE_VIEW;
  return XR_SUCCEEDED(xrCreateReferenceSpace(session, &info, &view));
}

void Xr::State::destroySpaces() {
  for (auto *spaces : {&gripSpaces, &aimSpaces})
    for (auto &s : *spaces) {
      if (s)
        xrDestroySpace(s);
      s = XR_NULL_HANDLE;
    }
  for (XrSpace *s : {&stage, &view}) {
    if (*s)
      xrDestroySpace(*s);
    *s = XR_NULL_HANDLE;
  }
}

uint32_t Xr::State::locate(XrSpace space, XrTime time, float pose[7], float *linear, float *angular) {
  XrSpaceVelocity velocity{XR_TYPE_SPACE_VELOCITY};
  XrSpaceLocation location{XR_TYPE_SPACE_LOCATION};
  if (linear || angular)
    location.next = &velocity;
  if (!space || XR_FAILED(xrLocateSpace(space, stage, time, &location)))
    return 0;
  const XrSpaceLocationFlags valid = XR_SPACE_LOCATION_POSITION_VALID_BIT | XR_SPACE_LOCATION_ORIENTATION_VALID_BIT;
  if ((location.locationFlags & valid) != valid)
    return 0;
  pose7(location.pose, pose);
  uint32_t flags = 1;
  if (linear && (velocity.velocityFlags & XR_SPACE_VELOCITY_LINEAR_VALID_BIT)) {
    linear[0] = velocity.linearVelocity.x, linear[1] = velocity.linearVelocity.y, linear[2] = velocity.linearVelocity.z;
    flags |= 2;
  }
  if (angular && (velocity.velocityFlags & XR_SPACE_VELOCITY_ANGULAR_VALID_BIT)) {
    angular[0] = velocity.angularVelocity.x, angular[1] = velocity.angularVelocity.y,
    angular[2] = velocity.angularVelocity.z;
    flags |= 2;
  }
  return flags;
}

Xr::Xr() : m(std::make_unique<State>()) {}
Xr::~Xr() = default;

void Xr::start(HMODULE runtime, xr::StartReply &reply) {
  auto &s = *m;
  reply = {};
  reply.structSize = sizeof(reply);
  if (!s.isActive) {
    s.isActive = reinterpret_cast<PFN_remixapi_XrIsActiveEXT>(GetProcAddress(runtime, "remixapi_XrIsActiveEXT"));
    s.getHandles = reinterpret_cast<PFN_remixapi_XrGetHandlesEXT>(GetProcAddress(runtime, "remixapi_XrGetHandlesEXT"));
    s.claim = reinterpret_cast<PFN_remixapi_XrClaimSessionEXT>(GetProcAddress(runtime, "remixapi_XrClaimSessionEXT"));
    s.beginFrame = reinterpret_cast<PFN_remixapi_XrBeginFrameEXT>(GetProcAddress(runtime, "remixapi_XrBeginFrameEXT"));
  }
  if (!s.isActive || !s.getHandles || !s.claim || !s.beginFrame || !s.isActive()) {
    std::fprintf(stderr, "host: XR unavailable (the runtime has no XR session: rtx.native.xr.enable)\n");
    return;
  }
  remixapi_XrHandlesEXT handles{};
  handles.structSize = sizeof(handles);
  uint32_t renewed = 0;
  if (s.getHandles(&handles) != REMIXAPI_ERROR_CODE_SUCCESS || s.claim(&renewed) != REMIXAPI_ERROR_CODE_SUCCESS ||
      s.getHandles(&handles) != REMIXAPI_ERROR_CODE_SUCCESS) {
    std::fprintf(stderr, "host: XR session not claimed\n");
    return;
  }
  const auto session = reinterpret_cast<XrSession>(handles.session);
  if (s.attached && session == s.session && !renewed) {
    reply.ok = 1;
  } else {
    if (!s.instance) {
      s.instance = reinterpret_cast<XrInstance>(handles.instance);
      s.system = handles.systemId;
      s.getProcAddr = reinterpret_cast<PFN_xrGetInstanceProcAddr>(handles.getInstanceProcAddr);
      bool loaded = true;
#define LOAD(name) loaded = s.load(#name, s.name) && loaded;
      XR_FUNCTIONS(LOAD)
#undef LOAD
      if (!loaded || !s.createActions()) {
        std::fprintf(stderr, "host: XR functions or actions unavailable\n");
        return;
      }
      XrSystemProperties properties{XR_TYPE_SYSTEM_PROPERTIES};
      if (XR_SUCCEEDED(s.xrGetSystemProperties(s.instance, s.system, &properties)))
        std::snprintf(s.systemName, sizeof(s.systemName), "%s", properties.systemName);
    }
    if (s.session)
      s.destroySpaces();
    s.session = session;
    s.local = reinterpret_cast<XrSpace>(handles.space);
    XrSessionActionSetsAttachInfo attach{XR_TYPE_SESSION_ACTION_SETS_ATTACH_INFO};
    attach.countActionSets = 1;
    attach.actionSets = &s.set;
    const XrResult attached = s.xrAttachSessionActionSets(session, &attach);
    if (XR_FAILED(attached) || !s.createSpaces()) {
      std::fprintf(stderr, "host: XR action set not attached (%d)\n", int(attached));
      return;
    }
    s.attached = true;
    std::fprintf(stderr, "host: XR claimed (%s, %ux%u per eye, %s space)\n", s.systemName, handles.eyeWidth,
                 handles.eyeHeight, s.stageIsLocal ? "LOCAL" : "STAGE");
    reply.ok = 1;
  }
  s.eyeWidth = handles.eyeWidth, s.eyeHeight = handles.eyeHeight;
  reply.eyeWidth = s.eyeWidth, reply.eyeHeight = s.eyeHeight;
  std::snprintf(reply.system, sizeof(reply.system), "%s", s.systemName);
}

bool Xr::frame(xr::Snapshot &out) {
  auto &s = *m;
  out = {};
  out.structSize = sizeof(out);
  if (!s.attached)
    return false;
  remixapi_XrFrameEXT frame{};
  frame.structSize = sizeof(frame);
  if (s.beginFrame(&frame) != REMIXAPI_ERROR_CODE_SUCCESS)
    return false;
  out.frame = ++s.frames;
  if ((s.frames % 300) == 1)
    std::fprintf(stderr, "host: XR frame %llu: time %lld, render %u, runtime head %.3f %.3f %.3f\n",
                 static_cast<unsigned long long>(s.frames), static_cast<long long>(frame.displayTime),
                 frame.shouldRender, frame.head[0], frame.head[1], frame.head[2]);
  out.displayTime = frame.displayTime;
  out.shouldRender = frame.shouldRender;

  XrActiveActionSet active{s.set, XR_NULL_PATH};
  XrActionsSyncInfo sync{XR_TYPE_ACTIONS_SYNC_INFO};
  sync.countActiveActionSets = 1;
  sync.activeActionSets = &active;
  s.xrSyncActions(s.session, &sync);

  const XrTime time = frame.displayTime;
  s.lastTime = time;
  const bool head = s.locate(s.view, time, out.head, out.headLinear, out.headAngular) != 0;
  // The eyes, located with the frame in the runtime's space: relative to its
  // head there, then placed on the head here.
  if (head) {
    const Quat headLocal{frame.head[3], frame.head[4], frame.head[5], frame.head[6]};
    const Quat headStage{out.head[3], out.head[4], out.head[5], out.head[6]};
    for (int eye = 0; eye < 2; ++eye) {
      const float *v = frame.views[eye];
      const Quat inverse = conjugate(headLocal);
      const Vec3 offset = rotate(inverse, {v[0] - frame.head[0], v[1] - frame.head[1], v[2] - frame.head[2]});
      const Quat relative = multiply(inverse, {v[3], v[4], v[5], v[6]});
      const Vec3 placed = rotate(headStage, offset);
      const Quat orientation = multiply(headStage, relative);
      for (int i = 0; i < 3; ++i)
        out.eyes[eye][i] = out.head[i] + placed[i];
      for (int i = 0; i < 4; ++i)
        out.eyes[eye][3 + i] = orientation[i];
      for (int i = 0; i < 4; ++i)
        out.fov[eye][i] = v[7 + i];
    }
  }
  out.valid = head;

  for (int hand = 0; hand < 2; ++hand) {
    auto &h = out.hands[hand];
    const uint32_t grip = s.locate(s.gripSpaces[hand], time, h.grip, h.linear, h.angular);
    const uint32_t aim = s.locate(s.aimSpaces[hand], time, h.aim);
    h.flags = (grip ? xr::HandGripValid : 0u) | (grip & 2 ? xr::HandVelocityValid : 0u) |
              (aim ? xr::HandAimValid : 0u);
    XrActionStateGetInfo info{XR_TYPE_ACTION_STATE_GET_INFO};
    info.action = s.actions[State::GripPose];
    info.subactionPath = s.hands[hand];
    XrActionStatePose pose{XR_TYPE_ACTION_STATE_POSE};
    if (XR_SUCCEEDED(s.xrGetActionStatePose(s.session, &info, &pose)) && pose.isActive)
      h.flags |= xr::HandActive;
    h.trigger = s.floatState(State::Trigger, hand);
    h.squeeze = s.floatState(State::Squeeze, hand);
    s.vectorState(State::Stick, hand, h.stick);
    s.vectorState(State::Trackpad, hand, h.trackpad);
    const struct {
      State::Action action;
      uint32_t bit;
    } buttons[] = {{State::TriggerTouch, xr::ButtonTriggerTouch},   {State::TriggerClick, xr::ButtonTriggerClick},
                   {State::SqueezeClick, xr::ButtonSqueezeClick},   {State::StickClick, xr::ButtonStickClick},
                   {State::StickTouch, xr::ButtonStickTouch},       {State::PrimaryClick, xr::ButtonPrimaryClick},
                   {State::PrimaryTouch, xr::ButtonPrimaryTouch},   {State::SecondaryClick, xr::ButtonSecondaryClick},
                   {State::SecondaryTouch, xr::ButtonSecondaryTouch}, {State::MenuClick, xr::ButtonMenuClick},
                   {State::SystemClick, xr::ButtonSystemClick},     {State::TrackpadClick, xr::ButtonTrackpadClick},
                   {State::TrackpadTouch, xr::ButtonTrackpadTouch}};
    for (const auto &b : buttons)
      if (s.boolState(b.action, hand))
        h.buttons |= b.bit;
    // Profiles with a trigger value only: its click past 90%, a grip's click
    // past 70%, as SteamVR derives them.
    if (h.trigger > .9f)
      h.buttons |= xr::ButtonTriggerClick;
    if (h.squeeze > .7f)
      h.buttons |= xr::ButtonSqueezeClick;
    else if (h.buttons & xr::ButtonSqueezeClick)
      h.squeeze = 1;
  }

  // Which controllers: the right hand's profile (else the left's).
  for (int hand : {1, 0}) {
    XrInteractionProfileState state{XR_TYPE_INTERACTION_PROFILE_STATE};
    if (XR_FAILED(s.xrGetCurrentInteractionProfile(s.session, s.hands[hand], &state)) ||
        state.interactionProfile == XR_NULL_PATH)
      continue;
    char name[XR_MAX_PATH_LENGTH] = {};
    uint32_t length = 0;
    s.xrPathToString(s.instance, state.interactionProfile, sizeof(name), &length, name);
    const std::string p = name;
    s.profile = p.find("touch_controller") != std::string::npos   ? xr::ProfileTouch
                : p.find("index_controller") != std::string::npos ? xr::ProfileIndex
                : p.find("vive_controller") != std::string::npos  ? xr::ProfileVive
                : p.find("motion_controller") != std::string::npos ? xr::ProfileWmr
                                                                   : xr::ProfileSimple;
    break;
  }
  out.profile = s.profile;
  return out.valid != 0;
}

void Xr::haptic(const xr::HapticArgs &args) {
  auto &s = *m;
  if (!s.attached || args.hand > 1 || !s.actions[State::Haptic])
    return;
  XrHapticActionInfo info{XR_TYPE_HAPTIC_ACTION_INFO};
  info.action = s.actions[State::Haptic];
  info.subactionPath = s.hands[args.hand];
  XrHapticVibration vibration{XR_TYPE_HAPTIC_VIBRATION};
  vibration.amplitude = args.amplitude < 0 ? 0 : args.amplitude > 1 ? 1 : args.amplitude;
  vibration.duration = args.seconds > 0 ? XrDuration(double(args.seconds) * 1e9) : XR_MIN_HAPTIC_DURATION;
  vibration.frequency = args.frequency > 0 ? args.frequency : XR_FREQUENCY_UNSPECIFIED;
  s.xrApplyHapticFeedback(s.session, &info, reinterpret_cast<const XrHapticBaseHeader *>(&vibration));
}

void Xr::uiLayer(HMODULE runtime, const xr::UiLayerArgs &args) {
  auto &s = *m;
  using SetUiLayerFn = remixapi_ErrorCode(REMIXAPI_CALL *)(const remixapi_XrUiLayerEXT *);
  static const auto setUiLayer =
      reinterpret_cast<SetUiLayerFn>(GetProcAddress(runtime, "remixapi_XrSetUiLayerEXT"));
  if (!setUiLayer || !s.attached)
    return;
  remixapi_XrUiLayerEXT layer{};
  layer.structSize = sizeof(layer);
  layer.enabled = args.enabled;
  layer.headLocked = args.headLocked;
  layer.width = args.width > 0 ? args.width : 1.f;
  std::memcpy(layer.pose, args.pose, sizeof(layer.pose));
  if (args.enabled && !args.headLocked && s.local) {
    // The runtime places the quad in its own space (LOCAL): the stage space's
    // pose there, composed with the quad's in the stage space.
    XrSpaceLocation location{XR_TYPE_SPACE_LOCATION};
    if (XR_SUCCEEDED(s.xrLocateSpace(s.stage, s.local, s.lastTime, &location)) &&
        (location.locationFlags & XR_SPACE_LOCATION_POSITION_VALID_BIT)) {
      const XrPosef &p = location.pose;
      const Quat stage{p.orientation.x, p.orientation.y, p.orientation.z, p.orientation.w};
      const Vec3 moved = rotate(stage, {args.pose[0], args.pose[1], args.pose[2]});
      const Quat turned = multiply(stage, {args.pose[3], args.pose[4], args.pose[5], args.pose[6]});
      layer.pose[0] = p.position.x + moved[0], layer.pose[1] = p.position.y + moved[1],
      layer.pose[2] = p.position.z + moved[2];
      for (int i = 0; i < 4; ++i)
        layer.pose[3 + i] = turned[i];
    }
  }
  setUiLayer(&layer);
}

} // namespace bridge::host
