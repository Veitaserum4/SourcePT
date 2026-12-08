// HL2VR (Half-Life 2: VR Mod) on SourcePT: a stand-in for the mod's own DXVK
// (bin/dxvk_d3d9.dll).
//
// HL2VR's client.dll imports one function from its DXVK build,
// dxvkGetHL2VRInterop, and calls nine methods of the object it returns (slots
// 3..11). With -vulkan, the engine's D3D9 runs on that DXVK and those methods
// hand the eyes to SteamVR on DXVK's submit thread. Without -vulkan the
// engine's D3D9 is SourcePT's path (shaderapidx9.dll, d3d9.dll), no such
// thread exists, and the real methods wait for it forever. These return at
// once instead; none of the client's calls reads a result.
//
// Each method pops the real one's argument bytes (thiscall: the callee pops),
// so the caller's stack stays balanced. Per frame the client calls [9] (a
// flag), [6] (the frame index), [8] (the frame number and two blocks), [7]
// (the head pose, 3x4) and [11] (near, far); once [1], [3] and [5] (the eyes'
// target size: both eyes side by side, _rt_two_eyes_0).
//
// SourcePT reads that size (SourcePT_HL2VREyeTarget) to take the left eye's
// half of the target as its main view (src/d3d_hooks.cpp).
//
// The first calls of each slot are logged with OPENREMIX_PROXY_HL2VR_LOG=1
// (dxvk_stub.log, next to this DLL).
#include <windows.h>

#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <share.h>

namespace {
  volatile LONG g_eyeWidth = 0, g_eyeHeight = 0; // the target: both eyes
  volatile LONG g_overlayArgs[5] = {};           // slot 1's arguments
  FILE *g_log = nullptr;
  long g_calls[12] = {};

  bool logging() {
    static const bool on = [] {
      char v[8] = {};
      return GetEnvironmentVariableA("OPENREMIX_PROXY_HL2VR_LOG", v, sizeof(v)) && v[0] == '1';
    }();
    return on;
  }

  void logCall(int slot, const char *format, ...) {
    if (!logging())
      return;
    const long n = InterlockedIncrement(&g_calls[slot]);
    if (n > 40 && (n % 2000) != 0)
      return;
    if (!g_log) {
      char path[MAX_PATH] = {};
      HMODULE self = nullptr;
      GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                         reinterpret_cast<LPCSTR>(&logCall), &self);
      GetModuleFileNameA(self, path, MAX_PATH);
      char *slash = strrchr(path, '\\');
      if (slash)
        strcpy_s(slash + 1, size_t(path + MAX_PATH - (slash + 1)), "dxvk_stub.log");
      g_log = _fsopen(path, "w", _SH_DENYNO);
      if (!g_log)
        return;
    }
    fprintf(g_log, "%8lu [%d] #%ld ", GetTickCount(), slot, n);
    va_list args;
    va_start(args, format);
    vfprintf(g_log, format, args);
    va_end(args);
    fputc('\n', g_log);
    fflush(g_log);
  }

  float asFloat(int bits) {
    float f;
    memcpy(&f, &bits, sizeof f);
    return f;
  }

  class Interop {
  public:
    virtual void *destroy(unsigned) { return this; }                // [0] ret 4 (never called)
    // [1] ret 0x14: once, the game's overlay and its texture (handed to
    // SteamVR by the real one): kept for SourcePT, which takes what is drawn
    // into it as the UI (SourcePT_HL2VROverlayArgs).
    virtual void slot1(int a, int b, int c, int d, int e) {
      const int args[5] = {a, b, c, d, e};
      for (int i = 0; i < 5; ++i)
        InterlockedExchange(&g_overlayArgs[i], args[i]);
      logCall(1, "%08x %08x %08x %08x %08x", a, b, c, d, e);
    }
    virtual void slot2() { logCall(2, "()"); }                      // [2] ret 0
    virtual void flag3(int on) { logCall(3, "flag %d", on & 0xff); } // [3] ret 4
    virtual void flag4(int on) { logCall(4, "flag %d", on & 0xff); } // [4] ret 4
    virtual void size5(int width, int height, int n) {              // [5] ret 0xc
      InterlockedExchange(&g_eyeWidth, width);
      InterlockedExchange(&g_eyeHeight, height);
      logCall(5, "size %d x %d, %d", width, height, n);
    }
    // [6] ret 8: with each frame (a: the frame index); the real one waits for
    // DXVK's submit thread. The headset's frame begins at [8] instead, where
    // the game takes the poses it renders with.
    virtual void wait6(int a, int b) { logCall(6, "(%d, %d)", a, b); }
    virtual void pose7(const float *m) {                            // [7] ret 4
      if (m)
        logCall(7, "head %.3f %.3f %.3f", m[3], m[7], m[11]);
    }
    // [8] ret 0x10: the frame's head poses (a: for rendering, b: for the
    // game; one TrackedDevicePose_t each), which the real one fills from
    // SteamVR's WaitGetPoses on its submit thread. Here SourcePT's OpenVR
    // runtime begins the headset's frame for this frame number (paced by the
    // headset) and gives its poses: the frame the runtime then shows is the one
    // rendered with them.
    virtual void submit8(unsigned lo, unsigned hi, void *a, void *b) {
      logCall(8, "frame %llu, %p, %p", (unsigned long long)hi << 32 | lo, a, b);
      using PosesFn = void (*)(void *, void *, uint32_t, uint32_t);
      static PosesFn poses = [] {
        const HMODULE openvr = GetModuleHandleA("openvr_api.dll");
        return openvr ? reinterpret_cast<PosesFn>(GetProcAddress(openvr, "SourcePT_OpenVRPoses")) : nullptr;
      }();
      if (poses)
        poses(a, b, lo, hi);
    }
    virtual void flag9(int on) { logCall(9, "flag %d", on & 0xff); } // [9] ret 4
    virtual void floats10(int a, int b, int c, int d, int e, int f, int g) { // [10] ret 0x1c
      logCall(10, "%.3f %.3f %.3f %.3f %.3f %.3f %.3f", asFloat(a), asFloat(b), asFloat(c), asFloat(d), asFloat(e),
              asFloat(f), asFloat(g));
    }
    virtual void clip11(int zNear, int zFar) { logCall(11, "near %.3f far %.3f", asFloat(zNear), asFloat(zFar)); } // [11] ret 8
  };

  Interop g_interop;
} // namespace

// Exported as ?dxvkGetHL2VRInterop@@YAPAVIHL2VRInterop@@XZ (hl2vr/dxvk_d3d9.def).
extern "C" void *hl2vrInterop() { return &g_interop; }

// The eyes' target (both eyes side by side), once the client has made it.
extern "C" BOOL SourcePT_HL2VREyeTarget(int *width, int *height) {
  const LONG w = g_eyeWidth, h = g_eyeHeight;
  if (width)
    *width = w;
  if (height)
    *height = h;
  return w > 0 && h > 0;
}

// Slot 1's arguments (the game's overlay and its texture), once given.
extern "C" BOOL SourcePT_HL2VROverlayArgs(uint32_t out[5]) {
  bool any = false;
  for (int i = 0; i < 5; ++i)
    any |= (out[i] = uint32_t(g_overlayArgs[i])) != 0;
  return any;
}

BOOL WINAPI DllMain(HINSTANCE, DWORD, LPVOID) { return TRUE; }
