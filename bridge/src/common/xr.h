#pragma once
// OpenXR through the bridge: the headset and controllers of the runtime's XR
// session (the host's: OpenRemix owns it) for an x86 game's VR (an OpenVR
// shim, SourcePT's src/hl2vr/openvr_api.cpp).
//
// The host claims the session (remix_xr_ext.h) and makes its own actions: the
// usual components of both hands, under every common controller profile. Each
// frame the game asks for the next one (XrFrame): the host begins it (paced
// by the headset: xrWaitFrame) and answers with this frame's poses and the
// components' states. The runtime ends the frame at the game's Present.
//
// Every field is a fixed-size integer or float: the same layout on x86 and
// x64. Poses are in the session's STAGE space (the floor at y 0; LOCAL raised
// by kStandingHeight where the runtime has none): position (meters), then
// orientation (x, y, z, w).
#include <cstdint>

namespace bridge::xr {

inline constexpr uint32_t kVersion = 1;
inline constexpr float kStandingHeight = 1.7f;

enum Profile : uint32_t {
  ProfileNone = 0,
  ProfileTouch,  // /interaction_profiles/oculus/touch_controller
  ProfileIndex,  // /interaction_profiles/valve/index_controller
  ProfileVive,   // /interaction_profiles/htc/vive_controller
  ProfileWmr,    // /interaction_profiles/microsoft/motion_controller
  ProfileSimple, // /interaction_profiles/khr/simple_controller
};

// Hand::buttons.
enum Button : uint32_t {
  ButtonTriggerTouch = 1u << 0,
  ButtonTriggerClick = 1u << 1,
  ButtonSqueezeClick = 1u << 2,
  ButtonStickClick = 1u << 3,
  ButtonStickTouch = 1u << 4,
  ButtonPrimaryClick = 1u << 5,  // A (right) or X (left)
  ButtonPrimaryTouch = 1u << 6,
  ButtonSecondaryClick = 1u << 7, // B or Y
  ButtonSecondaryTouch = 1u << 8,
  ButtonMenuClick = 1u << 9,
  ButtonSystemClick = 1u << 10,
  ButtonTrackpadClick = 1u << 11,
  ButtonTrackpadTouch = 1u << 12,
};

// Hand::flags.
enum HandFlag : uint32_t {
  HandGripValid = 1u << 0,
  HandAimValid = 1u << 1,
  HandVelocityValid = 1u << 2,
  HandActive = 1u << 3, // a controller is bound to this hand
};

struct Hand {
  uint32_t flags;
  uint32_t buttons;
  float grip[7];      // the hand's grip
  float aim[7];       // its pointer
  float linear[3];    // the grip's velocity (m/s, stage space)
  float angular[3];   // its angular velocity (rad/s, stage space)
  float trigger;      // 0..1
  float squeeze;      // 0..1
  float stick[2];     // -1..1 (x right, y forward)
  float trackpad[2];  // -1..1
};

struct Snapshot {
  uint32_t structSize;    // sizeof(Snapshot)
  uint32_t valid;         // the frame was begun and the head is tracked
  uint32_t shouldRender;  // the session is visible
  uint32_t profile;       // Profile of the controllers bound
  int64_t displayTime;    // XrTime the frame is predicted for
  uint64_t frame;         // frames begun so far
  float head[7];          // the head (VIEW), stage space
  float headLinear[3];
  float headAngular[3];
  float eyes[2][7];       // the eyes (left, right), stage space
  float fov[2][4];        // their XrFovf: left, right, up, down (radians)
  Hand hands[2];          // left, right
};
static_assert(sizeof(Hand) == 112, "the same layout on x86 and x64");
static_assert(sizeof(Snapshot) == 400, "the same layout on x86 and x64");

struct StartReply {
  uint32_t structSize;  // sizeof(StartReply)
  uint32_t ok;          // the session is claimed and the actions attached
  uint32_t eyeWidth, eyeHeight; // the runtime's per-eye image size
  char system[128];     // the headset's system name
};

// The game's UI in the headset (an overlay the game shows: the runtime's UI
// quad layer, remixapi_XrSetUiLayerEXT).
struct UiLayerArgs {
  uint32_t enabled;
  uint32_t headLocked; // the pose is relative to the head, else in the stage space
  float pose[7];       // the quad's centre, facing +z
  float width;         // meters
};
static_assert(sizeof(UiLayerArgs) == 40, "the same layout on x86 and x64");

struct HapticArgs {
  uint32_t hand;      // 0 left, 1 right
  float amplitude;    // 0..1
  float seconds;      // 0: the runtime's minimum
  float frequency;    // Hz; 0: unspecified
};

} // namespace bridge::xr
