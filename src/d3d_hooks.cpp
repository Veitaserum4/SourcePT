// Define the D3D9 interface GUIDs (IID_IDirect3DTexture9) in this unit.
#include <initguid.h>

#include "d3d_hooks.h"
#include "diag.h"
#include "engine_hooks.h"
#include "sky_faces.h"

#include "bsp_world.h"
#include "game.h"
#include "remix_output.h"
#include "vertex_program.h"
#include "dxvk_hash.h"
#include "host_passes.h"
#include "shader_bytecode.h"
#include "d3d_method.h"
#include "query_profile.h"

#include <algorithm>
#include <climits>
#include <lz4.h>
#include <psapi.h>

#include <array>
#include <atomic>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <mutex>
#include <unordered_map>
#include <unordered_set>
#include <deque>
#include <cstdarg>
#include <string>
#include <vector>
#include <map>
#include <array>

namespace proxy::d3d {
namespace {

// Entropy : Zero 2 runs on D3D9Ex and uploads UI/particle textures through
// surfaces; the extra hooks below are for it alone, the other games keep
// their original behaviour.
#if defined(PROXY_GAME_SDK2013SP_X32)
constexpr bool kEz2 = true;
#else
constexpr bool kEz2 = false;
#endif
// Texture writes that reach D3D as UpdateSurface from a system-memory surface
// (updateSurface below). Team Fortress 2 x64: its shader API writes textures it
// cannot lock (TexImage2D, TexSubImage2D: the font pages' glyphs) into a
// temporary system-memory surface the size of the rectangle and copies that to
// the level at a destination point (BlitTextureBits, shaderapidx9.dll of Oct
// 2026); nothing is locked on the texture itself. The x86 build of that engine
// (Source SDK Base 2013 Multiplayer's) has the same path.
#if defined(PROXY_GAME_SDK2013SP_X32) || defined(PROXY_GAME_SDK2013MP_X64) || defined(PROXY_GAME_SDK2013MP_X32) || \
    defined(PROXY_GAME_SOURCE_ENGINE)
constexpr bool kSurfaceUploads = true;
#else
constexpr bool kSurfaceUploads = false;
#endif

// Vtable slots.
enum : unsigned {
  // IUnknown
  kRelease = 2,
  // IDirect3D9
  kD3DCreateDevice = 16,
  kD3DCreateDeviceEx = 20,
  // IDirect3DDevice9
  kReset = 16,
  kPresent = 17,
  kCreateTexture = 23,
  kCreateVolumeTexture = 24,
  kCreateVertexBuffer = 26,
  kCreateIndexBuffer = 27,
  kUpdateSurface = 30,
  kUpdateTexture = 31,
  kGetRenderTargetData = 32,
  kStretchRect = 34,
  kSetRenderTarget = 37,
  kSetViewport = 47,
  kClear = 43,
  kSetTransform = 44,
  kMultiplyTransform = 46,
  kSetMaterial = 49,
  kSetLight = 51,
  kLightEnable = 53,
  kSetRenderState = 57,
  kGetTexture = 64,
  kSetTexture = 65,
  kSetTextureStageState = 67,
  kSetSamplerState = 69,
  kSetScissorRect = 75,
  kDrawPrimitive = 81,
  kDrawIndexedPrimitive = 82,
  kDrawPrimitiveUP = 83,
  kDrawIndexedPrimitiveUP = 84,
  kSetVertexDeclaration = 87,
  kSetFVF = 89,
  kCreateVertexShader = 91,
  kSetVertexShader = 92,
  kSetVertexShaderConstantF = 94,
  kSetVertexShaderConstantI = 96,
  kSetVertexShaderConstantB = 98,
  kSetStreamSource = 100,
  kSetIndices = 104,
  kCreatePixelShader = 106,
  kSetPixelShader = 107,
  kSetPixelShaderConstantF = 109,
  kSetPixelShaderConstantI = 111,
  kSetPixelShaderConstantB = 113,
  kCreateQuery = 118,
  // IDirect3DQuery9
  kQueryIssue = 6,
  kQueryGetData = 7,
  // IDirect3DVertexBuffer9 / IDirect3DIndexBuffer9
  kBufferLock = 11,
  kBufferUnlock = 12,
  // IDirect3DTexture9
  kTextureGetSurfaceLevel = 18,
  kTextureLockRect = 19,
  kTextureUnlockRect = 20,
  // IDirect3DSurface9
  kSurfaceLockRect = 13,
  kSurfaceUnlockRect = 14,
  // IDirect3DVolumeTexture9
  kVolumeTextureLockBox = 19,
  kVolumeTextureUnlockBox = 20,
};

void **vtableOf(void *object) { return *static_cast<void ***>(object); }

// Replaces a vtable entry; returns the previous function.
void *patch(void **vtable, unsigned slot, void *hook) {
  DWORD old;
  VirtualProtect(&vtable[slot], sizeof(void *), PAGE_READWRITE, &old);
  void *previous = vtable[slot];
  vtable[slot] = hook;
  VirtualProtect(&vtable[slot], sizeof(void *), old, &old);
  return previous;
}

template <class Fn> void hookSlot(void **vtable, unsigned slot, Fn hook, Fn &original) {
  original = reinterpret_cast<Fn>(patch(vtable, slot, reinterpret_cast<void *>(hook)));
}

// The resources' hooks, per class. One D3D9 interface can be implemented by
// several classes: Windows' own d3d9.dll has one per pool for buffers (a
// managed vertex buffer's vtable is not a default one's), where DXVK has one
// class per interface. Each class's vtable is hooked when its first object is
// seen (see), and a hook calls the original of its own object's class
// (original): another class's function on it misbehaves (a managed buffer
// locked through the default class's Lock returned success and no memory).
template <unsigned N> class ClassHooks {
public:
  explicit ClassHooks(const unsigned (&slots)[N]) {
    for (unsigned i = 0; i < N; ++i)
      slots_[i] = slots[i];
  }
  // Hooks `object`'s class unless it is (any thread; once per class).
  void see(void *object, const std::array<void *, N> &hooks) {
    if (find(object))
      return;
    std::lock_guard<std::mutex> guard(lock_);
    const unsigned n = count_.load(std::memory_order_relaxed);
    if (find(object) || n == kClasses)
      return; // more classes than expected: the others stay unhooked
    Class &c = classes_[n];
    c.vtable = vtableOf(object);
    for (unsigned i = 0; i < N; ++i)
      c.original[i] = c.vtable[slots_[i]];
    // Published before its vtable is patched: a hook always finds its class.
    count_.store(n + 1, std::memory_order_release);
    for (unsigned i = 0; i < N; ++i)
      patch(c.vtable, slots_[i], hooks[i]);
  }
  // `object`'s function i: its class's original, or, for a class not hooked
  // (objects the proxy made through the real entry points), its vtable's.
  template <class Fn> Fn original(const void *object, unsigned i) const {
    const Class *c = find(object);
    return reinterpret_cast<Fn>(c ? c->original[i] : (*static_cast<void *const *const *>(object))[slots_[i]]);
  }
  unsigned classes() const { return count_.load(std::memory_order_acquire); }

private:
  static constexpr unsigned kClasses = 8;
  struct Class {
    void **vtable = nullptr;
    void *original[N] = {};
  };
  const Class *find(const void *object) const {
    void *const *vtable = *static_cast<void *const *const *>(object);
    for (unsigned i = 0, n = count_.load(std::memory_order_acquire); i < n; ++i)
      if (classes_[i].vtable == vtable)
        return &classes_[i];
    return nullptr;
  }
  unsigned slots_[N] = {};
  Class classes_[kClasses];
  std::atomic<unsigned> count_{0};
  std::mutex lock_;
};

uint64_t nowUs() {
  static const double usPerTick = [] {
    LARGE_INTEGER f;
    QueryPerformanceFrequency(&f);
    return 1e6 / double(f.QuadPart);
  }();
  LARGE_INTEGER t;
  QueryPerformanceCounter(&t);
  return uint64_t(double(t.QuadPart) * usPerTick);
}

struct Stats {
  std::atomic<uint64_t> usPresent{0}, usLock{0};
  std::atomic<uint32_t> frames{0}, dip{0}, dp{0}, dipUP{0}, dpUP{0}, depthDraws{0}, occlusionQueries{0}, occluderDraws{0}, occluderClears{0}, occluderViewChanged{0}, queriesVisible{0}, queriesHidden{0}, rtChanges{0}, textureBinds{0};
  std::atomic<uint32_t> vsConstCalls{0}, streamSets{0}, partialTextureLocks{0};
  // Fixed-function state calls (game::kFixedFunction) and the draws without a vertex shader.
  std::atomic<uint32_t> setTransforms{0}, setFVFs{0}, stageStates{0}, setLights{0}, fixedDraws{0}, fvfDraws{0};
  std::atomic<uint32_t> vertexPrograms{0}; // vertex shaders decoded since launch
  std::atomic<uint64_t> dipPrims{0};
  std::atomic<uint64_t> shadowBytes{0}, shadowCopies{0}, wholeLocks{0}, usShadow{0};
  std::atomic<uint32_t> skyDraws{0}, skyCaptures{0}, skyUpdates{0}, skyFailures{0};
  std::atomic<uint64_t> usSky{0}, usSkyReadback{0};
} g_stats;

// --- Buffer shadows -------------------------------------------------------
// CPU copies of vertex/index buffer contents, captured at Unlock.
struct Shadow {
  std::vector<uint8_t> data;
  uint32_t version = 0;
  bool dynamic = false;
  bool is32 = false;
  uint8_t *lockPtr = nullptr;
  uint32_t lockOffset = 0, lockSize = 0;
  bool lockReadOnly = false;
  uint32_t usage = 0, pool = 0, lockFlags = 0; // diagnostics
};
// Diagnostics: Unlock write-back cost per (usage, pool, lock flags).
struct CopyClass {
  uint64_t us = 0, bytes = 0, copies = 0;
};
std::unordered_map<uint64_t, CopyClass> g_copyClasses;
std::mutex g_shadowLock;
std::unordered_map<const void *, Shadow> g_shadows;

using ReleaseFn = ULONG(STDMETHODCALLTYPE *)(IUnknown *);
using LockFn = HRESULT(STDMETHODCALLTYPE *)(void *, UINT, UINT, void **, DWORD);
using UnlockFn = HRESULT(STDMETHODCALLTYPE *)(void *);
// Vertex and index buffers: Release, Lock, Unlock.
enum : unsigned { kBufRelease, kBufLock, kBufUnlock };
ClassHooks<3> g_vbClasses({kRelease, kBufferLock, kBufferUnlock}), g_ibClasses({kRelease, kBufferLock, kBufferUnlock});

void forget(const void *buffer) {
  std::lock_guard<std::mutex> lock(g_shadowLock);
  g_shadows.erase(buffer);
}

// Locked buffer memory is GPU memory mapped write-combined (DXVK): writes are
// fast, reads crawl (~5 MB/s). A writable lock therefore hands the game its
// range of the shadow, which holds the buffer's current contents, and Unlock
// writes that range to the real mapping. Read-only locks get the real memory.
// Returns the pointer to give the caller.
void *noteLock(void *buffer, UINT offset, UINT size, void *ptr, DWORD flags) {
  std::lock_guard<std::mutex> lock(g_shadowLock);
  auto it = g_shadows.find(buffer);
  if (it == g_shadows.end())
    return ptr;
  auto &s = it->second;
  s.lockPtr = static_cast<uint8_t *>(ptr);
  s.lockOffset = offset;
  s.lockSize = size ? size : uint32_t(s.data.size()) - offset;
  if (!size)
    ++g_stats.wholeLocks;
  s.lockReadOnly = (flags & D3DLOCK_READONLY) != 0;
  s.lockFlags = flags;
  if (s.lockReadOnly || offset >= s.data.size() || s.lockSize > s.data.size() - offset)
    return ptr;
  return s.data.data() + offset;
}

void noteUnlock(void *buffer) {
  std::lock_guard<std::mutex> lock(g_shadowLock);
  auto it = g_shadows.find(buffer);
  if (it == g_shadows.end())
    return;
  auto &s = it->second;
  if (s.lockPtr && !s.lockReadOnly && s.lockOffset < s.data.size() && s.lockSize <= s.data.size() - s.lockOffset) {
    const uint64_t t0 = nowUs();
    std::memcpy(s.lockPtr, s.data.data() + s.lockOffset, s.lockSize);
    const uint64_t t1 = nowUs();
    g_stats.usShadow += t1 - t0;
    {
      auto &c = g_copyClasses[(uint64_t(s.usage) << 32) | (uint64_t(s.pool) << 24) | s.lockFlags];
      c.us += t1 - t0;
      c.bytes += s.lockSize;
      ++c.copies;
    }
    g_stats.shadowBytes += s.lockSize;
    ++g_stats.shadowCopies;
    ++s.version;
  }
  s.lockPtr = nullptr;
}

ULONG bufferRelease(const ClassHooks<3> &classes, IUnknown *self) {
  const ULONG refs = classes.original<ReleaseFn>(self, kBufRelease)(self);
  if (refs == 0)
    forget(self);
  return refs;
}
HRESULT bufferLock(const ClassHooks<3> &classes, void *self, UINT offset, UINT size, void **data, DWORD flags) {
  const uint64_t t0 = nowUs();
  const HRESULT hr = classes.original<LockFn>(self, kBufLock)(self, offset, size, data, flags);
  g_stats.usLock += nowUs() - t0;
  if (SUCCEEDED(hr) && data)
    *data = noteLock(self, offset, size, *data, flags);
  return hr;
}
HRESULT bufferUnlock(const ClassHooks<3> &classes, void *self) {
  noteUnlock(self);
  return classes.original<UnlockFn>(self, kBufUnlock)(self);
}
ULONG STDMETHODCALLTYPE vbRelease(IUnknown *self) { return bufferRelease(g_vbClasses, self); }
ULONG STDMETHODCALLTYPE ibRelease(IUnknown *self) { return bufferRelease(g_ibClasses, self); }
HRESULT STDMETHODCALLTYPE vbLock(void *self, UINT offset, UINT size, void **data, DWORD flags) {
  return bufferLock(g_vbClasses, self, offset, size, data, flags);
}
HRESULT STDMETHODCALLTYPE ibLock(void *self, UINT offset, UINT size, void **data, DWORD flags) {
  return bufferLock(g_ibClasses, self, offset, size, data, flags);
}
HRESULT STDMETHODCALLTYPE vbUnlock(void *self) { return bufferUnlock(g_vbClasses, self); }
HRESULT STDMETHODCALLTYPE ibUnlock(void *self) { return bufferUnlock(g_ibClasses, self); }

// --- Textures --------------------------------------------------------------
// Level 0 of 2D textures goes to the Remix output at UnlockRect, straight
// from the locked memory (no CPU copy is kept).
struct TextureLock {
  const uint8_t *bits = nullptr;
  uint32_t pitch = 0;
  bool hasRect = false;
  RECT rect = {};
};
std::mutex g_textureLocks;
std::unordered_map<const void *, TextureLock> g_lockedTextures;
// A texture level's key in g_lockedTextures (a surface's is the surface):
// levels are few and the objects far apart.
const void *levelKey(const void *texture, UINT level) { return static_cast<const uint8_t *>(texture) + level; }

using TextureLockRectFn = HRESULT(STDMETHODCALLTYPE *)(IDirect3DTexture9 *, UINT, D3DLOCKED_RECT *, const RECT *,
                                                       DWORD);
using TextureUnlockRectFn = HRESULT(STDMETHODCALLTYPE *)(IDirect3DTexture9 *, UINT);
using GetSurfaceLevelFn = HRESULT(STDMETHODCALLTYPE *)(IDirect3DTexture9 *, UINT, IDirect3DSurface9 **);
// 2D textures: Release, GetSurfaceLevel, LockRect, UnlockRect.
enum : unsigned { kTexRelease, kTexGetSurfaceLevel, kTexLockRect, kTexUnlockRect };
ClassHooks<4> g_textureClasses({kRelease, kTextureGetSurfaceLevel, kTextureLockRect, kTextureUnlockRect});

// Volume textures (Entropy : Zero 2's colour-correction lookup, which the
// night vision pass samples): a default-pool volume cannot be locked to read
// it back, so what the engine writes is copied at UnlockBox.
struct VolumeCopy {
  uint32_t width = 0, height = 0, depth = 0, version = 0;
  std::vector<uint8_t> pixels; // B8G8R8A8
};
struct VolumeLock {
  uint8_t *bits = nullptr;
  uint32_t rowPitch = 0, slicePitch = 0, left = 0, top = 0, front = 0;
};
std::mutex g_volumeMutex;
std::unordered_map<const void *, VolumeCopy> g_volumeCopies;
std::unordered_map<const void *, VolumeLock> g_volumeLocks;
using VolumeLockBoxFn = HRESULT(STDMETHODCALLTYPE *)(IDirect3DVolumeTexture9 *, UINT, D3DLOCKED_BOX *, const D3DBOX *,
                                                     DWORD);
using VolumeUnlockBoxFn = HRESULT(STDMETHODCALLTYPE *)(IDirect3DVolumeTexture9 *, UINT);
ReleaseFn g_volumeRelease = nullptr;
VolumeLockBoxFn g_volumeLockBox = nullptr;
VolumeUnlockBoxFn g_volumeUnlockBox = nullptr;

ULONG STDMETHODCALLTYPE volumeRelease(IUnknown *self) {
  const ULONG count = g_volumeRelease(self);
  if (count == 0) {
    std::lock_guard<std::mutex> lock(g_volumeMutex);
    g_volumeCopies.erase(self);
    g_volumeLocks.erase(self);
  }
  return count;
}

HRESULT STDMETHODCALLTYPE volumeLockBox(IDirect3DVolumeTexture9 *self, UINT level, D3DLOCKED_BOX *locked,
                                        const D3DBOX *box, DWORD flags) {
  const HRESULT hr = g_volumeLockBox(self, level, locked, box, flags);
  if (SUCCEEDED(hr) && level == 0 && locked && locked->pBits && !(flags & D3DLOCK_READONLY)) {
    std::lock_guard<std::mutex> lock(g_volumeMutex);
    g_volumeLocks[self] = {static_cast<uint8_t *>(locked->pBits), uint32_t(locked->RowPitch),
                           uint32_t(locked->SlicePitch), box ? box->Left : 0, box ? box->Top : 0,
                           box ? box->Front : 0};
  }
  return hr;
}

HRESULT STDMETHODCALLTYPE volumeUnlockBox(IDirect3DVolumeTexture9 *self, UINT level) {
  if (level == 0) {
    VolumeLock locked;
    bool have = false;
    {
      std::lock_guard<std::mutex> lock(g_volumeMutex);
      if (auto it = g_volumeLocks.find(self); it != g_volumeLocks.end()) {
        locked = it->second;
        have = true;
        g_volumeLocks.erase(it);
      }
    }
    D3DVOLUME_DESC desc = {};
    if (have && SUCCEEDED(self->GetLevelDesc(0, &desc)) && desc.Width && desc.Height && desc.Depth &&
        uint64_t(desc.Width) * desc.Height * desc.Depth <= 512u * 512u * 512u &&
        (desc.Format == D3DFMT_A8R8G8B8 || desc.Format == D3DFMT_X8R8G8B8)) {
      std::lock_guard<std::mutex> lock(g_volumeMutex);
      auto &copy = g_volumeCopies[self];
      if (copy.width != desc.Width || copy.height != desc.Height || copy.depth != desc.Depth) {
        copy.width = desc.Width;
        copy.height = desc.Height;
        copy.depth = desc.Depth;
        copy.pixels.assign(size_t(desc.Width) * desc.Height * desc.Depth * 4, 255);
      }
      // The locked region (the whole volume unless the engine gave a box) from its memory.
      const uint32_t width = desc.Width - locked.left, height = desc.Height - locked.top,
                     depth = desc.Depth - locked.front;
      for (uint32_t z = 0; z < depth; ++z)
        for (uint32_t y = 0; y < height; ++y)
          std::memcpy(copy.pixels.data() +
                          ((size_t(z + locked.front) * desc.Height + y + locked.top) * desc.Width + locked.left) * 4,
                      locked.bits + size_t(z) * locked.slicePitch + size_t(y) * locked.rowPitch, size_t(width) * 4);
      if (desc.Format == D3DFMT_X8R8G8B8)
        for (size_t i = 3; i < copy.pixels.size(); i += 4)
          copy.pixels[i] = 255;
      ++copy.version;
    }
  }
  return g_volumeUnlockBox(self, level);
}

using CreateVolumeTextureFn = HRESULT(STDMETHODCALLTYPE *)(IDirect3DDevice9 *, UINT, UINT, UINT, UINT, DWORD,
                                                           D3DFORMAT, D3DPOOL, IDirect3DVolumeTexture9 **, HANDLE *);
CreateVolumeTextureFn g_createVolumeTexture = nullptr;

HRESULT STDMETHODCALLTYPE createVolumeTexture(IDirect3DDevice9 *dev, UINT width, UINT height, UINT depth, UINT levels,
                                              DWORD usage, D3DFORMAT format, D3DPOOL pool,
                                              IDirect3DVolumeTexture9 **out, HANDLE *shared) {
  const HRESULT hr = g_createVolumeTexture(dev, width, height, depth, levels, usage, format, pool, out, shared);
  if (SUCCEEDED(hr) && out && *out) {
    {
      // A new volume can take the address of a released one.
      std::lock_guard<std::mutex> lock(g_volumeMutex);
      g_volumeCopies.erase(*out);
      g_volumeLocks.erase(*out);
    }
    if (!g_volumeLockBox) {
      void **vt = vtableOf(*out);
      hookSlot(vt, kRelease, &volumeRelease, g_volumeRelease);
      hookSlot(vt, kVolumeTextureLockBox, &volumeLockBox, g_volumeLockBox);
      hookSlot(vt, kVolumeTextureUnlockBox, &volumeUnlockBox, g_volumeUnlockBox);
    }
  }
  return hr;
}

// Render-target textures (CreateTexture with D3DUSAGE_RENDERTARGET) and the
// one render target 0 currently belongs to.
struct TargetTexture {
  uint32_t width, height;
  D3DFORMAT format;
};
std::unordered_map<const void *, TargetTexture> g_targetTextures;
const void *g_renderTargetTexture = nullptr;

// Render-target textures an addon renders views into (noteNativeView) and
// those the scene samples (noteSceneSample), by the frame of the last.
std::unordered_map<const void *, uint64_t> g_nativeTargets, g_sceneSampled;
// An engine target bound inside an addon's view (noteNativeView, nested): until it is unbound.
const void *g_nativeBound = nullptr;
constexpr uint64_t kNativeFrames = 600, kSceneSampleFrames = 120;
std::atomic<uint32_t> g_nativeDraws{0}, g_nativeViews{0};

// Painted render targets (d3d_hooks.h), by texture.
struct Painted {
  bool valid = true;    // D3D holds everything drawn into it since its last whole clear
  bool native = false;  // taken from D3D rather than replayed; kept once set
  uint32_t version = 1; // of its contents
  uint32_t ops = 0;     // draws, clears and copies in frame opsFrame
  uint64_t opsFrame = 0;
};
std::unordered_map<const void *, Painted> g_painted;
constexpr uint32_t kPaintedOps = 64, kPaintedSide = 2048;
std::atomic<uint32_t> g_paintedDraws{0};
Painted *paintedTarget(const void *texture);
void paintedOp(Painted &painted, bool partial);
bool paintedDraw();

// Render-target textures the scene samples (requestTargetContents). D3D
// rasterizes nothing else: their 2D draws are let through, and when the
// target is left its image is read back, reduced to at most kReadSize on its longer side
// (a readback costs about 1.3 ms per MiB here, and the upload more).
// A target that receives 3D draws, or draws that write a depth buffer, is a
// scene view (water reflection, shadows) and is left alone for good. A 2D
// draw that only tests depth is not one: a screen an addon draws with a
// material that lacks $ignorez (GPhone's display, drawn through UnlitGeneric
// with $vertexalpha into a target without a depth buffer) was taken for a
// scene view and never read, its model left untextured.
//
// A target sampled by a draw rasterized into one of these is wanted too (a
// screen composed from another target, the phone's content drawn first into
// a target of its own), for kChainFrames after: it is drawn only as often as
// the screen is.
//
// The readback is deferred: leaving the target only issues the copy into the
// texture's own system-memory surface (and has D3D submit it); the surface is
// locked when the target is left again in a later frame, or at that frame's
// Present, when the GPU has long finished the copy. Locking it at once made
// D3D submit the frame's queued work and wait for the GPU to run it: ~3 ms
// per readback of which the copy itself is a tenth. The image drawn in frame
// N is read during frame N + 1 and shown by that frame, as it was before (it
// used to be read in frame N and applied after its Present).
// OPENREMIX_PROXY_TARGET_READ_DEFER=0 locks at once, as before.
namespace targetread {
// kMaxSize: a screen-sized menu (VRMod's spawn and context menus are drawn
// at ScrW x ScrH) is read too; kReadSize keeps its text legible.
constexpr uint32_t kReadSize = 1024, kMaxSize = 4096, kWantedFrames = 30, kChainFrames = 600;
struct Live {
  bool scene = false, dirty = false;
  bool requested = false, chained = false;
  uint64_t wanted = 0;  // g_d3dFrame of the scene's last request
  uint64_t sampled = 0; // g_d3dFrame of the last rasterized draw sampling it
  // The copy issued and not yet read: into `system`, in frame `issued`.
  IDirect3DSurface9 *system = nullptr;
  uint32_t width = 0, height = 0;
  D3DFORMAT format = D3DFMT_UNKNOWN;
  bool pending = false;
  uint64_t issued = 0;
  // Drawn while nothing read it (Unread): read at the next Present.
  bool readNow = false;
};
std::unordered_map<const void *, Live> g_live;
// Small targets drawn in 2D before (or long after) anything reads them. A VR
// menu (VRMod's VRUtilMenuOpen) draws its texture once, when it opens, and
// again only when it changes; the scene asks for the texture only from the
// next frame on, which used to find it never drawn. Such draws are rasterized
// anyway, and the first request reads what they left. A target drawn every
// frame for kUnreadRunFrames without being read (the engine's own
// post-processing targets) stops being drawn until something asks for it.
struct Unread {
  bool scene = false, ignored = false, drawn = false;
  uint64_t last = 0; // g_d3dFrame of the last draw
  uint32_t run = 0;  // consecutive frames drawn
};
std::unordered_map<const void *, Unread> g_unread;
constexpr uint32_t kUnreadRunFrames = 300, kUnreadTargets = 64;
IDirect3DSurface9 *g_small = nullptr; // StretchRect destination, shared (copies are issued in order)
IDirect3DQuery9 *g_flush = nullptr;   // event query: has D3D submit its queued work without waiting
uint32_t g_width = 0, g_height = 0;
D3DFORMAT g_format = D3DFMT_UNKNOWN;
std::atomic<uint32_t> g_draws{0}, g_reads{0}, g_failures{0}, g_issues{0}, g_superseded{0};
std::atomic<uint64_t> g_issueUs{0}, g_collectUs{0};

void drop(Live &live) {
  if (live.system)
    live.system->Release();
  live.system = nullptr;
  live.pending = false;
  live.width = live.height = 0;
}
void release() {
  if (g_small)
    g_small->Release();
  if (g_flush)
    g_flush->Release();
  g_small = nullptr;
  g_flush = nullptr;
  g_width = g_height = 0;
  for (auto &[texture, live] : g_live)
    drop(live);
}
bool draw(IDirect3DDevice9 *dev);
void leave(IDirect3DDevice9 *dev, IDirect3DSurface9 *surface);
void present(IDirect3DDevice9 *dev);
} // namespace targetread
namespace modelview {
void present(IDirect3DDevice9 *dev);
void release();
void forget(const void *texture);
bool copyOut(IDirect3DDevice9 *dev, const RECT *rect, IDirect3DSurface9 *dst, const RECT *dstRect,
             D3DTEXTUREFILTERTYPE filter);
void noteClear(DWORD flags, D3DCOLOR color);
// OPENREMIX_PROXY_MODEL_VIEW_TRACE=1: the device's last operations (render
// target changes, clears, copies, draws by kind), written to the diagnostics
// log at each of the game's first readbacks.
bool tracing();
void trace(const char *fmt, ...);
void traceDump(const char *why);
} // namespace modelview

ULONG STDMETHODCALLTYPE textureRelease(IUnknown *self) {
  const ULONG refs = g_textureClasses.original<ReleaseFn>(self, kTexRelease)(self);
  if (refs == 0) {
    if (auto live = targetread::g_live.find(self); live != targetread::g_live.end()) {
      targetread::drop(live->second);
      targetread::g_live.erase(live);
    }
    targetread::g_unread.erase(self);
    g_targetTextures.erase(self);
    g_nativeTargets.erase(self);
    g_sceneSampled.erase(self);
    g_painted.erase(self);
    modelview::forget(self);
    if (g_renderTargetTexture == self)
      g_renderTargetTexture = nullptr;
  }
  if (refs == 0)
    remix::onTextureReleased(self);
  return refs;
}

HRESULT STDMETHODCALLTYPE textureLockRect(IDirect3DTexture9 *self, UINT level, D3DLOCKED_RECT *locked,
                                          const RECT *rect, DWORD flags) {
  const HRESULT hr = g_textureClasses.original<TextureLockRectFn>(self, kTexLockRect)(self, level, locked, rect, flags);
  if (SUCCEEDED(hr) && locked && !(flags & D3DLOCK_READONLY)) {
    std::lock_guard<std::mutex> lock(g_textureLocks);
    g_lockedTextures[levelKey(self, level)] = {static_cast<const uint8_t *>(locked->pBits), uint32_t(locked->Pitch),
                                               rect != nullptr, rect ? *rect : RECT{}};
  }
  return hr;
}

// Level 0 was written whole. Without the memory for it the texture goes
// without its replacement in the scene; the game goes on.
void textureUpload(IDirect3DTexture9 *texture, const D3DSURFACE_DESC &desc, const TextureLock &l) {
  try {
    remix::onTextureUpload(texture, desc.Width, desc.Height, desc.Format, l.bits, l.pitch, texture->GetLevelCount());
    if (desc.Pool == D3DPOOL_MANAGED)
      remix::onTextureReadable(texture);
  } catch (const std::bad_alloc &) {
    static std::atomic<uint32_t> failures{0};
    if (const uint32_t n = ++failures; (n & (n - 1)) == 0)
      diag::stage("out of memory for a texture's upload (%ux%u; %u so far)", desc.Width, desc.Height, n);
  }
}

HRESULT STDMETHODCALLTYPE textureUnlockRect(IDirect3DTexture9 *self, UINT level) {
  TextureLock l;
  {
    std::lock_guard<std::mutex> lock(g_textureLocks);
    auto it = g_lockedTextures.find(levelKey(self, level));
    if (it != g_lockedTextures.end()) {
      l = it->second;
      g_lockedTextures.erase(it);
    }
  }
  if (level != 0) {
    // The levels above 0, whole: the runtime gets the chain the game wrote.
    D3DSURFACE_DESC desc, top;
    if (l.bits && SUCCEEDED(self->GetLevelDesc(level, &desc)) && SUCCEEDED(self->GetLevelDesc(0, &top)) &&
        (!l.hasRect || (l.rect.left == 0 && l.rect.top == 0 && UINT(l.rect.right) >= desc.Width &&
                        UINT(l.rect.bottom) >= desc.Height)))
      remix::onTextureLevel(self, level, top.Width, top.Height, desc.Width, desc.Height, desc.Format, l.bits, l.pitch,
                            self->GetLevelCount());
  } else {
    D3DSURFACE_DESC desc;
    if (l.bits && SUCCEEDED(self->GetLevelDesc(0, &desc))) {
      // The shader API locks whole levels with an explicit rect; partial
      // updates (e.g. lightmap pages) are not forwarded yet.
      const bool whole = !l.hasRect || (l.rect.left == 0 && l.rect.top == 0 && UINT(l.rect.right) >= desc.Width &&
                                        UINT(l.rect.bottom) >= desc.Height);
      if (whole)
        textureUpload(self, desc, l);
      else {
        ++g_stats.partialTextureLocks;
        remix::onTexturePartialUpload(self, desc.Width, desc.Height, desc.Format, l.rect, l.bits, l.pitch);
      }
    }
  }
  return g_textureClasses.original<TextureUnlockRectFn>(self, kTexUnlockRect)(self, level);
}

// Uploads through level surfaces (GetSurfaceLevel + IDirect3DSurface9::LockRect,
// as D3DX does): forward level 0 of the containing texture.
using SurfaceLockRectFn = HRESULT(STDMETHODCALLTYPE *)(IDirect3DSurface9 *, D3DLOCKED_RECT *, const RECT *, DWORD);
using SurfaceUnlockRectFn = HRESULT(STDMETHODCALLTYPE *)(IDirect3DSurface9 *);
// Texture level surfaces: LockRect, UnlockRect.
enum : unsigned { kSurfLockRect, kSurfUnlockRect };
ClassHooks<2> g_surfaceClasses({kSurfaceLockRect, kSurfaceUnlockRect});

ULONG STDMETHODCALLTYPE textureRelease(IUnknown *self);
HRESULT STDMETHODCALLTYPE textureLockRect(IDirect3DTexture9 *self, UINT level, D3DLOCKED_RECT *locked,
                                          const RECT *rect, DWORD flags);
HRESULT STDMETHODCALLTYPE textureUnlockRect(IDirect3DTexture9 *self, UINT level);
HRESULT STDMETHODCALLTYPE textureGetSurfaceLevel(IDirect3DTexture9 *self, UINT level, IDirect3DSurface9 **out);
HRESULT STDMETHODCALLTYPE surfaceLockRect(IDirect3DSurface9 *self, D3DLOCKED_RECT *locked, const RECT *rect,
                                          DWORD flags);
HRESULT STDMETHODCALLTYPE surfaceUnlockRect(IDirect3DSurface9 *self);

// Entropy : Zero 2 (D3D9Ex): textures and surfaces the proxy did not see
// created (other pools' classes) are hooked when they are met.
bool isVirtualTexture(const void *p);
bool isVirtualSurface(const void *p);
void hookTexture(IDirect3DTexture9 *texture) {
  if (isVirtualTexture(texture))
    return;
  g_textureClasses.see(texture, {reinterpret_cast<void *>(&textureRelease), reinterpret_cast<void *>(&textureGetSurfaceLevel),
                                 reinterpret_cast<void *>(&textureLockRect), reinterpret_cast<void *>(&textureUnlockRect)});
}
void hookSurface(IDirect3DSurface9 *surface) {
  if (isVirtualSurface(surface))
    return;
  g_surfaceClasses.see(surface, {reinterpret_cast<void *>(&surfaceLockRect), reinterpret_cast<void *>(&surfaceUnlockRect)});
}

// Returns the 2D texture whose level 0 is `surface` (not AddRef'd), or nullptr.
IDirect3DTexture9 *levelZeroTexture(IDirect3DSurface9 *surface) {
  IDirect3DTexture9 *texture = nullptr;
  if (FAILED(surface->GetContainer(IID_IDirect3DTexture9, reinterpret_cast<void **>(&texture))) || !texture)
    return nullptr;
  texture->Release(); // the texture outlives its surfaces' use here
  if (kEz2)
    hookTexture(texture);
  D3DSURFACE_DESC level0, mine;
  if (FAILED(texture->GetLevelDesc(0, &level0)) || FAILED(surface->GetDesc(&mine)) || level0.Width != mine.Width ||
      level0.Height != mine.Height)
    return nullptr;
  return texture;
}

IDirect3DTexture9 *containerTexture(IDirect3DSurface9 *surface, UINT *outLevel = nullptr) {
  if (!surface)
    return nullptr;
  IDirect3DTexture9 *texture = nullptr;
  if (FAILED(surface->GetContainer(IID_IDirect3DTexture9, reinterpret_cast<void **>(&texture))) || !texture)
    return nullptr;
  texture->Release();
  hookTexture(texture);
  if (outLevel) {
    *outLevel = 0;
    D3DSURFACE_DESC mine;
    if (SUCCEEDED(surface->GetDesc(&mine))) {
      const UINT count = texture->GetLevelCount();
      for (UINT l = 0; l < count; ++l) {
        D3DSURFACE_DESC desc;
        if (SUCCEEDED(texture->GetLevelDesc(l, &desc)) &&
            desc.Width == mine.Width && desc.Height == mine.Height && desc.Format == mine.Format) {
          *outLevel = l;
          break;
        }
      }
    }
  }
  return texture;
}

HRESULT STDMETHODCALLTYPE surfaceLockRect(IDirect3DSurface9 *self, D3DLOCKED_RECT *locked, const RECT *rect,
                                          DWORD flags) {
  const HRESULT hr = g_surfaceClasses.original<SurfaceLockRectFn>(self, kSurfLockRect)(self, locked, rect, flags);
  if (SUCCEEDED(hr) && locked && !(flags & D3DLOCK_READONLY)) {
    std::lock_guard<std::mutex> lock(g_textureLocks);
    g_lockedTextures[self] = {static_cast<const uint8_t *>(locked->pBits), uint32_t(locked->Pitch), rect != nullptr,
                              rect ? *rect : RECT{}};
  }
  return hr;
}

HRESULT STDMETHODCALLTYPE surfaceUnlockRect(IDirect3DSurface9 *self) {
  TextureLock l;
  {
    std::lock_guard<std::mutex> lock(g_textureLocks);
    auto it = g_lockedTextures.find(self);
    if (it != g_lockedTextures.end()) {
      l = it->second;
      g_lockedTextures.erase(it);
    }
  }
  D3DSURFACE_DESC desc;
  if (l.bits && SUCCEEDED(self->GetDesc(&desc))) {
    const bool whole = !l.hasRect || (l.rect.left == 0 && l.rect.top == 0 && UINT(l.rect.right) >= desc.Width &&
                                      UINT(l.rect.bottom) >= desc.Height);
    if (IDirect3DTexture9 *texture = levelZeroTexture(self)) {
      if (whole)
        textureUpload(texture, desc, l);
      else {
        ++g_stats.partialTextureLocks;
        remix::onTexturePartialUpload(texture, desc.Width, desc.Height, desc.Format, l.rect, l.bits, l.pitch);
      }
    } else if (whole) {
      // A level above 0 of a mipmapped texture: the runtime gets the chain
      // the game wrote (remix::onTextureLevel).
      IDirect3DTexture9 *container = nullptr;
      if (SUCCEEDED(self->GetContainer(IID_IDirect3DTexture9, reinterpret_cast<void **>(&container))) && container) {
        container->Release(); // the texture outlives its surfaces' use here
        D3DSURFACE_DESC top;
        const UINT levels = container->GetLevelCount();
        if (SUCCEEDED(container->GetLevelDesc(0, &top)))
          for (UINT level = 1; level < levels; ++level)
            if (std::max(1u, top.Width >> level) == desc.Width && std::max(1u, top.Height >> level) == desc.Height) {
              remix::onTextureLevel(container, level, top.Width, top.Height, desc.Width, desc.Height, desc.Format,
                                    l.bits, l.pitch, levels);
              break;
            }
      }
    }
  }
  return g_surfaceClasses.original<SurfaceUnlockRectFn>(self, kSurfUnlockRect)(self);
}

HRESULT STDMETHODCALLTYPE textureGetSurfaceLevel(IDirect3DTexture9 *self, UINT level, IDirect3DSurface9 **out) {
  const HRESULT hr = g_textureClasses.original<GetSurfaceLevelFn>(self, kTexGetSurfaceLevel)(self, level, out);
  if (SUCCEEDED(hr) && out && *out)
    g_surfaceClasses.see(*out, {reinterpret_cast<void *>(&surfaceLockRect), reinterpret_cast<void *>(&surfaceUnlockRect)});
  return hr;
}

// --- Device state ----------------------------------------------------------
struct StreamState {
  IDirect3DVertexBuffer9 *buffer = nullptr;
  UINT offset = 0, stride = 0;
};
StreamState g_streams[4];
IDirect3DIndexBuffer9 *g_indices = nullptr;
IDirect3DVertexDeclaration9 *g_decl = nullptr;
std::unordered_map<IDirect3DVertexDeclaration9 *, std::vector<D3DVERTEXELEMENT9>> g_declElements;
float g_vsConstants[256 * 4] = {};
// Pixel shader registers c0..c223: the factors particle shaders apply per
// pixel (soft-particle depth scale), and every constant of a screen-space
// pass replayed by the runtime (host passes).
float g_psConstants[224 * 4] = {};
int32_t g_psConstantsI[16 * 4] = {}, g_vsConstantsI[16 * 4] = {};
uint32_t g_psBools = 0, g_vsBools = 0;
IDirect3DSurface9 *g_backBuffer = nullptr;
IDirect3DSurface9 *g_renderTarget0 = nullptr;
#ifdef PROXY_GAME_SFM
ULONGLONG g_sfmHostPresent = 0; // the last Present the runtime had a frame for
uint32_t g_sfmSceneDraws = 0; // scene draws (into a scene target) since the last Present
// Render target 0 when it is neither the back buffer nor a tracked texture
// (a CreateRenderTarget surface: multisampled scene targets).
D3DSURFACE_DESC g_sfmSurface = {};
bool g_sfmSurfaceBound = false;
// Perspective draws by target, for the diagnostics log.
struct SfmTargetUse {
  uint32_t width, height, format, samples;
  bool texture, taken;
  uint32_t draws;
};
std::unordered_map<const void *, SfmTargetUse> g_sfmTargets;
#endif
IDirect3DBaseTexture9 *g_texture0 = nullptr;
IDirect3DBaseTexture9 *g_texture1 = nullptr;
IDirect3DBaseTexture9 *g_textures[16] = {}; // every pixel sampler's texture
uint32_t g_textureTargets = 0;              // bit n: g_textures[n] is a render-target texture
uint32_t g_virtualStageMask = 0;            // bit n: g_textures[n] is a VirtualManagedTexture*
DWORD g_samplerStates[16][16] = {};         // [sampler][D3DSAMPLERSTATETYPE]
D3DVIEWPORT9 g_viewport = {};

#if defined(PROXY_GAME_SDK2013SP_X32)
// HL2VR: whether a draw into a target of this size with this viewport draws the
// left eye. Its DXVK stand-in (dxvk_d3d9.dll, loaded with the mod's client)
// reports the eyes' target; looked for now and then until it is there.
// The eyes' target (both eyes side by side), once HL2VR's client has made it.
bool hl2vrEyeTarget(int &w, int &h) {
  using EyeTargetFn = BOOL (*)(int *, int *);
  static EyeTargetFn eyeTarget = nullptr;
  static uint32_t lookups = 0;
  if (!eyeTarget) {
    if ((lookups++ & 1023) != 0)
      return false;
    const HMODULE stub = GetModuleHandleA("dxvk_d3d9.dll");
    eyeTarget = stub ? reinterpret_cast<EyeTargetFn>(GetProcAddress(stub, "SourcePT_HL2VREyeTarget")) : nullptr;
    if (!eyeTarget)
      return false;
  }
  return eyeTarget(&w, &h) != FALSE;
}

// HL2VR: whether a render-target texture is its UI's (the menus and HUD it
// shows in the headset as an overlay): one texel wider than the window (as
// HL2VR makes it), not the eyes'. Its in-world panels have their own sizes.
bool hl2vrUiTarget(const void *texture) {
  int eyesW = 0, eyesH = 0;
  if (!texture || !hl2vrEyeTarget(eyesW, eyesH))
    return false;
  const auto it = g_targetTextures.find(texture);
  uint32_t w = 0, h = 0;
  if (it == g_targetTextures.end() || !backBufferSize(w, h))
    return false;
  // (The window's own size is the engine's full-frame copies of the scene.)
  const bool ui = it->second.height == h && it->second.width == w + 1 &&
                  !(it->second.width == uint32_t(eyesW) && it->second.height == uint32_t(eyesH));
  static const void *said = nullptr;
  if (ui && said != texture) {
    said = texture;
    diag::stage("HL2VR: the UI target is %p (%ux%u)", texture, it->second.width, it->second.height);
  }
  return ui;
}

bool hl2vrLeftEye(uint32_t width, uint32_t height, const D3DVIEWPORT9 &viewport) {
  int w = 0, h = 0;
  const bool known = hl2vrEyeTarget(w, h);
  const bool left = known && uint32_t(w) == width && uint32_t(h) == height && viewport.X < uint32_t(w) / 2;
  // Said once for each kind of draw into a large target (its size, viewport
  // origin and size): what the eyes' passes look like.
  static std::vector<uint64_t> said;
  const uint64_t kind = (uint64_t(width) << 48) ^ (uint64_t(height) << 32) ^ (uint64_t(viewport.X) << 16) ^
                        uint64_t(viewport.Width) ^ (uint64_t(viewport.Y) << 40);
  if (width >= 1024 && said.size() < 24 && std::find(said.begin(), said.end(), kind) == said.end()) {
    said.push_back(kind);
    diag::stage("HL2VR: eyes' target %s %dx%d; draw into %ux%u, viewport %lu,%lu %lux%lu -> %s", known ? "is" : "not yet",
                w, h, width, height, viewport.X, viewport.Y, viewport.Width, viewport.Height, left ? "left eye" : "no");
  }
  return left;
}
#endif
RECT g_scissor = {};
DWORD g_renderStates[256] = {};
// Fixed-function state (game::kFixedFunction; its hooks are installed only
// there): transforms, texture stage states, the layout SetFVF set, the
// material and lights. Render thread.
namespace ff {
float g_worlds[256][16];       // D3DTS_WORLDMATRIX(n)
float g_view[16], g_projection[16];
float g_textures[8][16];       // D3DTS_TEXTURE0..7
DWORD g_stages[8][33] = {};    // [stage][D3DTEXTURESTAGESTATETYPE]
uint32_t g_worldsSet = 1;      // highest WORLDMATRIX index set, + 1
uint32_t g_worldDraw[256] = {}; // the fixed-function draw count when WORLDMATRIX(n) was last set (probe)
uint32_t g_ffDraws = 0;        // fixed-function draws captured
DWORD g_fvf = 0;
bool g_fvfLayout = false;      // SetFVF came after the last SetVertexDeclaration
D3DMATERIAL9 g_material = {};
D3DLIGHT9 g_lights[32] = {};
uint32_t g_lightsEnabled = 0;
remix::FixedFunction g_state;  // points at the above
// SetFVF's layouts as vertex declarations (D3DFVF_* to D3DVERTEXELEMENT9),
// made once per FVF; their address stands for the declaration.
std::unordered_map<DWORD, std::vector<D3DVERTEXELEMENT9>> g_fvfElements;

void setIdentity(float *m) {
  std::fill_n(m, 16, 0.0f);
  m[0] = m[5] = m[10] = m[15] = 1;
}

// Row-major 4x4: out = a * b.
void multiply(const float *a, const float *b, float *out) {
  for (int r = 0; r < 4; ++r)
    for (int c = 0; c < 4; ++c) {
      float v = 0;
      for (int k = 0; k < 4; ++k)
        v += a[r * 4 + k] * b[k * 4 + c];
      out[r * 4 + c] = v;
    }
}

// D3D's defaults (a new or reset device).
void reset() {
  for (auto &m : g_worlds)
    setIdentity(m);
  for (auto &m : g_textures)
    setIdentity(m);
  setIdentity(g_view);
  setIdentity(g_projection);
  g_worldsSet = 1;
  for (DWORD s = 0; s < 8; ++s) {
    DWORD *t = g_stages[s];
    std::fill_n(t, 33, 0u);
    t[D3DTSS_COLOROP] = s == 0 ? D3DTOP_MODULATE : D3DTOP_DISABLE;
    t[D3DTSS_COLORARG1] = D3DTA_TEXTURE;
    t[D3DTSS_COLORARG2] = D3DTA_CURRENT;
    t[D3DTSS_ALPHAOP] = s == 0 ? D3DTOP_SELECTARG1 : D3DTOP_DISABLE;
    t[D3DTSS_ALPHAARG1] = D3DTA_TEXTURE;
    t[D3DTSS_ALPHAARG2] = D3DTA_CURRENT;
    t[D3DTSS_TEXCOORDINDEX] = s;
    t[D3DTSS_TEXTURETRANSFORMFLAGS] = D3DTTFF_DISABLE;
  }
  g_fvf = 0;
  g_fvfLayout = false;
  g_lightsEnabled = 0;
  // Render states whose default is not 0 that the conversion reads.
  g_renderStates[D3DRS_LIGHTING] = TRUE;
  g_renderStates[D3DRS_TEXTUREFACTOR] = 0xffffffff;
  g_renderStates[D3DRS_COLORVERTEX] = TRUE;
  g_renderStates[D3DRS_DIFFUSEMATERIALSOURCE] = D3DMCS_COLOR1;
  g_renderStates[D3DRS_SPECULARMATERIALSOURCE] = D3DMCS_COLOR2;
  g_renderStates[D3DRS_FOGVERTEXMODE] = D3DFOG_NONE;
}

// The vertex declaration D3D makes of an FVF.
const std::vector<D3DVERTEXELEMENT9> &fvfElements(DWORD fvf) {
  auto it = g_fvfElements.find(fvf);
  if (it != g_fvfElements.end())
    return it->second;
  std::vector<D3DVERTEXELEMENT9> e;
  WORD offset = 0;
  auto add = [&](BYTE type, BYTE usage, BYTE index, WORD bytes) {
    e.push_back({0, offset, type, D3DDECLMETHOD_DEFAULT, usage, index});
    offset = WORD(offset + bytes);
  };
  const DWORD position = fvf & D3DFVF_POSITION_MASK;
  if (position == D3DFVF_XYZRHW)
    add(D3DDECLTYPE_FLOAT4, D3DDECLUSAGE_POSITIONT, 0, 16);
  else if (position == D3DFVF_XYZW)
    add(D3DDECLTYPE_FLOAT4, D3DDECLUSAGE_POSITION, 0, 16);
  else if (position)
    add(D3DDECLTYPE_FLOAT3, D3DDECLUSAGE_POSITION, 0, 12);
  // XYZB1..B5: betas after the position, the last of them the blend indices
  // with D3DFVF_LASTBETA_UBYTE4 / _D3DCOLOR.
  if (position >= D3DFVF_XYZB1 && position <= D3DFVF_XYZB5) {
    int betas = int((position - D3DFVF_XYZB1) / 2) + 1;
    const bool indices = (fvf & (D3DFVF_LASTBETA_UBYTE4 | D3DFVF_LASTBETA_D3DCOLOR)) != 0;
    const int weights = betas - (indices ? 1 : 0);
    if (weights > 0)
      add(BYTE(D3DDECLTYPE_FLOAT1 + std::min(weights, 4) - 1), D3DDECLUSAGE_BLENDWEIGHT, 0, WORD(weights * 4));
    if (indices)
      add((fvf & D3DFVF_LASTBETA_D3DCOLOR) ? D3DDECLTYPE_D3DCOLOR : D3DDECLTYPE_UBYTE4, D3DDECLUSAGE_BLENDINDICES, 0, 4);
  }
  if (fvf & D3DFVF_NORMAL)
    add(D3DDECLTYPE_FLOAT3, D3DDECLUSAGE_NORMAL, 0, 12);
  if (fvf & D3DFVF_PSIZE)
    add(D3DDECLTYPE_FLOAT1, D3DDECLUSAGE_PSIZE, 0, 4);
  if (fvf & D3DFVF_DIFFUSE)
    add(D3DDECLTYPE_D3DCOLOR, D3DDECLUSAGE_COLOR, 0, 4);
  if (fvf & D3DFVF_SPECULAR)
    add(D3DDECLTYPE_D3DCOLOR, D3DDECLUSAGE_COLOR, 1, 4);
  const DWORD texcoords = std::min<DWORD>((fvf & D3DFVF_TEXCOUNT_MASK) >> D3DFVF_TEXCOUNT_SHIFT, 8);
  for (DWORD i = 0; i < texcoords; ++i) {
    // D3DFVF_TEXCOORDSIZEn: 0 two floats, 1 three, 2 four, 3 one.
    static const BYTE sizes[4] = {2, 3, 4, 1};
    const BYTE n = sizes[(fvf >> (16 + i * 2)) & 3];
    add(BYTE(D3DDECLTYPE_FLOAT1 + n - 1), D3DDECLUSAGE_TEXCOORD, BYTE(i), WORD(n * 4));
  }
  e.push_back(D3DVERTEXELEMENT9{0xff, 0, D3DDECLTYPE_UNUSED, 0, 0, 0}); // D3DDECL_END
  return g_fvfElements.emplace(fvf, std::move(e)).first->second;
}
} // namespace ff
// Vertex shaders decoded at creation (vsprog): the draws whose shader builds
// the geometry (particles) are run through it on the CPU. A shader object's
// address is reused after its release, by a shader created anew.
std::mutex g_vertexProgramLock;
std::unordered_map<IDirect3DVertexShader9 *, std::shared_ptr<const vsprog::Program>> g_vertexPrograms;
// Every shader's D3D9 bytecode, by its object (vertex and pixel; guarded by
// g_vertexProgramLock): screen-space passes are replayed on the runtime with
// the game's own shaders (dxso), and OPENREMIX_PROXY_DUMP_SHADERS=1 writes
// each to shaderapi_proxy_shaders\{vs,ps}_<hash>.bin at creation.
std::unordered_map<const void *, std::shared_ptr<const std::vector<uint32_t>>> g_shaderCode;
IDirect3DPixelShader9 *g_pixelShader = nullptr; // render thread
// This DLL's directory (the game's bin\\win64), for the dump.
const std::wstring &moduleDir() {
  static const std::wstring dir = [] {
    wchar_t path[MAX_PATH] = {};
    HMODULE self = nullptr;
    GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                       reinterpret_cast<LPCWSTR>(&moduleDir), &self);
    GetModuleFileNameW(self, path, MAX_PATH);
    std::wstring d = path;
    d.resize(d.find_last_of(L"\\/"));
    return d;
  }();
  return dir;
}
void keepShaderCode(const void *shader, std::shared_ptr<const std::vector<uint32_t>> code,
                    const char *kind) {
  if (!code) {
    std::lock_guard<std::mutex> lock(g_vertexProgramLock);
    g_shaderCode.erase(shader);
    return;
  }
  const size_t words = code->size();
  static const bool dump = [] {
    char v[8] = {};
    return GetEnvironmentVariableA("OPENREMIX_PROXY_DUMP_SHADERS", v, sizeof(v)) && v[0] == '1';
  }();
  if (dump) {
    const std::wstring dir = moduleDir() + L"\\shaderapi_proxy_shaders";
    CreateDirectoryW(dir.c_str(), nullptr);
    wchar_t name[64];
    swprintf(name, 64, L"\\%hs_%016llx.bin", kind, (unsigned long long)proxy::dxvk::textureHash(reinterpret_cast<const uint8_t *>(code->data()), words * 4));
    if (FILE *f = _wfopen((dir + name).c_str(), L"wb")) {
      fwrite(code->data(), 4, words, f);
      fclose(f);
    }
  }
  std::lock_guard<std::mutex> lock(g_vertexProgramLock);
  g_shaderCode[shader] = std::move(code);
}
IDirect3DVertexShader9 *g_vertexShader = nullptr;
std::shared_ptr<const vsprog::Program> g_vertexProgram; // of g_vertexShader (nullptr: unknown)
std::atomic<uint32_t> g_vertexProgramsCreated{0};       // changes g_vertexProgram may have missed
uint32_t g_vertexProgramSeen = 0;

using CreateFn = IDirect3D9 *(WINAPI *)(UINT);
using CreateDeviceFn = HRESULT(STDMETHODCALLTYPE *)(IDirect3D9 *, UINT, D3DDEVTYPE, HWND, DWORD,
                                                    D3DPRESENT_PARAMETERS *, IDirect3DDevice9 **);
using CreateExFn = HRESULT(WINAPI *)(UINT, IDirect3D9Ex **);
using CreateDeviceExFn = HRESULT(STDMETHODCALLTYPE *)(IDirect3D9Ex *, UINT, D3DDEVTYPE, HWND, DWORD,
                                                      D3DPRESENT_PARAMETERS *, D3DDISPLAYMODEEX *,
                                                      IDirect3DDevice9Ex **);
using GetProcAddressFn = FARPROC(WINAPI *)(HMODULE, LPCSTR);
using ResetFn = HRESULT(STDMETHODCALLTYPE *)(IDirect3DDevice9 *, D3DPRESENT_PARAMETERS *);
using PresentFn = HRESULT(STDMETHODCALLTYPE *)(IDirect3DDevice9 *, const RECT *, const RECT *, HWND,
                                               const RGNDATA *);
using CreateTextureFn = HRESULT(STDMETHODCALLTYPE *)(IDirect3DDevice9 *, UINT, UINT, UINT, DWORD, D3DFORMAT, D3DPOOL,
                                                     IDirect3DTexture9 **, HANDLE *);
using UpdateSurfaceFn = HRESULT(STDMETHODCALLTYPE *)(IDirect3DDevice9 *, IDirect3DSurface9 *, const RECT *,
                                                     IDirect3DSurface9 *, const POINT *);
using UpdateTextureFn = HRESULT(STDMETHODCALLTYPE *)(IDirect3DDevice9 *, IDirect3DBaseTexture9 *,
                                                     IDirect3DBaseTexture9 *);
using CreateVertexBufferFn = HRESULT(STDMETHODCALLTYPE *)(IDirect3DDevice9 *, UINT, DWORD, DWORD, D3DPOOL,
                                                          IDirect3DVertexBuffer9 **, HANDLE *);
using CreateIndexBufferFn = HRESULT(STDMETHODCALLTYPE *)(IDirect3DDevice9 *, UINT, DWORD, D3DFORMAT, D3DPOOL,
                                                         IDirect3DIndexBuffer9 **, HANDLE *);
using SetRenderTargetFn = HRESULT(STDMETHODCALLTYPE *)(IDirect3DDevice9 *, DWORD, IDirect3DSurface9 *);
using SetRenderStateFn = HRESULT(STDMETHODCALLTYPE *)(IDirect3DDevice9 *, D3DRENDERSTATETYPE, DWORD);
using GetTextureFn = HRESULT(STDMETHODCALLTYPE *)(IDirect3DDevice9 *, DWORD, IDirect3DBaseTexture9 **);
using SetTextureFn = HRESULT(STDMETHODCALLTYPE *)(IDirect3DDevice9 *, DWORD, IDirect3DBaseTexture9 *);
using DrawPrimitiveFn = HRESULT(STDMETHODCALLTYPE *)(IDirect3DDevice9 *, D3DPRIMITIVETYPE, UINT, UINT);
using DrawIndexedPrimitiveFn = HRESULT(STDMETHODCALLTYPE *)(IDirect3DDevice9 *, D3DPRIMITIVETYPE, INT, UINT, UINT,
                                                            UINT, UINT);
using DrawPrimitiveUPFn = HRESULT(STDMETHODCALLTYPE *)(IDirect3DDevice9 *, D3DPRIMITIVETYPE, UINT, const void *,
                                                       UINT);
using DrawIndexedPrimitiveUPFn = HRESULT(STDMETHODCALLTYPE *)(IDirect3DDevice9 *, D3DPRIMITIVETYPE, UINT, UINT, UINT,
                                                              const void *, D3DFORMAT, const void *, UINT);
using SetVertexDeclarationFn = HRESULT(STDMETHODCALLTYPE *)(IDirect3DDevice9 *, IDirect3DVertexDeclaration9 *);
using CreateVertexShaderFn = HRESULT(STDMETHODCALLTYPE *)(IDirect3DDevice9 *, const DWORD *, IDirect3DVertexShader9 **);
using SetVertexShaderFn = HRESULT(STDMETHODCALLTYPE *)(IDirect3DDevice9 *, IDirect3DVertexShader9 *);
using SetVertexShaderConstantFFn = HRESULT(STDMETHODCALLTYPE *)(IDirect3DDevice9 *, UINT, const float *, UINT);
using SetPixelShaderConstantFFn = HRESULT(STDMETHODCALLTYPE *)(IDirect3DDevice9 *, UINT, const float *, UINT);
using CreatePixelShaderFn = HRESULT(STDMETHODCALLTYPE *)(IDirect3DDevice9 *, const DWORD *, IDirect3DPixelShader9 **);
using SetPixelShaderFn = HRESULT(STDMETHODCALLTYPE *)(IDirect3DDevice9 *, IDirect3DPixelShader9 *);
using SetStreamSourceFn = HRESULT(STDMETHODCALLTYPE *)(IDirect3DDevice9 *, UINT, IDirect3DVertexBuffer9 *, UINT,
                                                       UINT);
using SetIndicesFn = HRESULT(STDMETHODCALLTYPE *)(IDirect3DDevice9 *, IDirect3DIndexBuffer9 *);
using CreateQueryFn = HRESULT(STDMETHODCALLTYPE *)(IDirect3DDevice9 *, D3DQUERYTYPE, IDirect3DQuery9 **);
using QueryIssueFn = HRESULT(STDMETHODCALLTYPE *)(IDirect3DQuery9 *, DWORD);
using QueryGetDataFn = HRESULT(STDMETHODCALLTYPE *)(IDirect3DQuery9 *, void *, DWORD, DWORD);

CreateFn g_create = nullptr;
CreateDeviceFn g_createDevice = nullptr;
CreateExFn g_createEx = nullptr;
CreateDeviceExFn g_createDeviceEx = nullptr;
GetProcAddressFn g_getProcAddress = nullptr;
ResetFn g_reset = nullptr;
PresentFn g_present = nullptr;
CreateTextureFn g_createTexture = nullptr;
UpdateTextureFn g_updateTexture = nullptr;
UpdateSurfaceFn g_updateSurface = nullptr;
CreateVertexBufferFn g_createVertexBuffer = nullptr;
CreateIndexBufferFn g_createIndexBuffer = nullptr;
SetRenderTargetFn g_setRenderTarget = nullptr;
GetTextureFn g_getTexture = nullptr;
SetTextureFn g_setTexture = nullptr;
SetRenderStateFn g_setRenderState = nullptr;
DrawPrimitiveFn g_drawPrimitive = nullptr;
DrawIndexedPrimitiveFn g_drawIndexedPrimitive = nullptr;
DrawPrimitiveUPFn g_drawPrimitiveUP = nullptr;
DrawIndexedPrimitiveUPFn g_drawIndexedPrimitiveUP = nullptr;
SetVertexDeclarationFn g_setVertexDeclaration = nullptr;
CreateVertexShaderFn g_createVertexShader = nullptr;
SetVertexShaderFn g_setVertexShader = nullptr;
SetVertexShaderConstantFFn g_setVertexShaderConstantF = nullptr;
SetPixelShaderConstantFFn g_setPixelShaderConstantF = nullptr;
CreatePixelShaderFn g_createPixelShader = nullptr;
SetPixelShaderFn g_setPixelShader = nullptr;
SetStreamSourceFn g_setStreamSource = nullptr;
SetIndicesFn g_setIndices = nullptr;
CreateQueryFn g_createQuery = nullptr;
using ClearFn = HRESULT(STDMETHODCALLTYPE *)(IDirect3DDevice9 *, DWORD, const D3DRECT *, DWORD, D3DCOLOR, float, DWORD);
ClearFn g_clear = nullptr;
using StretchRectFn = HRESULT(STDMETHODCALLTYPE *)(IDirect3DDevice9 *, IDirect3DSurface9 *, const RECT *,
                                                   IDirect3DSurface9 *, const RECT *, D3DTEXTUREFILTERTYPE);
using SetViewportFn = HRESULT(STDMETHODCALLTYPE *)(IDirect3DDevice9 *, const D3DVIEWPORT9 *);
using SetScissorRectFn = HRESULT(STDMETHODCALLTYPE *)(IDirect3DDevice9 *, const RECT *);
using SetSamplerStateFn = HRESULT(STDMETHODCALLTYPE *)(IDirect3DDevice9 *, DWORD, D3DSAMPLERSTATETYPE, DWORD);
using SetShaderConstantIFn = HRESULT(STDMETHODCALLTYPE *)(IDirect3DDevice9 *, UINT, const int *, UINT);
using SetShaderConstantBFn = HRESULT(STDMETHODCALLTYPE *)(IDirect3DDevice9 *, UINT, const BOOL *, UINT);
StretchRectFn g_stretchRect = nullptr;
using GetRenderTargetDataFn = HRESULT(STDMETHODCALLTYPE *)(IDirect3DDevice9 *, IDirect3DSurface9 *, IDirect3DSurface9 *);
GetRenderTargetDataFn g_getRenderTargetData = nullptr;
SetViewportFn g_setViewport = nullptr;
SetScissorRectFn g_setScissorRect = nullptr;
SetSamplerStateFn g_setSamplerState = nullptr;
SetShaderConstantIFn g_setVertexShaderConstantI = nullptr, g_setPixelShaderConstantI = nullptr;
SetShaderConstantBFn g_setVertexShaderConstantB = nullptr, g_setPixelShaderConstantB = nullptr;
// Occlusion queries: Issue, GetData.
enum : unsigned { kQIssue, kQGetData };
ClassHooks<2> g_queryClasses({kQueryIssue, kQueryGetData});
QueryProfile g_queryProfile;

bool queryProfiling() {
  static const bool enabled = [] {
    const char *value = std::getenv("OPENREMIX_PROXY_QUERY_PROFILE");
    return value && *value && std::strcmp(value, "0") != 0;
  }();
  return enabled;
}

QueryProfile::Kind queryKind(D3DQUERYTYPE type) {
  return type == D3DQUERYTYPE_EVENT ? QueryProfile::Event :
         type == D3DQUERYTYPE_OCCLUSION ? QueryProfile::Occlusion : QueryProfile::Other;
}
// Occlusion queries between Issue(BEGIN) and Issue(END).
std::unordered_set<IDirect3DQuery9 *> g_openOcclusion;
// Render targets the game issued occlusion queries on, by the frame it last
// did: only their depth-writing draws are rasterized (see
// drawIndexedPrimitive). Shadow, reflection and monitor views, and frames
// without queries, then cost D3D9 nothing.
std::unordered_map<IDirect3DSurface9 *, uint64_t> g_queryTargets;
uint64_t g_d3dFrame = 0;
constexpr uint64_t kQueryTargetFrames = 60;

// Occluders: with the BSP world loaded, the map's opaque faces and static
// props (bsp::occluders) are rasterized into the depth buffer once per frame
// and render target, before its first occlusion query, in a few
// fixed-function draws; the engine's own depth-writing world draws are then
// skipped. Models and brush entities still draw their depth (see
// drawIndexedPrimitive), so they occlude queries too.
// OPENREMIX_PROXY_D3D_OCCLUDERS=0 keeps all of the engine's depth draws.
struct OccluderBuffers {
  IDirect3DDevice9 *device = nullptr;
  IDirect3DVertexBuffer9 *vb = nullptr;
  IDirect3DIndexBuffer9 *ib = nullptr;
  uint32_t vertices = 0, triangles = 0;
  uint64_t version = 0;
  bool failed = false;
} g_occluders;
std::unordered_map<IDirect3DSurface9 *, uint64_t> g_occludersDrawn; // by target: frame

bool occludersEnabled() {
  static const bool enabled = [] {
    char v[8] = {};
    const bool occluders = !(GetEnvironmentVariableA("OPENREMIX_PROXY_D3D_OCCLUDERS", v, sizeof(v)) && v[0] == '0');
    return occluders && !(GetEnvironmentVariableA("OPENREMIX_PROXY_D3D_DEPTH", v, sizeof(v)) && v[0] == '0');
  }();
  return enabled;
}

namespace skycap {
void finish(IDirect3DDevice9 *dev);
void release();
} // namespace skycap

void refreshBackBuffer(IDirect3DDevice9 *dev) {
  IDirect3DSurface9 *bb = nullptr;
  if (SUCCEEDED(dev->GetBackBuffer(0, 0, D3DBACKBUFFER_TYPE_MONO, &bb)) && bb) {
    g_backBuffer = bb; // identity only; the device keeps it alive
    bb->Release();
  }
  g_renderTarget0 = g_backBuffer;
}

HRESULT STDMETHODCALLTYPE present(IDirect3DDevice9 *dev, const RECT *src, const RECT *dst, HWND wnd,
                                  const RGNDATA *dirty) {
  ++g_stats.frames;
#ifdef PROXY_GAME_SFM
  // Source Filmmaker presents the back buffer into its Qt widgets (the
  // viewports), not into the device's window: which ones, and what part of
  // the back buffer, is reported once per distinct destination.
  {
    struct Seen {
      HWND window;
      RECT source, destination;
    };
    static Seen seen[32];
    static uint32_t presents[32], withScene[32], total = 0;
    static unsigned count = 0;
    const RECT none = {-1, -1, -1, -1};
    const Seen now = {wnd, src ? *src : none, dst ? *dst : none};
    bool known = false;
    for (unsigned i = 0; i < count; ++i)
      if (std::memcmp(&seen[i], &now, sizeof(now)) == 0) {
        known = true;
        ++presents[i];
        withScene[i] += g_sfmSceneDraws != 0;
      }
    if (++total % 1000 == 0) {
      for (const auto &[key, use] : g_sfmTargets)
        diag::stage("perspective draws into %s %p %ux%u format %u samples %u: %u in the last 1000 presents%s",
                    use.texture ? "texture" : "surface", key, use.width, use.height, use.format, use.samples, use.draws,
                    use.taken ? " (the scene)" : " (left out)");
      g_sfmTargets.clear();
    }
    if (total % 1000 == 0)
      for (unsigned i = 0; i < count; ++i) {
        diag::stage("D3D Present destination #%u (window %p): %u presents, %u after scene draws", i + 1,
                    static_cast<void *>(seen[i].window), presents[i], withScene[i]);
        presents[i] = withScene[i] = 0;
      }
    if (!known && count < 32) {
      presents[count] = 1;
      withScene[count] = g_sfmSceneDraws != 0;
      seen[count++] = now;
      char name[64] = "", title[64] = "";
      RECT client = {};
      if (wnd) {
        GetClassNameA(wnd, name, sizeof(name));
        GetWindowTextA(wnd, title, sizeof(title));
        GetClientRect(wnd, &client);
      }
      diag::stage("D3D Present #%u (frame %llu): window %p class '%s' title '%s' client %ldx%ld visible %d | source %ld,%ld..%ld,%ld "
                  "| destination %ld,%ld..%ld,%ld | render target 0 is %s",
                  count, static_cast<unsigned long long>(g_stats.frames.load()), static_cast<void *>(wnd), name, title,
                  client.right, client.bottom, wnd ? int(IsWindowVisible(wnd)) : -1, now.source.left, now.source.top,
                  now.source.right, now.source.bottom, now.destination.left, now.destination.top, now.destination.right,
                  now.destination.bottom, g_renderTarget0 == g_backBuffer ? "the back buffer" : "another surface");
    }
  }
#endif
  targetread::present(dev); // copies issued in earlier frames; before the frame number changes
  ++g_d3dFrame;
  const uint64_t t0 = nowUs();
  // The runtime presents into the game window; D3D9's own presentation there
  // only fights it (DXVK recreated its swapchain every frame, ~10% of the
  // render thread). Its queued work (depth, occlusion queries) is still
  // flushed by the queries. OPENREMIX_PROXY_D3D_PRESENT=1 presents anyway.
  static const bool presentD3D = [] {
    char v[8] = {};
    return GetEnvironmentVariableA("OPENREMIX_PROXY_D3D_PRESENT", v, sizeof(v)) && v[0] == '1';
  }();
#ifdef PROXY_GAME_SFM
  // The runtime shows one window at a time (remix::sfmShowIn: the engine's
  // while the F11 game view is up, a viewport widget otherwise). A Present into
  // another one gets no runtime frame:
  // what was drawn for it is dropped and Direct3D presents it.
  bool sfmOther = false;
  if (remix::enabled()) {
    static HWND device = nullptr;
    if (!device) {
      D3DDEVICE_CREATION_PARAMETERS made = {};
      if (SUCCEEDED(dev->GetCreationParameters(&made)))
        device = made.hFocusWindow;
    }
    sfmOther = !remix::sfmShowIn(wnd ? wnd : device, device);
  }
  const HRESULT hr = presentD3D || sfmOther || !remix::enabled() ? g_present(dev, src, dst, wnd, dirty) : D3D_OK;
#else
  const HRESULT hr = presentD3D || !remix::enabled() ? g_present(dev, src, dst, wnd, dirty) : D3D_OK;
#endif
  g_stats.usPresent += nowUs() - t0;
  skycap::finish(dev);
  if (remix::enabled())
    modelview::present(dev);
#ifdef PROXY_GAME_SFM
  // Source Filmmaker presents more often than it draws its scene (about one
  // Present in three follows scene draws): a runtime frame for each of the
  // others showed an empty scene most of the time. Those shortly after a
  // scene are not given a frame; what they drew joins the next one.
  // Off unless OPENREMIX_PROXY_SFM_SKIP_PRESENTS=1: every Present has its frame,
  // with the last scene held.
  {
    static const bool every = [] {
      char v[8] = {};
      return GetEnvironmentVariableA("OPENREMIX_PROXY_SFM_SKIP_PRESENTS", v, sizeof(v)) && v[0] == '1';
    }();
    static uint32_t sinceScene = 1000;
    const bool scene = g_sfmSceneDraws != 0;
    g_sfmSceneDraws = 0;
    sinceScene = scene ? 0 : sinceScene + 1;
    if (every && !scene && sinceScene <= 8) // off: the last scene is held instead (remix_output's sfm_hold)
      return hr;
    if (!sfmOther)
      g_sfmHostPresent = GetTickCount64();
    if (sfmOther) {
      // The engine's own window is presented into all the time, shown or not:
      // while a viewport has the picture, at most 30 of those a second
      // present the held frame again.
      static ULONGLONG last = 0;
      const ULONGLONG now = GetTickCount64();
      // Not while the viewport itself is being presented into (playback).
      if (!wnd && now - last >= 33 && now - g_sfmHostPresent >= 150) {
        last = now;
        remix::onTick();
      } else {
        remix::discardFrame();
      }
      return hr;
    }
  }
#endif
  engine::install();
  remix::onPresent();
  return hr;
}

void releaseOccluders();

HRESULT STDMETHODCALLTYPE reset(IDirect3DDevice9 *dev, D3DPRESENT_PARAMETERS *pp) {
  skycap::release(); // D3DPOOL_DEFAULT targets must go before Reset
  releaseOccluders(); // in the default pool on a 9Ex device; made again at the next query
  targetread::release();
  modelview::release();
  remix::onCreateDevice(nullptr, pp);
  const HRESULT hr = g_reset(dev, pp);
  if (FAILED(hr))
    diag::stage("D3D Reset failed: HRESULT 0x%08lx, size %ux%u, format %u, windowed %d",
                static_cast<unsigned long>(hr), pp ? pp->BackBufferWidth : 0,
                pp ? pp->BackBufferHeight : 0, pp ? unsigned(pp->BackBufferFormat) : 0,
                pp ? int(pp->Windowed) : -1);
  if (SUCCEEDED(hr)) {
    g_virtualStageMask = 0;
    refreshBackBuffer(dev);
  }
  if (SUCCEEDED(hr) && game::kFixedFunction)
    ff::reset(); // Reset returns the device to D3D's defaults
  return hr;
}

void trackBuffer(const void *buffer, UINT length, DWORD usage, bool is32, D3DPOOL pool) {
  std::lock_guard<std::mutex> lock(g_shadowLock);
  auto &s = g_shadows[buffer];
  s = Shadow();
  s.data.resize(length);
  s.dynamic = (usage & D3DUSAGE_DYNAMIC) != 0;
  s.is32 = is32;
  s.usage = usage;
  s.pool = pool;
}

HRESULT STDMETHODCALLTYPE createVertexBuffer(IDirect3DDevice9 *dev, UINT length, DWORD usage, DWORD fvf, D3DPOOL pool,
                                             IDirect3DVertexBuffer9 **out, HANDLE *shared) {
  const HRESULT hr = g_createVertexBuffer(dev, length, usage, fvf, pool, out, shared);
  if (SUCCEEDED(hr) && out && *out) {
    g_vbClasses.see(*out, {reinterpret_cast<void *>(&vbRelease), reinterpret_cast<void *>(&vbLock),
                           reinterpret_cast<void *>(&vbUnlock)});
    trackBuffer(*out, length, usage, false, pool);
  }
  return hr;
}

HRESULT STDMETHODCALLTYPE createIndexBuffer(IDirect3DDevice9 *dev, UINT length, DWORD usage, D3DFORMAT format,
                                            D3DPOOL pool, IDirect3DIndexBuffer9 **out, HANDLE *shared) {
  const HRESULT hr = g_createIndexBuffer(dev, length, usage, format, pool, out, shared);
  if (SUCCEEDED(hr) && out && *out) {
    g_ibClasses.see(*out, {reinterpret_cast<void *>(&ibRelease), reinterpret_cast<void *>(&ibLock),
                           reinterpret_cast<void *>(&ibUnlock)});
    trackBuffer(*out, length, usage, format == D3DFMT_INDEX32, pool);
  }
  return hr;
}

// --- Virtual D3DPOOL_MANAGED textures ---------------------------------------
// Static D3DPOOL_MANAGED textures (DXT1/DXT3/DXT5/A8R8G8B8/X8R8G8B8) are backed
// in a single compact CPU mip buffer instead of allocating a full DXVK/D3D9
// Vulkan VkImage + HOST_VISIBLE mirror + staging buffer (~11.5 GiB on large
// workshop maps). Real D3D9 textures are realized lazily only when an actual
// D3D9 draw (skybox capture, 2D painted target, model view, alpha-tested depth)
// or copy binds them. OpenRemix CreateTexture is likewise deferred until the
// texture is bound/referenced by a drawn surface or BSP/PBR material.
struct VirtualManagedTexture;
struct VirtualManagedSurface;

std::atomic<const void *> g_virtualTextureVtable{nullptr};
std::atomic<const void *> g_virtualSurfaceVtable{nullptr};
std::mutex g_virtualLock;
std::unordered_set<const VirtualManagedTexture *> g_virtualTextures;
std::atomic<uint64_t> g_virtualTexCount{0};
std::atomic<uint64_t> g_virtualTexBytes{0};
std::atomic<uint64_t> g_virtualTexRawBytes{0};
std::atomic<uint64_t> g_virtualTexDroppedBytes{0};
std::atomic<uint64_t> g_virtualTexD3dRealized{0};

bool virtualCompressEnabled() {
  static const bool on = [] {
    char v[8] = {};
    return !(GetEnvironmentVariableA("OPENREMIX_PROXY_VIRTUAL_COMPRESS", v, sizeof(v)) && v[0] == '0');
  }();
  return on;
}

bool virtualTexturesEnabled() {
#if defined(PROXY_GAME_SDK2013SP_X32)
  return false;
#else
  static const bool on = [] {
    char v[8] = {};
    return !(GetEnvironmentVariableA("OPENREMIX_PROXY_VIRTUAL_TEXTURES", v, sizeof(v)) && v[0] == '0');
  }();
  return on;
#endif
}

bool virtualFormatLayout(D3DFORMAT format, UINT width, UINT height, UINT &rowBytes, UINT &rows, UINT &unitPx,
                         UINT &unitBytes) {
  switch (format) {
  case D3DFMT_DXT1:
    unitPx = 4;
    unitBytes = 8;
    rowBytes = std::max(1u, (width + 3u) / 4u) * 8u;
    rows = std::max(1u, (height + 3u) / 4u);
    return true;
  case D3DFMT_DXT3:
  case D3DFMT_DXT5:
    unitPx = 4;
    unitBytes = 16;
    rowBytes = std::max(1u, (width + 3u) / 4u) * 16u;
    rows = std::max(1u, (height + 3u) / 4u);
    return true;
  case D3DFMT_A8R8G8B8:
  case D3DFMT_X8R8G8B8:
    unitPx = 1;
    unitBytes = 4;
    rowBytes = width * 4u;
    rows = height;
    return true;
  default:
    return false;
  }
}

bool isVirtualTexture(const void *p) {
  const void *vt = g_virtualTextureVtable.load(std::memory_order_acquire);
  return vt && p && *static_cast<void *const *>(p) == vt;
}

bool isVirtualSurface(const void *p) {
  const void *vt = g_virtualSurfaceVtable.load(std::memory_order_acquire);
  return vt && p && *static_cast<void *const *>(p) == vt;
}

struct VirtualManagedSurface final : IDirect3DSurface9 {
  VirtualManagedTexture *parent = nullptr;
  UINT level = 0;

  HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void **ppv) override {
    if (!ppv)
      return E_POINTER;
    if (riid == IID_IUnknown || riid == IID_IDirect3DResource9 || riid == IID_IDirect3DSurface9) {
      *ppv = static_cast<IDirect3DSurface9 *>(this);
      AddRef();
      return S_OK;
    }
    *ppv = nullptr;
    return E_NOINTERFACE;
  }
  ULONG STDMETHODCALLTYPE AddRef() override;
  ULONG STDMETHODCALLTYPE Release() override;
  HRESULT STDMETHODCALLTYPE GetDevice(IDirect3DDevice9 **ppDevice) override;
  HRESULT STDMETHODCALLTYPE SetPrivateData(REFGUID, const void *, DWORD, DWORD) override { return D3D_OK; }
  HRESULT STDMETHODCALLTYPE GetPrivateData(REFGUID, void *, DWORD *) override { return D3DERR_NOTFOUND; }
  HRESULT STDMETHODCALLTYPE FreePrivateData(REFGUID) override { return D3D_OK; }
  DWORD STDMETHODCALLTYPE SetPriority(DWORD) override { return 0; }
  DWORD STDMETHODCALLTYPE GetPriority() override { return 0; }
  void STDMETHODCALLTYPE PreLoad() override {}
  D3DRESOURCETYPE STDMETHODCALLTYPE GetType() override { return D3DRTYPE_SURFACE; }
  HRESULT STDMETHODCALLTYPE GetContainer(REFIID riid, void **ppContainer) override;
  HRESULT STDMETHODCALLTYPE GetDesc(D3DSURFACE_DESC *pDesc) override;
  HRESULT STDMETHODCALLTYPE LockRect(D3DLOCKED_RECT *pLockedRect, const RECT *pRect, DWORD Flags) override;
  HRESULT STDMETHODCALLTYPE UnlockRect() override;
  HRESULT STDMETHODCALLTYPE GetDC(HDC *) override { return D3DERR_INVALIDCALL; }
  HRESULT STDMETHODCALLTYPE ReleaseDC(HDC) override { return D3DERR_INVALIDCALL; }
};

struct VirtualManagedTexture final : IDirect3DTexture9 {
  struct Level {
    UINT w = 0, h = 0, rowBytes = 0, rows = 0, unitPx = 1, unitBytes = 4;
    std::vector<uint8_t> data;
    std::vector<uint8_t> zdata;
    bool compressed = false;
    bool written = false;
    bool dropped = false;
    bool lockedWrite = false;
    bool lockHasRect = false;
    RECT lockRect = {};
    size_t lockOffset = 0;
    size_t rawBytes() const { return size_t(rowBytes) * rows; }
    size_t storedBytes() const { return data.size() + zdata.size(); }
  };

  std::atomic<ULONG> refCount{1};
  IDirect3DDevice9 *device = nullptr;
  UINT width = 0, height = 0, levels = 0;
  D3DFORMAT format = D3DFMT_UNKNOWN;
  DWORD priority = 0, lod = 0;
  D3DTEXTUREFILTERTYPE autoGenFilter = D3DTEXF_LINEAR;
  std::vector<Level> mips;
  std::vector<VirtualManagedSurface> surfaces;
  IDirect3DTexture9 *realTex = nullptr;
  UINT realLevels = 0;
  uint32_t d3dSyncedMask = 0;
  uint32_t level0Writes = 0;
  bool uploadedToRemix = false;

  static bool decompressLevel(const Level &m, uint8_t *dst, size_t dstSize) {
    if (!m.compressed) {
      if (m.data.size() != dstSize)
        return false;
      std::memcpy(dst, m.data.data(), dstSize);
      return true;
    }
    if (m.zdata.empty() || dstSize > size_t(INT_MAX))
      return false;
    const int n = LZ4_decompress_safe(reinterpret_cast<const char *>(m.zdata.data()),
                                      reinterpret_cast<char *>(dst), int(m.zdata.size()), int(dstSize));
    return n == int(dstSize);
  }

  static void dropLevelLocked(Level &m) {
    const size_t stored = m.storedBytes();
    const size_t raw = (!m.data.empty() || m.compressed) ? m.rawBytes() : 0;
    if (stored) {
      g_virtualTexBytes.fetch_sub(stored, std::memory_order_relaxed);
      g_virtualTexDroppedBytes.fetch_add(stored, std::memory_order_relaxed);
    }
    if (raw)
      g_virtualTexRawBytes.fetch_sub(raw, std::memory_order_relaxed);
    std::vector<uint8_t>().swap(m.data);
    std::vector<uint8_t>().swap(m.zdata);
    m.compressed = false;
    m.dropped = true;
  }

  void compressLevel(Level &m) {
    if (!virtualCompressEnabled() || m.compressed || m.dropped || m.data.size() < 16384 ||
        m.data.size() > size_t(INT_MAX))
      return;
    thread_local std::vector<uint8_t> scratch;
    const int srcSize = int(m.data.size());
    const int bound = LZ4_compressBound(srcSize);
    if (bound <= 0)
      return;
    if (scratch.size() < size_t(bound))
      scratch.resize(size_t(bound));
    const int zlen = LZ4_compress_fast(reinterpret_cast<const char *>(m.data.data()),
                                       reinterpret_cast<char *>(scratch.data()), srcSize, bound, 2);
    if (zlen <= 0 || size_t(zlen) >= (m.data.size() * 7) / 8)
      return;
    std::lock_guard<std::mutex> lock(g_virtualLock);
    if (m.compressed || m.dropped || m.data.size() != size_t(srcSize))
      return;
    const size_t oldStored = m.storedBytes();
    m.zdata.assign(scratch.data(), scratch.data() + zlen);
    std::vector<uint8_t>().swap(m.data);
    m.compressed = true;
    g_virtualTexBytes.fetch_sub(oldStored - m.storedBytes(), std::memory_order_relaxed);
  }

  VirtualManagedTexture(IDirect3DDevice9 *dev, UINT w, UINT h, UINT lvls, D3DFORMAT fmt)
      : device(dev), width(w), height(h), format(fmt) {
    UINT maxLevels = 1;
    for (UINT d = std::max(w, h); d > 1; d >>= 1)
      ++maxLevels;
    levels = (lvls == 0 || lvls > maxLevels) ? maxLevels : lvls;
    mips.resize(levels);
    surfaces.resize(levels);
    UINT lw = w, lh = h;
    for (UINT i = 0; i < levels; ++i) {
      auto &m = mips[i];
      m.w = lw;
      m.h = lh;
      virtualFormatLayout(fmt, lw, lh, m.rowBytes, m.rows, m.unitPx, m.unitBytes);
      surfaces[i].parent = this;
      surfaces[i].level = i;
      lw = std::max(1u, lw >> 1);
      lh = std::max(1u, lh >> 1);
    }
    if (!g_virtualTextureVtable.load(std::memory_order_relaxed)) {
      g_virtualSurfaceVtable.store(*reinterpret_cast<void *const *>(&surfaces[0]), std::memory_order_release);
      g_virtualTextureVtable.store(*reinterpret_cast<void *const *>(this), std::memory_order_release);
    }
    {
      std::lock_guard<std::mutex> lock(g_virtualLock);
      g_virtualTextures.insert(this);
    }
    g_virtualTexCount.fetch_add(1, std::memory_order_relaxed);
  }

  ~VirtualManagedTexture() {
    uint64_t bytes = 0, raw = 0;
    for (const auto &m : mips) {
      bytes += m.storedBytes();
      if (!m.data.empty() || m.compressed)
        raw += m.rawBytes();
    }
    if (bytes)
      g_virtualTexBytes.fetch_sub(bytes, std::memory_order_relaxed);
    if (raw)
      g_virtualTexRawBytes.fetch_sub(raw, std::memory_order_relaxed);
    g_virtualTexCount.fetch_sub(1, std::memory_order_relaxed);
    if (realTex) {
      g_virtualTexD3dRealized.fetch_sub(1, std::memory_order_relaxed);
      realTex->Release();
      realTex = nullptr;
    }
  }

  HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void **ppv) override {
    if (!ppv)
      return E_POINTER;
    if (riid == IID_IUnknown || riid == IID_IDirect3DResource9 || riid == IID_IDirect3DBaseTexture9 ||
        riid == IID_IDirect3DTexture9) {
      *ppv = static_cast<IDirect3DTexture9 *>(this);
      AddRef();
      return S_OK;
    }
    *ppv = nullptr;
    return E_NOINTERFACE;
  }
  ULONG STDMETHODCALLTYPE AddRef() override { return refCount.fetch_add(1, std::memory_order_relaxed) + 1; }
  ULONG STDMETHODCALLTYPE Release() override {
    const ULONG refs = refCount.fetch_sub(1, std::memory_order_acq_rel) - 1;
    if (refs == 0) {
      for (DWORD s = 0; s < 16; ++s) {
        if (g_textures[s] == this) {
          g_textures[s] = nullptr;
          g_virtualStageMask &= ~(1u << s);
        }
      }
      if (g_texture0 == this)
        g_texture0 = nullptr;
      if (g_texture1 == this)
        g_texture1 = nullptr;
      {
        std::lock_guard<std::mutex> lock(g_virtualLock);
        g_virtualTextures.erase(this);
      }
      remix::onTextureReleased(this);
      delete this;
    }
    return refs;
  }
  HRESULT STDMETHODCALLTYPE GetDevice(IDirect3DDevice9 **ppDevice) override {
    if (!ppDevice)
      return D3DERR_INVALIDCALL;
    *ppDevice = device;
    if (device)
      device->AddRef();
    return D3D_OK;
  }
  HRESULT STDMETHODCALLTYPE SetPrivateData(REFGUID, const void *, DWORD, DWORD) override { return D3D_OK; }
  HRESULT STDMETHODCALLTYPE GetPrivateData(REFGUID, void *, DWORD *) override { return D3DERR_NOTFOUND; }
  HRESULT STDMETHODCALLTYPE FreePrivateData(REFGUID) override { return D3D_OK; }
  DWORD STDMETHODCALLTYPE SetPriority(DWORD PriorityNew) override {
    const DWORD prev = priority;
    priority = PriorityNew;
    return prev;
  }
  DWORD STDMETHODCALLTYPE GetPriority() override { return priority; }
  void STDMETHODCALLTYPE PreLoad() override {}
  D3DRESOURCETYPE STDMETHODCALLTYPE GetType() override { return D3DRTYPE_TEXTURE; }
  DWORD STDMETHODCALLTYPE SetLOD(DWORD LODNew) override {
    const DWORD prev = lod;
    lod = LODNew;
    return prev;
  }
  DWORD STDMETHODCALLTYPE GetLOD() override { return lod; }
  DWORD STDMETHODCALLTYPE GetLevelCount() override { return levels; }
  HRESULT STDMETHODCALLTYPE SetAutoGenFilterType(D3DTEXTUREFILTERTYPE FilterType) override {
    autoGenFilter = FilterType;
    return D3D_OK;
  }
  D3DTEXTUREFILTERTYPE STDMETHODCALLTYPE GetAutoGenFilterType() override { return autoGenFilter; }
  void STDMETHODCALLTYPE GenerateMipSubLevels() override {}
  HRESULT STDMETHODCALLTYPE GetLevelDesc(UINT Level, D3DSURFACE_DESC *pDesc) override {
    if (Level >= levels || !pDesc)
      return D3DERR_INVALIDCALL;
    *pDesc = {};
    pDesc->Format = format;
    pDesc->Type = D3DRTYPE_SURFACE;
    pDesc->Usage = 0;
    pDesc->Pool = D3DPOOL_MANAGED;
    pDesc->MultiSampleType = D3DMULTISAMPLE_NONE;
    pDesc->MultiSampleQuality = 0;
    pDesc->Width = mips[Level].w;
    pDesc->Height = mips[Level].h;
    return D3D_OK;
  }
  HRESULT STDMETHODCALLTYPE GetSurfaceLevel(UINT Level, IDirect3DSurface9 **ppSurfaceLevel) override {
    if (Level >= levels || !ppSurfaceLevel)
      return D3DERR_INVALIDCALL;
    *ppSurfaceLevel = &surfaces[Level];
    AddRef();
    return D3D_OK;
  }
  HRESULT STDMETHODCALLTYPE LockRect(UINT Level, D3DLOCKED_RECT *pLockedRect, const RECT *pRect, DWORD Flags) override {
    if (Level >= levels || !pLockedRect)
      return D3DERR_INVALIDCALL;
    auto &m = mips[Level];
    const size_t total = m.rawBytes();
    const bool readOnly = (Flags & D3DLOCK_READONLY) != 0;
    const bool wholeOverwrite = !readOnly && !pRect;
    {
      std::lock_guard<std::mutex> lock(g_virtualLock);
      const bool hadRaw = !m.data.empty() || m.compressed;
      if (m.compressed) {
        const size_t oldStored = m.storedBytes();
        m.data.resize(total);
        if (!wholeOverwrite)
          decompressLevel(m, m.data.data(), total);
        std::vector<uint8_t>().swap(m.zdata);
        m.compressed = false;
        g_virtualTexBytes.fetch_add(m.storedBytes() - oldStored, std::memory_order_relaxed);
      } else if (m.data.size() != total) {
        const size_t oldStored = m.storedBytes();
        m.data.assign(total, 0);
        m.dropped = false;
        g_virtualTexBytes.fetch_add(m.storedBytes() - oldStored, std::memory_order_relaxed);
        if (!hadRaw)
          g_virtualTexRawBytes.fetch_add(total, std::memory_order_relaxed);
        // If level data was dropped because realTex already holds a synced copy,
        // read it back from realTex on a read-only or partial lock.
        if (!wholeOverwrite && realTex && Level < realLevels && (Level < 32 && (d3dSyncedMask & (1u << Level)))) {
          D3DLOCKED_RECT rlr = {};
          if (SUCCEEDED(realTex->LockRect(Level, &rlr, nullptr, D3DLOCK_READONLY))) {
            const auto *src = static_cast<const uint8_t *>(rlr.pBits);
            for (UINT r = 0; r < m.rows; ++r)
              std::memcpy(m.data.data() + size_t(r) * m.rowBytes, src + size_t(r) * rlr.Pitch, m.rowBytes);
            realTex->UnlockRect(Level);
          }
        }
      }
    }
    size_t offset = 0;
    if (pRect) {
      const UINT ux = UINT(std::max<LONG>(0, pRect->left)) / m.unitPx;
      const UINT uy = UINT(std::max<LONG>(0, pRect->top)) / m.unitPx;
      offset = size_t(uy) * m.rowBytes + size_t(ux) * m.unitBytes;
      if (offset > total)
        return D3DERR_INVALIDCALL;
    }
    pLockedRect->Pitch = INT(m.rowBytes);
    pLockedRect->pBits = m.data.data() + offset;
    if (!readOnly) {
      m.lockedWrite = true;
      m.lockHasRect = pRect != nullptr;
      m.lockRect = pRect ? *pRect : RECT{};
      m.lockOffset = offset;
    }
    return D3D_OK;
  }
  HRESULT STDMETHODCALLTYPE UnlockRect(UINT Level) override {
    if (Level >= levels)
      return D3DERR_INVALIDCALL;
    auto &m = mips[Level];
    if (!m.lockedWrite) {
      // Re-compress after a read-only LockRect (e.g., UI readback via cpuPixels).
      if (m.written && !m.dropped && level0Writes <= 2)
        compressLevel(m);
      return D3D_OK;
    }
    m.lockedWrite = false;
    m.written = true;
    m.dropped = false;
    if (Level < 32)
      d3dSyncedMask &= ~(1u << Level);
    const bool whole = !m.lockHasRect ||
                       (m.lockRect.left == 0 && m.lockRect.top == 0 && UINT(m.lockRect.right) >= m.w &&
                        UINT(m.lockRect.bottom) >= m.h);
    if (Level == 0) {
      ++level0Writes;
      if (whole) {
        remix::onVirtualTextureLevel0(this, width, height, format, levels, m.data.data(), m.data.size());
      } else {
        ++g_stats.partialTextureLocks;
        remix::onVirtualTexturePartial(this, width, height, format, m.lockRect, m.data.data(), m.data.size(),
                                       m.data.data() + m.lockOffset, m.rowBytes);
      }
    } else {
      remix::onVirtualTextureLevel(this, Level);
    }
    if (whole && level0Writes <= 2)
      compressLevel(m);
    return D3D_OK;
  }
  HRESULT STDMETHODCALLTYPE AddDirtyRect(const RECT *) override {
    d3dSyncedMask = 0;
    return D3D_OK;
  }

  IDirect3DTexture9 *realizeD3D(IDirect3DDevice9 *dev) {
    if (!realTex) {
      bool anyMipDropped = false;
      for (UINT i = 1; i < levels; ++i)
        if (mips[i].dropped) {
          anyMipDropped = true;
          break;
        }
      const UINT createLevels = anyMipDropped ? 1u : levels;
      IDirect3DTexture9 *created = nullptr;
      if (FAILED(g_createTexture(dev, width, height, createLevels, 0, format, D3DPOOL_MANAGED, &created, nullptr)) ||
          !created)
        return nullptr;
      realTex = created;
      realLevels = createLevels;
      d3dSyncedMask = 0;
      g_virtualTexD3dRealized.fetch_add(1, std::memory_order_relaxed);
    }
    thread_local std::vector<uint8_t> decodeScratch;
    for (UINT i = 0; i < realLevels; ++i) {
      const auto &m = mips[i];
      if (!m.written || m.dropped || (i < 32 && (d3dSyncedMask & (1u << i))))
        continue;
      D3DLOCKED_RECT lr = {};
      if (SUCCEEDED(realTex->LockRect(i, &lr, nullptr, 0))) {
        auto *dst = static_cast<uint8_t *>(lr.pBits);
        if (!m.compressed) {
          for (UINT r = 0; r < m.rows; ++r)
            std::memcpy(dst + size_t(r) * lr.Pitch, m.data.data() + size_t(r) * m.rowBytes, m.rowBytes);
        } else if (lr.Pitch == INT(m.rowBytes)) {
          decompressLevel(m, dst, m.rawBytes());
        } else {
          const size_t total = m.rawBytes();
          if (decodeScratch.size() < total)
            decodeScratch.resize(total);
          if (decompressLevel(m, decodeScratch.data(), total)) {
            for (UINT r = 0; r < m.rows; ++r)
              std::memcpy(dst + size_t(r) * lr.Pitch, decodeScratch.data() + size_t(r) * m.rowBytes, m.rowBytes);
          }
        }
        realTex->UnlockRect(i);
        if (i < 32)
          d3dSyncedMask |= (1u << i);
      }
    }
    if (uploadedToRemix && (d3dSyncedMask & 1u)) {
      std::lock_guard<std::mutex> lock(g_virtualLock);
      for (UINT i = 0; i < levels; ++i)
        if (!mips[i].dropped && (!mips[i].data.empty() || mips[i].compressed))
          dropLevelLocked(mips[i]);
    }
    return realTex;
  }
};

ULONG STDMETHODCALLTYPE VirtualManagedSurface::AddRef() { return parent->AddRef(); }
ULONG STDMETHODCALLTYPE VirtualManagedSurface::Release() { return parent->Release(); }
HRESULT STDMETHODCALLTYPE VirtualManagedSurface::GetDevice(IDirect3DDevice9 **ppDevice) {
  return parent->GetDevice(ppDevice);
}
HRESULT STDMETHODCALLTYPE VirtualManagedSurface::GetContainer(REFIID riid, void **ppContainer) {
  return parent->QueryInterface(riid, ppContainer);
}
HRESULT STDMETHODCALLTYPE VirtualManagedSurface::GetDesc(D3DSURFACE_DESC *pDesc) {
  return parent->GetLevelDesc(level, pDesc);
}
HRESULT STDMETHODCALLTYPE VirtualManagedSurface::LockRect(D3DLOCKED_RECT *pLockedRect, const RECT *pRect, DWORD Flags) {
  return parent->LockRect(level, pLockedRect, pRect, Flags);
}
HRESULT STDMETHODCALLTYPE VirtualManagedSurface::UnlockRect() { return parent->UnlockRect(level); }

void ensureRealTexturesForD3D(IDirect3DDevice9 *dev) {
  if (!g_virtualStageMask)
    return;
  uint32_t mask = g_virtualStageMask;
  while (mask) {
    const DWORD s = DWORD(__builtin_ctz(mask));
    mask &= mask - 1;
    if (isVirtualTexture(g_textures[s])) {
      auto *v = static_cast<VirtualManagedTexture *>(g_textures[s]);
      if (IDirect3DTexture9 *real = v->realizeD3D(dev))
        g_setTexture(dev, s, real);
    }
  }
}

IDirect3DSurface9 *realizeVirtualSurface(IDirect3DDevice9 *dev, IDirect3DSurface9 *surf, bool &mustRelease) {
  mustRelease = false;
  if (!isVirtualSurface(surf))
    return surf;
  auto *vs = static_cast<VirtualManagedSurface *>(surf);
  IDirect3DTexture9 *real = vs->parent->realizeD3D(dev);
  if (!real)
    return nullptr;
  IDirect3DSurface9 *realSurf = nullptr;
  if (SUCCEEDED(real->GetSurfaceLevel(vs->level, &realSurf)) && realSurf) {
    mustRelease = true;
    return realSurf;
  }
  return nullptr;
}

HRESULT STDMETHODCALLTYPE createTexture(IDirect3DDevice9 *dev, UINT width, UINT height, UINT levels, DWORD usage,
                                        D3DFORMAT format, D3DPOOL pool, IDirect3DTexture9 **out, HANDLE *shared) {
  UINT rowBytes = 0, rows = 0, unitPx = 1, unitBytes = 4;
  if (virtualTexturesEnabled() && out && pool == D3DPOOL_MANAGED && usage == 0 && !shared && width > 0 && height > 0 &&
      virtualFormatLayout(format, width, height, rowBytes, rows, unitPx, unitBytes)) {
    *out = new VirtualManagedTexture(dev, width, height, levels, format);
    return D3D_OK;
  }
  const HRESULT hr = g_createTexture(dev, width, height, levels, usage, format, pool, out, shared);
  if (SUCCEEDED(hr) && out && *out && (usage & D3DUSAGE_RENDERTARGET))
    g_targetTextures[*out] = {width, height, format};
  // A new texture can reuse the address of one released without our Release hook
  // seeing it: whatever the runtime holds under that address is the old texture's.
  if (kEz2 && SUCCEEDED(hr) && out && *out)
    remix::onTextureReleased(*out);
  if (kEz2 && SUCCEEDED(hr) && out && *out && !(usage & D3DUSAGE_RENDERTARGET))
    remix::initCpuTexture(*out, width, height, format);
  // D3D9Ex: a system-memory texture over the caller's memory (`shared` points
  // at its pixels). The engine writes there and copies it to a default-pool
  // texture (UpdateTexture) without ever locking it.
  if (kEz2 && SUCCEEDED(hr) && out && *out && pool == D3DPOOL_SYSTEMMEM && shared && *shared)
    remix::onUserMemoryTexture(*out, width, height, format, static_cast<const uint8_t *>(*shared));
  if (SUCCEEDED(hr) && out && *out)
    g_textureClasses.see(*out, {reinterpret_cast<void *>(&textureRelease), reinterpret_cast<void *>(&textureGetSurfaceLevel),
                                reinterpret_cast<void *>(&textureLockRect), reinterpret_cast<void *>(&textureUnlockRect)});
  return hr;
}

HRESULT STDMETHODCALLTYPE updateSurface(IDirect3DDevice9 *dev, IDirect3DSurface9 *src, const RECT *srcRect,
                                        IDirect3DSurface9 *dst, const POINT *dstPoint) {
  if (!kSurfaceUploads) {
    if (!srcRect && !dstPoint && src && dst) {
      IDirect3DTexture9 *from = levelZeroTexture(src), *to = levelZeroTexture(dst);
      if (from && to)
        remix::onTextureCopy(from, to);
    }
    bool relSrc = false, relDst = false;
    IDirect3DSurface9 *rSrc = realizeVirtualSurface(dev, src, relSrc);
    IDirect3DSurface9 *rDst = realizeVirtualSurface(dev, dst, relDst);
    const HRESULT hr = (rSrc && rDst) ? g_updateSurface(dev, rSrc, srcRect, rDst, dstPoint) : D3DERR_INVALIDCALL;
    if (relSrc) rSrc->Release();
    if (relDst) rDst->Release();
    return hr;
  }
  if (src && dst) {
    hookSurface(src);
    hookSurface(dst);
    UINT srcLevel = 0, dstLevel = 0;
    IDirect3DTexture9 *from = containerTexture(src, &srcLevel);
    IDirect3DTexture9 *to = containerTexture(dst, &dstLevel);
    if (from)
      hookTexture(from);
    if (to)
      hookTexture(to);

    if (to && dstLevel == 0) {
      D3DSURFACE_DESC srcDesc = {}, dstDesc = {};
      src->GetDesc(&srcDesc);
      dst->GetDesc(&dstDesc);
      const bool atOrigin = !dstPoint || (dstPoint->x == 0 && dstPoint->y == 0);
      const bool fullSrc = !srcRect || (srcRect->left == 0 && srcRect->top == 0 &&
                                        UINT(srcRect->right) >= srcDesc.Width &&
                                        UINT(srcRect->bottom) >= srcDesc.Height);
      const bool fullDst = srcDesc.Width == dstDesc.Width && srcDesc.Height == dstDesc.Height;
      if (from && srcLevel == 0 && atOrigin && fullSrc && fullDst) {
        remix::onTextureCopy(from, to);
        // A staging surface's CPU copy only knows the writes seen through locks, and the engine
        // restores UI font pages (after a device reset) with writes that bypass them: the
        // surface's own pixels are the truth.
        if (srcDesc.Format == D3DFMT_A8R8G8B8 && srcDesc.Width <= 512 && srcDesc.Height <= 512) {
          D3DLOCKED_RECT locked = {};
          if (SUCCEEDED(src->LockRect(&locked, nullptr, D3DLOCK_READONLY))) {
            remix::onTexturePartialUpload(to, dstDesc.Width, dstDesc.Height, dstDesc.Format,
                                          RECT{0, 0, LONG(srcDesc.Width), LONG(srcDesc.Height)},
                                          static_cast<const uint8_t *>(locked.pBits), locked.Pitch);
            src->UnlockRect();
          }
        }
      } else {
        const RECT rSrc = srcRect ? *srcRect : RECT{0, 0, static_cast<LONG>(srcDesc.Width), static_cast<LONG>(srcDesc.Height)};
        const POINT pt = dstPoint ? *dstPoint : POINT{0, 0};
        const LONG w = rSrc.right - rSrc.left;
        const LONG h = rSrc.bottom - rSrc.top;
        bool uploaded = false;
        if (w > 0 && h > 0) {
          D3DLOCKED_RECT locked = {};
          if (SUCCEEDED(src->LockRect(&locked, &rSrc, D3DLOCK_READONLY))) {
            const RECT dstRect = {pt.x, pt.y, pt.x + w, pt.y + h};
            remix::onTexturePartialUpload(to, dstDesc.Width, dstDesc.Height, dstDesc.Format, dstRect,
                                          static_cast<const uint8_t *>(locked.pBits), locked.Pitch);
            src->UnlockRect();
            uploaded = true;
            ++g_stats.partialTextureLocks;
          }
        }
        if (kEz2 && !uploaded && from && srcLevel == 0) {
          remix::onTextureSubCopy(from, to, srcRect, dstPoint);
        }
      }
    }
  }
  bool relSrc = false, relDst = false;
  IDirect3DSurface9 *rSrc = realizeVirtualSurface(dev, src, relSrc);
  IDirect3DSurface9 *rDst = realizeVirtualSurface(dev, dst, relDst);
  const HRESULT hr = (rSrc && rDst) ? g_updateSurface(dev, rSrc, srcRect, rDst, dstPoint) : D3DERR_INVALIDCALL;
  if (relSrc) rSrc->Release();
  if (relDst) rDst->Release();
  return hr;
}

HRESULT STDMETHODCALLTYPE updateTexture(IDirect3DDevice9 *dev, IDirect3DBaseTexture9 *src, IDirect3DBaseTexture9 *dst) {
  remix::onTextureCopy(src, dst);
  if (kEz2 && src && dst) {
    // A volume updated from its system-memory staging volume: the same contents.
    std::lock_guard<std::mutex> lock(g_volumeMutex);
    if (const auto from = g_volumeCopies.find(src); from != g_volumeCopies.end()) {
      auto &to = g_volumeCopies[dst];
      const uint32_t version = to.version + 1;
      to = from->second;
      to.version = version;
    }
  }
  IDirect3DBaseTexture9 *rSrc = isVirtualTexture(src) ? static_cast<VirtualManagedTexture *>(src)->realizeD3D(dev) : src;
  IDirect3DBaseTexture9 *rDst = isVirtualTexture(dst) ? static_cast<VirtualManagedTexture *>(dst)->realizeD3D(dev) : dst;
  return g_updateTexture(dev, rSrc, rDst);
}

HRESULT STDMETHODCALLTYPE setRenderTarget(IDirect3DDevice9 *dev, DWORD index, IDirect3DSurface9 *surface) {
  ++g_stats.rtChanges;
  if (index == 0) {
    if (modelview::tracing())
      modelview::trace("SetRenderTarget %p%s", static_cast<void *>(surface), surface == g_backBuffer ? " (back buffer)" : "");
    if (g_renderTargetTexture && surface != g_renderTarget0)
      targetread::leave(dev, g_renderTarget0);
    g_renderTarget0 = surface;
    g_nativeBound = nullptr;
    // The render-target texture this surface belongs to, if any.
    g_renderTargetTexture = nullptr;
    IDirect3DTexture9 *container = nullptr;
    if (surface && surface != g_backBuffer && !g_targetTextures.empty() &&
        SUCCEEDED(surface->GetContainer(IID_IDirect3DTexture9, reinterpret_cast<void **>(&container))) && container) {
      container->Release();
      if (g_targetTextures.count(container))
        g_renderTargetTexture = container;
    }
#ifdef PROXY_GAME_SFM
    g_sfmSurfaceBound = surface && surface != g_backBuffer && !g_renderTargetTexture &&
                        SUCCEEDED(surface->GetDesc(&g_sfmSurface));
#endif
  }
  return g_setRenderTarget(dev, index, surface);
}

HRESULT STDMETHODCALLTYPE setRenderState(IDirect3DDevice9 *dev, D3DRENDERSTATETYPE state, DWORD value) {
  if (unsigned(state) < 256)
    g_renderStates[state] = value;
  return g_setRenderState(dev, state, value);
}

// --- Fixed-function state (game::kFixedFunction) ---------------------------
using SetTransformFn = HRESULT(STDMETHODCALLTYPE *)(IDirect3DDevice9 *, D3DTRANSFORMSTATETYPE, const D3DMATRIX *);
using SetFVFFn = HRESULT(STDMETHODCALLTYPE *)(IDirect3DDevice9 *, DWORD);
using SetTextureStageStateFn = HRESULT(STDMETHODCALLTYPE *)(IDirect3DDevice9 *, DWORD, D3DTEXTURESTAGESTATETYPE,
                                                            DWORD);
using SetMaterialFn = HRESULT(STDMETHODCALLTYPE *)(IDirect3DDevice9 *, const D3DMATERIAL9 *);
using SetLightFn = HRESULT(STDMETHODCALLTYPE *)(IDirect3DDevice9 *, DWORD, const D3DLIGHT9 *);
using LightEnableFn = HRESULT(STDMETHODCALLTYPE *)(IDirect3DDevice9 *, DWORD, BOOL);
SetTransformFn g_setTransform = nullptr, g_multiplyTransform = nullptr;
SetFVFFn g_setFVF = nullptr;
SetTextureStageStateFn g_setTextureStageState = nullptr;
SetMaterialFn g_setMaterial = nullptr;
SetLightFn g_setLight = nullptr;
LightEnableFn g_lightEnable = nullptr;

// The tracked matrix of a transform state (nullptr: not one the proxy keeps).
float *transformSlot(D3DTRANSFORMSTATETYPE state) {
  const unsigned s = unsigned(state);
  if (s == D3DTS_VIEW)
    return ff::g_view;
  if (s == D3DTS_PROJECTION)
    return ff::g_projection;
  if (s >= D3DTS_TEXTURE0 && s <= D3DTS_TEXTURE7)
    return ff::g_textures[s - D3DTS_TEXTURE0];
  if (s >= 256 && s < 512) {
    ff::g_worldsSet = std::max(ff::g_worldsSet, s - 255);
    ff::g_worldDraw[s - 256] = ff::g_ffDraws;
    return ff::g_worlds[s - 256];
  }
  return nullptr;
}

HRESULT STDMETHODCALLTYPE setTransform(IDirect3DDevice9 *dev, D3DTRANSFORMSTATETYPE state, const D3DMATRIX *m) {
  ++g_stats.setTransforms;
  if (m)
    if (float *to = transformSlot(state))
      std::memcpy(to, m, 64);
  return g_setTransform(dev, state, m);
}

// D3D: the state becomes m x state.
HRESULT STDMETHODCALLTYPE multiplyTransform(IDirect3DDevice9 *dev, D3DTRANSFORMSTATETYPE state, const D3DMATRIX *m) {
  ++g_stats.setTransforms;
  if (m)
    if (float *to = transformSlot(state)) {
      float product[16];
      ff::multiply(&m->m[0][0], to, product);
      std::memcpy(to, product, 64);
    }
  return g_multiplyTransform(dev, state, m);
}

HRESULT STDMETHODCALLTYPE setFVF(IDirect3DDevice9 *dev, DWORD fvf) {
  ++g_stats.setFVFs;
  ff::g_fvf = fvf;
  ff::g_fvfLayout = true;
  return g_setFVF(dev, fvf);
}

HRESULT STDMETHODCALLTYPE setTextureStageState(IDirect3DDevice9 *dev, DWORD stage, D3DTEXTURESTAGESTATETYPE type,
                                               DWORD value) {
  ++g_stats.stageStates;
  if (stage < 8 && unsigned(type) < 33)
    ff::g_stages[stage][type] = value;
  return g_setTextureStageState(dev, stage, type, value);
}

HRESULT STDMETHODCALLTYPE setMaterial(IDirect3DDevice9 *dev, const D3DMATERIAL9 *material) {
  if (material)
    ff::g_material = *material;
  return g_setMaterial(dev, material);
}

HRESULT STDMETHODCALLTYPE setLight(IDirect3DDevice9 *dev, DWORD index, const D3DLIGHT9 *light) {
  ++g_stats.setLights;
  if (light && index < 32)
    ff::g_lights[index] = *light;
  return g_setLight(dev, index, light);
}

HRESULT STDMETHODCALLTYPE lightEnable(IDirect3DDevice9 *dev, DWORD index, BOOL enable) {
  if (index < 32)
    ff::g_lightsEnabled = (ff::g_lightsEnabled & ~(1u << index)) | (enable ? 1u << index : 0u);
  return g_lightEnable(dev, index, enable);
}

HRESULT STDMETHODCALLTYPE getTexture(IDirect3DDevice9 *dev, DWORD stage, IDirect3DBaseTexture9 **out) {
  if (stage < 16 && out && isVirtualTexture(g_textures[stage])) {
    *out = g_textures[stage];
    (*out)->AddRef();
    return D3D_OK;
  }
  return g_getTexture(dev, stage, out);
}

HRESULT STDMETHODCALLTYPE setTexture(IDirect3DDevice9 *dev, DWORD stage, IDirect3DBaseTexture9 *texture) {
  ++g_stats.textureBinds;
  if (kEz2 && texture && texture->GetType() == D3DRTYPE_TEXTURE)
    hookTexture(static_cast<IDirect3DTexture9 *>(texture));
  if (stage == 0)
    g_texture0 = texture;
  else if (stage == 1)
    g_texture1 = texture;
  const bool virt = isVirtualTexture(texture);
  if (stage < 16) {
    g_textures[stage] = texture;
    const bool target = !virt && texture && !g_targetTextures.empty() && g_targetTextures.count(texture) != 0;
    g_textureTargets = (g_textureTargets & ~(1u << stage)) | (target ? 1u << stage : 0u);
    g_virtualStageMask = (g_virtualStageMask & ~(1u << stage)) | (virt ? 1u << stage : 0u);
    if (virt) {
      auto *v = static_cast<VirtualManagedTexture *>(texture);
      return g_setTexture(dev, stage, v->realTex);
    }
  } else if (virt) {
    return g_setTexture(dev, stage, static_cast<VirtualManagedTexture *>(texture)->realizeD3D(dev));
  }

  return g_setTexture(dev, stage, texture);
}

HRESULT STDMETHODCALLTYPE setVertexDeclaration(IDirect3DDevice9 *dev, IDirect3DVertexDeclaration9 *decl) {
  g_decl = decl;
  ff::g_fvfLayout = false;
  if (decl && !g_declElements.count(decl)) {
    D3DVERTEXELEMENT9 elems[MAXD3DDECLLENGTH + 1];
    UINT n = 0;
    if (SUCCEEDED(decl->GetDeclaration(elems, &n)))
      g_declElements[decl].assign(elems, elems + n);
  }
  return g_setVertexDeclaration(dev, decl);
}

HRESULT STDMETHODCALLTYPE createVertexShader(IDirect3DDevice9 *dev, const DWORD *function,
                                             IDirect3DVertexShader9 **out) {
  const HRESULT hr = g_createVertexShader(dev, function, out);
  if (SUCCEEDED(hr) && out && *out) {
    const auto code = readShaderBytecode(*out);
    auto program = code ? vsprog::compile(code->data(), code->size()) : nullptr;
    keepShaderCode(*out, code, "vs");
    std::lock_guard<std::mutex> lock(g_vertexProgramLock);
    g_stats.vertexPrograms += program != nullptr;
    g_vertexPrograms[*out] = std::move(program);
    ++g_vertexProgramsCreated;
  }
  return hr;
}

HRESULT STDMETHODCALLTYPE createPixelShader(IDirect3DDevice9 *dev, const DWORD *function, IDirect3DPixelShader9 **out) {
  const HRESULT hr = g_createPixelShader(dev, function, out);
  if (SUCCEEDED(hr) && out && *out)
    keepShaderCode(*out, readShaderBytecode(*out), "ps");
  return hr;
}

HRESULT STDMETHODCALLTYPE setPixelShader(IDirect3DDevice9 *dev, IDirect3DPixelShader9 *shader) {
  g_pixelShader = shader;
  return g_setPixelShader(dev, shader);
}

HRESULT STDMETHODCALLTYPE setVertexShader(IDirect3DDevice9 *dev, IDirect3DVertexShader9 *shader) {
  if (const uint32_t created = g_vertexProgramsCreated.load(std::memory_order_relaxed);
      shader != g_vertexShader || created != g_vertexProgramSeen) {
    g_vertexProgramSeen = created;
    std::lock_guard<std::mutex> lock(g_vertexProgramLock);
    const auto found = shader ? g_vertexPrograms.find(shader) : g_vertexPrograms.end();
    g_vertexProgram = found == g_vertexPrograms.end() ? nullptr : found->second;
    g_vertexShader = shader;
  }
  return g_setVertexShader(dev, shader);
}

HRESULT STDMETHODCALLTYPE setVertexShaderConstantF(IDirect3DDevice9 *dev, UINT start, const float *data, UINT count) {
  ++g_stats.vsConstCalls;
  if (data && start < 256)
    std::memcpy(&g_vsConstants[start * 4], data, std::min(count, 256 - start) * 16);
  return g_setVertexShaderConstantF(dev, start, data, count);
}

HRESULT STDMETHODCALLTYPE setPixelShaderConstantF(IDirect3DDevice9 *dev, UINT start, const float *data, UINT count) {
  if (data && start < 224)
    std::memcpy(&g_psConstants[start * 4], data, std::min(count, 224 - start) * 16);
  return g_setPixelShaderConstantF(dev, start, data, count);
}

HRESULT STDMETHODCALLTYPE setPixelShaderConstantI(IDirect3DDevice9 *dev, UINT start, const int *data, UINT count) {
  if (data && start < 16)
    std::memcpy(&g_psConstantsI[start * 4], data, std::min(count, 16 - start) * 16);
  return g_setPixelShaderConstantI(dev, start, data, count);
}

HRESULT STDMETHODCALLTYPE setVertexShaderConstantI(IDirect3DDevice9 *dev, UINT start, const int *data, UINT count) {
  if (data && start < 16)
    std::memcpy(&g_vsConstantsI[start * 4], data, std::min(count, 16 - start) * 16);
  return g_setVertexShaderConstantI(dev, start, data, count);
}

void setBools(uint32_t &bools, UINT start, const BOOL *data, UINT count) {
  for (UINT i = 0; data && start + i < 16 && i < count; ++i)
    bools = (bools & ~(1u << (start + i))) | (data[i] ? 1u << (start + i) : 0u);
}

HRESULT STDMETHODCALLTYPE setPixelShaderConstantB(IDirect3DDevice9 *dev, UINT start, const BOOL *data, UINT count) {
  setBools(g_psBools, start, data, count);
  return g_setPixelShaderConstantB(dev, start, data, count);
}

HRESULT STDMETHODCALLTYPE setVertexShaderConstantB(IDirect3DDevice9 *dev, UINT start, const BOOL *data, UINT count) {
  setBools(g_vsBools, start, data, count);
  return g_setVertexShaderConstantB(dev, start, data, count);
}

HRESULT STDMETHODCALLTYPE setSamplerState(IDirect3DDevice9 *dev, DWORD sampler, D3DSAMPLERSTATETYPE type, DWORD value) {
  if (sampler < 16 && unsigned(type) < 16)
    g_samplerStates[sampler][type] = value;
  return g_setSamplerState(dev, sampler, type, value);
}

HRESULT STDMETHODCALLTYPE setViewport(IDirect3DDevice9 *dev, const D3DVIEWPORT9 *viewport) {
  if (viewport)
    g_viewport = *viewport;
  return g_setViewport(dev, viewport);
}

HRESULT STDMETHODCALLTYPE setScissorRect(IDirect3DDevice9 *dev, const RECT *rect) {
  if (rect)
    g_scissor = *rect;
  return g_setScissorRect(dev, rect);
}

// The back buffer (nullptr) or a render-target texture a surface belongs to;
// false for any other surface.
bool copySurface(IDirect3DSurface9 *surface, const void *&texture) {
  texture = nullptr;
  if (surface == g_backBuffer)
    return surface != nullptr;
  IDirect3DTexture9 *container = levelZeroTexture(surface);
  if (!container || !g_targetTextures.count(container))
    return false;
  texture = container;
  return true;
}

HRESULT STDMETHODCALLTYPE stretchRect(IDirect3DDevice9 *dev, IDirect3DSurface9 *src, const RECT *srcRect,
                                      IDirect3DSurface9 *dst, const RECT *dstRect, D3DTEXTUREFILTERTYPE filter) {
  const void *from = nullptr, *to = nullptr;
  if (copySurface(src, from) && copySurface(dst, to) && from != to) {
    // Into a painted target: from another one it stays known, else not.
    if (Painted *painted = to ? paintedTarget(to) : nullptr) {
      const auto source = from ? g_painted.find(from) : g_painted.end();
      if (source == g_painted.end() || !source->second.valid)
        painted->valid = false;
      else if (painted->valid || (!srcRect && !dstRect)) {
        painted->valid = true;
        paintedOp(*painted, false);
      }
    }
    hostpass::recordCopy(from, srcRect, to, dstRect, filter != D3DTEXF_POINT && filter != D3DTEXF_NONE);
  }
  // The game copies part of the back buffer out (a spawn icon, drawn there
  // and copied into a texture it then reads): with its model views in it.
  if (src && src == g_backBuffer && dst != g_backBuffer && remix::enabled() &&
      modelview::copyOut(dev, srcRect, dst, dstRect, filter))
    return D3D_OK;
  if (modelview::tracing())
    modelview::trace("StretchRect %p%s [%ld %ld %ld %ld] -> %p%s [%ld %ld %ld %ld]", static_cast<void *>(src),
                     src == g_backBuffer ? " (back buffer)" : "", srcRect ? srcRect->left : -1,
                     srcRect ? srcRect->top : -1, srcRect ? srcRect->right : -1, srcRect ? srcRect->bottom : -1,
                     static_cast<void *>(dst), dst == g_backBuffer ? " (back buffer)" : "", dstRect ? dstRect->left : -1,
                     dstRect ? dstRect->top : -1, dstRect ? dstRect->right : -1, dstRect ? dstRect->bottom : -1);
  bool relSrc = false, relDst = false;
  IDirect3DSurface9 *rSrc = realizeVirtualSurface(dev, src, relSrc);
  IDirect3DSurface9 *rDst = realizeVirtualSurface(dev, dst, relDst);
  const HRESULT hr = (rSrc && rDst) ? g_stretchRect(dev, rSrc, srcRect, rDst, dstRect, filter) : D3DERR_INVALIDCALL;
  if (relSrc) rSrc->Release();
  if (relDst) rDst->Release();
  return hr;
}

HRESULT STDMETHODCALLTYPE setStreamSource(IDirect3DDevice9 *dev, UINT stream, IDirect3DVertexBuffer9 *vb, UINT offset,
                                          UINT stride) {
  ++g_stats.streamSets;
  if (stream < 4)
    g_streams[stream] = {vb, offset, stride};
  return g_setStreamSource(dev, stream, vb, offset, stride);
}

HRESULT STDMETHODCALLTYPE setIndices(IDirect3DDevice9 *dev, IDirect3DIndexBuffer9 *ib) {
  g_indices = ib;
  return g_setIndices(dev, ib);
}

bool captureDraw(D3DPRIMITIVETYPE type, INT baseVertex, UINT minIndex, UINT numVertices, UINT startIndex,
                 UINT primCount, bool indexed = true);

HRESULT STDMETHODCALLTYPE drawPrimitive(IDirect3DDevice9 *dev, D3DPRIMITIVETYPE type, UINT start, UINT count) {
  ++g_stats.dp;
  // Rasterized as it is; a painted target's contents change with it.
  if (g_renderTargetTexture)
    paintedDraw();
  const Painted *painted = g_renderTargetTexture ? paintedTarget(g_renderTargetTexture) : nullptr;
  if (!(painted && painted->native) && count > 0 && remix::enabled() && hostpass::enabled() &&
      (g_renderTargetTexture || g_textureTargets) && g_vertexShader && g_pixelShader &&
      (type == D3DPT_POINTLIST || type == D3DPT_TRIANGLELIST || type == D3DPT_TRIANGLESTRIP)) {
    const UINT numVerts = type == D3DPT_POINTLIST ? count : type == D3DPT_TRIANGLELIST ? count * 3 : count + 2;
    captureDraw(type, INT(start), 0, numVerts, 0, count, false);
  }
  ensureRealTexturesForD3D(dev);
  return g_drawPrimitive(dev, type, start, count);
}

void releaseOccluders() {
  if (g_occluders.vb)
    g_occluders.vb->Release();
  if (g_occluders.ib)
    g_occluders.ib->Release();
  g_occluders = OccluderBuffers{};
  g_occludersDrawn.clear();
}

// The current map's occluder buffers on this device (created on first use).
bool occludersReady(IDirect3DDevice9 *dev) {
  if (!occludersEnabled() || !bsp::active())
    return false;
  const auto &o = bsp::occluders();
  if (o.indices.empty())
    return false;
  if (g_occluders.device == dev && g_occluders.version == o.version)
    return !g_occluders.failed;
  releaseOccluders();
  g_occluders.device = dev;
  g_occluders.version = o.version;
  g_occluders.failed = true;
  const UINT vbBytes = UINT(o.positions.size() * sizeof(float)), ibBytes = UINT(o.indices.size() * 4);
  // MANAGED: survives device resets. Bypass creation tracking, then dispatch
  // Lock/Unlock through each object's own vtable. Native D3D9 can use different
  // implementations for managed and default-pool buffers; an entry point saved
  // from a game buffer is not valid for these objects.
  // A Direct3D 9Ex device (Source SDK 2013 Singleplayer's) has no managed
  // pool: the call fails there, and the default pool is used, whose buffers
  // such a device does not lose. (No occluders were ever made on it, and
  // every glow was held visible instead: sprites showed through walls.)
  D3DPOOL pool = D3DPOOL_MANAGED;
  if (FAILED(g_createVertexBuffer(dev, vbBytes, D3DUSAGE_WRITEONLY, D3DFVF_XYZ, pool, &g_occluders.vb, nullptr))) {
    pool = D3DPOOL_DEFAULT;
    if (FAILED(g_createVertexBuffer(dev, vbBytes, D3DUSAGE_WRITEONLY, D3DFVF_XYZ, pool, &g_occluders.vb, nullptr)))
      return false;
  }
  if (FAILED(g_createIndexBuffer(dev, ibBytes, D3DUSAGE_WRITEONLY, D3DFMT_INDEX32, pool, &g_occluders.ib, nullptr)))
    return false;
  void *data = nullptr;
  if (FAILED(g_occluders.vb->Lock(0, vbBytes, &data, 0)) || !data)
    return false;
  std::memcpy(data, o.positions.data(), vbBytes);
  if (FAILED(g_occluders.vb->Unlock()))
    return false;
  data = nullptr;
  if (FAILED(g_occluders.ib->Lock(0, ibBytes, &data, 0)) || !data)
    return false;
  std::memcpy(data, o.indices.data(), ibBytes);
  if (FAILED(g_occluders.ib->Unlock()))
    return false;
  g_occluders.vertices = UINT(o.positions.size() / 3);
  g_occluders.triangles = UINT(o.indices.size() / 3);
  g_occluders.failed = false;
  return true;
}

// Rasterizes the occluders' depth with the current view and viewport; every
// other state is restored. The view is the engine's own (its matrix stacks':
// what the query's draws will be drawn with). The vertex shader constants
// (c8..c11: the view-projection, one register per clip-space component) are
// the last draw's, set as it was drawn: of another projection where the last
// thing drawn before the view's queries was (a view model's effect, a
// screen-space or depth-hacked sprite), and occluders drawn with that hid
// nothing: the map's glow sprites showed through walls for as long as that
// effect was drawn. They are the view only without the engine's interface.
void drawOccluders(IDirect3DDevice9 *dev) {
  IDirect3DStateBlock9 *saved = nullptr;
  if (FAILED(dev->CreateStateBlock(D3DSBT_ALL, &saved)))
    return;
  D3DMATRIX projection = {}, identity = {}, engine = {};
  for (int r = 0; r < 4; ++r) {
    identity.m[r][r] = 1;
    for (int c = 0; c < 4; ++c)
      projection.m[r][c] = g_vsConstants[(8 + c) * 4 + r];
  }
  if (remix::currentViewProjection(&engine.m[0][0])) {
    float apart = 0, size = 0;
    for (int r = 0; r < 4; ++r)
      for (int c = 0; c < 4; ++c) {
        apart = std::max(apart, std::fabs(engine.m[r][c] - projection.m[r][c]));
        size = std::max(size, std::fabs(engine.m[r][c]));
      }
    if (apart > 1e-3f * std::max(size, 1.f))
      ++g_stats.occluderViewChanged;
    projection = engine;
  }
  g_setVertexShader(dev, nullptr); // past the hook: the state block restores the shader, and its tracking would not see that
  dev->SetPixelShader(nullptr);
  // Past the fixed-function hooks where they are installed: the state block
  // restores the device, and their tracking would not see that.
  g_setFVF ? g_setFVF(dev, D3DFVF_XYZ) : dev->SetFVF(D3DFVF_XYZ);
  for (auto [state, matrix] : {std::pair{D3DTS_WORLD, &identity}, std::pair{D3DTS_VIEW, &identity},
                               std::pair{D3DTS_PROJECTION, &projection}})
    g_setTransform ? g_setTransform(dev, state, matrix) : dev->SetTransform(state, matrix);
  static const std::pair<D3DRENDERSTATETYPE, DWORD> states[] = {
      {D3DRS_ZENABLE, D3DZB_TRUE}, {D3DRS_ZWRITEENABLE, TRUE}, {D3DRS_ZFUNC, D3DCMP_LESSEQUAL},
      {D3DRS_COLORWRITEENABLE, 0}, {D3DRS_CULLMODE, D3DCULL_NONE}, {D3DRS_ALPHABLENDENABLE, FALSE},
      {D3DRS_ALPHATESTENABLE, FALSE}, {D3DRS_STENCILENABLE, FALSE}, {D3DRS_LIGHTING, FALSE},
      {D3DRS_FOGENABLE, FALSE}, {D3DRS_CLIPPING, TRUE}, {D3DRS_CLIPPLANEENABLE, 0}, {D3DRS_DEPTHBIAS, 0},
      {D3DRS_SLOPESCALEDEPTHBIAS, 0}, {D3DRS_SCISSORTESTENABLE, FALSE}, {D3DRS_FILLMODE, D3DFILL_SOLID}};
  for (auto [state, value] : states)
    g_setRenderState(dev, state, value);
  g_setStreamSource(dev, 0, g_occluders.vb, 0, 12);
  g_setIndices(dev, g_occluders.ib);
  // In batches the device's primitive limit allows.
  D3DCAPS9 caps = {};
  dev->GetDeviceCaps(&caps);
  const UINT batch = caps.MaxPrimitiveCount ? caps.MaxPrimitiveCount : 65535;
  for (UINT first = 0; first < g_occluders.triangles; first += batch)
    g_drawIndexedPrimitive(dev, D3DPT_TRIANGLELIST, 0, 0, g_occluders.vertices, first * 3,
                           std::min(batch, g_occluders.triangles - first));
  saved->Apply();
  saved->Release();
  ++g_stats.occluderDraws;
}

HRESULT STDMETHODCALLTYPE queryGetData(IDirect3DQuery9 *query, void *data, DWORD size, DWORD flags) {
  const auto original = g_queryClasses.original<QueryGetDataFn>(query, kQGetData);
  const bool profile = queryProfiling();
  const uint64_t start = profile ? nowUs() : 0;
  const HRESULT hr = original(query, data, size, flags);
  if (profile) {
    const uint64_t elapsed = nowUs() - start;
    g_queryProfile.polled(queryKind(query->GetType()), hr == S_FALSE, FAILED(hr),
                         (flags & D3DGETDATA_FLUSH) != 0, elapsed);
  }
  if (hr == S_OK && data && size >= 4 && query->GetType() == D3DQUERYTYPE_OCCLUSION) {
#if defined(PROXY_GAME_SDK2013SP_X32)
    // Without the map's occluders (drawOccluders: none before the BSP world
    // has them) nothing was drawn for the query to be tested against, and
    // every glow would count as hidden: visible then. With them the answer
    // stands, as in the other games: a sprite behind a wall is hidden (this
    // was "at least 1" always, and sprites showed through walls).
    if (!g_occluders.triangles)
      *static_cast<DWORD *>(data) = std::max<DWORD>(*static_cast<DWORD *>(data), 1);
#endif
    ++(*static_cast<const DWORD *>(data) ? g_stats.queriesVisible : g_stats.queriesHidden);
  }
  return hr;
}

HRESULT STDMETHODCALLTYPE queryIssue(IDirect3DQuery9 *query, DWORD flags) {
  if (query->GetType() == D3DQUERYTYPE_OCCLUSION) {
    if (flags & D3DISSUE_BEGIN) {
      // The first query of the frame on this target: its depth, unless
      // another query is open (the occluders would count towards it).
      IDirect3DDevice9 *dev = nullptr;
      if (g_openOcclusion.empty() && SUCCEEDED(query->GetDevice(&dev))) {
        uint64_t &drawn = g_occludersDrawn[g_renderTarget0];
        if (drawn != g_d3dFrame && occludersReady(dev)) {
          drawn = g_d3dFrame;
          drawOccluders(dev);
        }
        dev->Release();
      }
      g_openOcclusion.insert(query);
      g_queryTargets[g_renderTarget0] = g_d3dFrame;
      ++g_stats.occlusionQueries;
    }
    else if (flags & D3DISSUE_END)
      g_openOcclusion.erase(query);
  }
  const HRESULT hr = g_queryClasses.original<QueryIssueFn>(query, kQIssue)(query, flags);
  if (queryProfiling() && SUCCEEDED(hr) && (flags & D3DISSUE_END))
    g_queryProfile.issued(queryKind(query->GetType()));
  return hr;
}

// A depth clear takes the occluders with it: the engine clears depth between
// the views of a frame (3D skybox, then the main view), so occluders drawn
// for a query of the skybox view were gone, and never redrawn, by the time
// the main view tested its glows and the sun against them. The next query on
// this target draws them again, with that view's matrices.
// The sampler registers a pixel shader declares (dcl_2d s0...), a bit each;
// every one where it cannot be told.
uint32_t pixelSamplers(const void *shader) {
  static std::unordered_map<const void *, uint32_t> known;
  if (!shader)
    return 0xffff;
  if (auto it = known.find(shader); it != known.end())
    return it->second;
  uint32_t mask = 0xffff;
  if (const auto code = shaderCode(shader); code && code->size() > 1 && (((*code)[0] >> 8) & 0xff) >= 2) {
    mask = 0;
    const auto &words = *code;
    for (size_t i = 1; i < words.size();) {
      const uint32_t token = words[i], op = token & 0xffff;
      if (op == 0xffff)
        break;
      if (op == 0xfffe) { // a comment: its length in words
        i += 1 + ((token >> 16) & 0x7fff);
        continue;
      }
      const uint32_t length = (token >> 24) & 0xf;
      if (op == 0x1f && length >= 2 && i + 2 < words.size()) { // dcl: usage, register
        const uint32_t reg = words[i + 2], type = ((reg >> 28) & 7) | ((reg >> 8) & 0x18);
        if (type == 10 && (reg & 0x7ff) < 16)
          mask |= 1u << (reg & 0x7ff);
      }
      i += 1 + length;
    }
  }
  if (known.size() < 4096)
    known.emplace(shader, mask);
  return mask;
}

Painted *paintedTarget(const void *texture) {
  const auto target = texture ? g_targetTextures.find(texture) : g_targetTextures.end();
  if (target == g_targetTextures.end() || target->second.width > kPaintedSide || target->second.height > kPaintedSide ||
      (target->second.format != D3DFMT_A8R8G8B8 && target->second.format != D3DFMT_X8R8G8B8))
    return nullptr;
  if (g_painted.size() >= 512 && !g_painted.count(texture))
    return nullptr;
  return &g_painted[texture];
}

// One more draw, clear or copy that D3D made into a painted target.
void paintedOp(Painted &painted, bool partial) {
  ++painted.version;
  if (painted.opsFrame != g_d3dFrame) {
    painted.opsFrame = g_d3dFrame;
    painted.ops = 0;
  }
  if (partial || ++painted.ops > kPaintedOps)
    painted.native = true;
}

// The draw about to be made into the bound render-target texture: whether
// D3D rasterizes it as a painted target's (a 2D draw sampling no render
// target; any other leaves the target's contents unknown here).
bool paintedDraw() {
  Painted *painted = paintedTarget(g_renderTargetTexture);
  if (!painted)
    return false;
  if (remix::drawIsPerspective() || (g_textureTargets & pixelSamplers(g_pixelShader)) != 0) {
    painted->valid = false;
    painted->native = false;
    return false;
  }
  if (!painted->valid)
    return false;
  paintedOp(*painted, false);
  return true;
}

HRESULT STDMETHODCALLTYPE clear(IDirect3DDevice9 *dev, DWORD count, const D3DRECT *rects, DWORD flags, D3DCOLOR color,
                                float z, DWORD stencil) {
  if (modelview::tracing())
    modelview::trace("Clear flags %lx colour %08lx rects %lu | target %p viewport %lu %lu %lu %lu", flags, color, count,
                     static_cast<void *>(g_renderTarget0), g_viewport.X, g_viewport.Y, g_viewport.Width,
                     g_viewport.Height);
  if (g_renderTarget0 == g_backBuffer && remix::enabled())
    modelview::noteClear(flags, color);
  if ((flags & D3DCLEAR_TARGET) && g_renderTargetTexture) {
    // A clear is clipped by the viewport and, with the test on, the scissor
    // rectangle: of part of the target then, as one of rectangles is.
    bool partial = count != 0;
    if (const auto target = g_targetTextures.find(g_renderTargetTexture); target != g_targetTextures.end()) {
      const LONG width = LONG(target->second.width), height = LONG(target->second.height);
      if (g_renderStates[D3DRS_SCISSORTESTENABLE] &&
          (g_scissor.left > 0 || g_scissor.top > 0 || g_scissor.right < width || g_scissor.bottom < height))
        partial = true;
      if (g_viewport.Width && (g_viewport.X || g_viewport.Y || LONG(g_viewport.Width) < width ||
                               LONG(g_viewport.Height) < height))
        partial = true;
    }
    if (Painted *painted = paintedTarget(g_renderTargetTexture)) {
      if (!partial)
        painted->valid = true;
      if (painted->valid)
        paintedOp(*painted, partial);
    }
    hostpass::recordClear(g_renderTargetTexture, color, partial);
  } else if ((flags & D3DCLEAR_TARGET) && g_renderTarget0 == g_backBuffer) {
    bool partial = count != 0;
    uint32_t w = 0, h = 0;
    if (backBufferSize(w, h)) {
      const LONG width = LONG(w), height = LONG(h);
      if (g_renderStates[D3DRS_SCISSORTESTENABLE] &&
          (g_scissor.left > 0 || g_scissor.top > 0 || g_scissor.right < width || g_scissor.bottom < height))
        partial = true;
      if (g_viewport.Width && (g_viewport.X || g_viewport.Y || LONG(g_viewport.Width) < width ||
                               LONG(g_viewport.Height) < height))
        partial = true;
    }
    hostpass::recordClear(nullptr, color, partial);
  }
  if (flags & D3DCLEAR_ZBUFFER) {
    auto it = g_occludersDrawn.find(g_renderTarget0);
    if (it != g_occludersDrawn.end() && it->second == g_d3dFrame) {
      g_occludersDrawn.erase(it);
      ++g_stats.occluderClears;
    }
  }
  return g_clear(dev, count, rects, flags, color, z, stencil);
}

HRESULT STDMETHODCALLTYPE createQuery(IDirect3DDevice9 *dev, D3DQUERYTYPE type, IDirect3DQuery9 **out) {
  const HRESULT hr = g_createQuery(dev, type, out);
  if (SUCCEEDED(hr) && out && *out && (type == D3DQUERYTYPE_OCCLUSION || queryProfiling()))
    g_queryClasses.see(*out, {reinterpret_cast<void *>(&queryIssue), reinterpret_cast<void *>(&queryGetData)});
  return hr;
}

// Hands the draw to the Remix output; returns whether it is a 2D skybox
// draw instead (captured into the sky faces, not submitted).
bool captureDraw(D3DPRIMITIVETYPE type, INT baseVertex, UINT minIndex, UINT numVertices, UINT startIndex,
                 UINT primCount, bool indexed) {
  // No vertex shader, where the game draws that way: its fixed-function state
  // goes along, and the layout may be SetFVF's.
  const bool fixedFunction = game::kFixedFunction && !g_vertexShader;
  const D3DVERTEXELEMENT9 *elements = nullptr;
  const void *declaration = g_decl;
  if ((fixedFunction || kEz2) && ff::g_fvfLayout) {
    const auto &e = ff::fvfElements(ff::g_fvf);
    elements = e.data();
    declaration = &e;
    ++g_stats.fvfDraws;
  } else {
  auto decl = g_declElements.find(g_decl);
  if (decl == g_declElements.end())
    return false;
    elements = decl->second.data();
  }
  remix::Draw d;
  d.type = type;
  d.baseVertex = baseVertex;
  d.minIndex = minIndex;
  d.numVertices = numVertices;
  d.startIndex = startIndex;
  d.primCount = primCount;
  d.vsConstants = g_vsConstants;
  d.psConstants = g_psConstants;
  d.vertexShader = g_vertexShader;
  d.pixelShader = g_pixelShader;
  d.vertexProgram = g_vertexProgram.get();
  d.mainTarget = g_renderTarget0 == g_backBuffer;
  d.texture0 = g_texture0;
  d.texture1 = g_texture1;
  for (int s = 0; s < 8; ++s)
    d.stageTextures[s] = g_textures[s];
  d.colorWrite = g_renderStates[D3DRS_COLORWRITEENABLE];
  d.blend = g_renderStates[D3DRS_ALPHABLENDENABLE] != 0;
  d.srgbWrite = g_renderStates[D3DRS_SRGBWRITEENABLE] != 0;
  d.srcBlend = g_renderStates[D3DRS_SRCBLEND];
  d.dstBlend = g_renderStates[D3DRS_DESTBLEND];
  d.blendOp = g_renderStates[D3DRS_BLENDOP];
  d.separateAlpha = g_renderStates[D3DRS_SEPARATEALPHABLENDENABLE] != 0;
  d.srcBlendAlpha = g_renderStates[D3DRS_SRCBLENDALPHA];
  d.dstBlendAlpha = g_renderStates[D3DRS_DESTBLENDALPHA];
  d.blendOpAlpha = g_renderStates[D3DRS_BLENDOPALPHA];
  d.alphaTest = g_renderStates[D3DRS_ALPHATESTENABLE] != 0;
  d.alphaRef = g_renderStates[D3DRS_ALPHAREF];
  d.alphaFunc = g_renderStates[D3DRS_ALPHAFUNC];
  d.depthBias = g_renderStates[D3DRS_DEPTHBIAS] != 0 || g_renderStates[D3DRS_SLOPESCALEDEPTHBIAS] != 0;
  d.cullMode = g_renderStates[D3DRS_CULLMODE];
  d.stencil = g_renderStates[D3DRS_STENCILENABLE] != 0;
  d.stencilFunc = g_renderStates[D3DRS_STENCILFUNC];
  d.stencilPass = g_renderStates[D3DRS_STENCILPASS];
  d.depthTest = g_renderStates[D3DRS_ZENABLE] != D3DZB_FALSE && g_renderStates[D3DRS_ZFUNC] != D3DCMP_ALWAYS;
  d.stencilRef = g_renderStates[D3DRS_STENCILREF];
  d.stencilMask = g_renderStates[D3DRS_STENCILMASK];
  d.stencilWriteMask = g_renderStates[D3DRS_STENCILWRITEMASK];
  d.stencilFail = g_renderStates[D3DRS_STENCILFAIL];
  d.stencilZFail = g_renderStates[D3DRS_STENCILZFAIL];
  d.zFunc = g_renderStates[D3DRS_ZFUNC];
  d.fillMode = g_renderStates[D3DRS_FILLMODE];
  d.zEnable = g_renderStates[D3DRS_ZENABLE] != D3DZB_FALSE;
  d.zWrite = g_renderStates[D3DRS_ZWRITEENABLE] != 0;
  if (g_renderTargetTexture)
    if (auto it = g_targetTextures.find(g_renderTargetTexture); it != g_targetTextures.end()) {
      d.target = g_renderTargetTexture;
      d.targetWidth = it->second.width;
      d.targetHeight = it->second.height;
      d.targetFormat = it->second.format;
    }
#ifdef PROXY_GAME_SFM
  // Source Filmmaker never draws its scene into the back buffer: the views go
  // into render targets at least the back buffer's size, floating-point
  // textures (1408x792 A32B32G32R32F for a 1280x720 viewport) or plain
  // (multisampled) surfaces, which it then tone-maps, composes and blits
  // (sfm_blt). A perspective draw into such a target is the scene's, as a
  // back-buffer draw is elsewhere; the 2D passes between the targets stay
  // what they were. Square targets (shadow depth maps) are not the scene.
  if (!d.mainTarget && remix::drawIsPerspective()) {
    uint32_t tw = 0, th = 0, tf = 0, samples = 0;
    if (d.target)
      tw = d.targetWidth, th = d.targetHeight, tf = d.targetFormat;
    else if (g_sfmSurfaceBound)
      tw = g_sfmSurface.Width, th = g_sfmSurface.Height, tf = g_sfmSurface.Format, samples = g_sfmSurface.MultiSampleType;
    uint32_t width = 0, height = 0;
    const bool colour = tf == D3DFMT_A32B32G32R32F || tf == D3DFMT_A16B16G16R16F || tf == D3DFMT_A8R8G8B8 ||
                        tf == D3DFMT_X8R8G8B8;
    const bool scene = tw && colour && tw != th && backBufferSize(width, height) && tw >= width && th >= height;
    const void *key = d.target ? d.target : static_cast<const void *>(g_renderTarget0);
    if (g_sfmTargets.size() < 64 || g_sfmTargets.count(key)) {
      auto &use = g_sfmTargets[key];
      use.width = tw, use.height = th, use.format = tf, use.samples = samples;
      use.texture = d.target != nullptr, use.taken = scene;
      ++use.draws;
    }
    if (scene) {
      d.mainTarget = true;
      ++g_sfmSceneDraws;
      d.target = nullptr;
      d.targetWidth = d.targetHeight = 0;
      d.targetFormat = {};
    }
  }
#endif
  d.texture0Target = g_texture0 && g_targetTextures.count(g_texture0) != 0;
  d.textures = reinterpret_cast<const void *const *>(g_textures);
  d.textureTargets = g_textureTargets;
  d.samplerStates = g_samplerStates;
  d.psConstantsI = g_psConstantsI;
  d.vsConstantsI = g_vsConstantsI;
  d.psBools = g_psBools;
  d.vsBools = g_vsBools;
  d.viewport = g_viewport;
#if defined(PROXY_GAME_SDK2013SP_X32)
  // HL2VR draws both eyes side by side into one target (_rt_two_eyes_0), whose
  // size its DXVK stand-in reports (src/hl2vr/dxvk_d3d9.cpp): the left eye's
  // half is the main view (the runtime makes the other eye from it), the right
  // eye's draws stay off target.
  if (!d.mainTarget && d.target && hl2vrLeftEye(d.targetWidth, d.targetHeight, g_viewport))
    d.mainTarget = true;
  // Its menus and HUD, drawn into its UI target: the UI (as drawn over the
  // window: a flat draw into a render-target texture is an effect's pass).
  if (!d.mainTarget && d.target && hl2vrUiTarget(d.target)) {
    d.mainTarget = true;
    d.target = nullptr;
  }
  {
    // HL2VR bring-up: draws per target size (2D: no depth test), said every
    // 600 draws' worth of frames.
    static std::map<uint64_t, std::array<uint32_t, 2>> counts;
    static uint32_t draws = 0;
    const uint64_t key = d.mainTarget && !d.target ? 0 : (uint64_t(d.targetWidth) << 32 | d.targetHeight);
    auto &c = counts[key];
    ++c[d.zEnable ? 0 : 1];
    if (++draws % 20000 == 0) {
      std::string text;
      for (const auto &[k, n] : counts) {
        char item[64];
        std::snprintf(item, sizeof(item), " %ux%u:%u/%u", uint32_t(k >> 32), uint32_t(k), n[0], n[1]);
        text += item;
      }
      diag::stage("HL2VR draws by target (3D/2D, 0x0 = back buffer):%s", text.c_str());
      counts.clear();
    }
  }
#endif
  d.scissor = g_scissor;
  d.scissorTest = g_renderStates[D3DRS_SCISSORTESTENABLE] != 0;
  d.forkCategories = g_renderStates[42]; // unused by D3D9; dxvk-remix fork category tag
  d.elements = elements;
  d.declaration = declaration;
  if (fixedFunction) {
    ++g_stats.fixedDraws;
    auto &f = ff::g_state;
    f.worlds = ff::g_worlds;
    f.view = ff::g_view;
    f.projection = ff::g_projection;
    f.textures = ff::g_textures;
    f.stages = ff::g_stages;
    f.renderStates = g_renderStates;
    f.fvf = ff::g_fvfLayout ? ff::g_fvf : 0;
    f.worldsSet = ff::g_worldsSet;
    f.worldDraw = ff::g_worldDraw;
    f.draw = ++ff::g_ffDraws;
    f.material = &ff::g_material;
    f.lights = ff::g_lights;
    f.lightsEnabled = ff::g_lightsEnabled;
    d.fixedFunction = &f;
  }
  // The shadow lock stays held while the mesh is built from the shadows.
  std::lock_guard<std::mutex> lock(g_shadowLock);
  for (int i = 0; i < 4; ++i) {
    auto it = g_streams[i].buffer ? g_shadows.find(g_streams[i].buffer) : g_shadows.end();
    if (it == g_shadows.end())
      continue;
    auto &s = d.streams[i];
    s.data = it->second.data.data();
    s.size = uint32_t(it->second.data.size());
    s.offset = g_streams[i].offset;
    s.stride = g_streams[i].stride;
    s.buffer = g_streams[i].buffer;
    s.version = it->second.version;
    s.dynamic = it->second.dynamic;
  }
  if (indexed) {
    auto it = g_indices ? g_shadows.find(g_indices) : g_shadows.end();
    if (it != g_shadows.end())
      d.indices = {it->second.data.data(), uint32_t(it->second.data.size()), it->second.is32, g_indices,
                   it->second.version, it->second.dynamic};
  }
  if (!fixedFunction && remix::isSkyDraw(d)) { // the capture replays the draw with its shader's constants
#if defined(PROXY_GAME_SDK2013SP_X32)
    // Half-Life 2 RTX's sky in HL2VR: a sky instance with its LDR face, as
    // that engine draws it, so its mod's replacement shows (hl2rtxSkyFace).
    // Still captured: the capture lights the Forward+ bake (no dome then).
    remix::drawHl2rtxSkyFace(d);
#endif
    return true;
  }
#if defined(PROXY_GAME_SDK2013SP_X32)
  // HL2VR's desktop mirror: an eye's image (a render target) drawn over the
  // back buffer. Taken as UI it covered the runtime's own view of the scene.
  if (g_renderTarget0 == g_backBuffer && d.texture0Target) {
    // The mirror: the eyes' or the UI's target drawn over the window.
    int w = 0, h = 0;
    const auto it = g_targetTextures.find(g_texture0);
    if (hl2vrEyeTarget(w, h) && it != g_targetTextures.end() &&
        ((it->second.width == uint32_t(w) && it->second.height == uint32_t(h)) || hl2vrUiTarget(g_texture0)))
      return false;
  }
#endif
  remix::onDraw(d);
  return false;
}

// --- 2D skybox capture -----------------------------------------------------
// GMod's 2D skybox (painted or textured) is drawn by its own shaders. Now
// and then (due) its draws (dynamic-buffer draws inside DrawWorldLists,
// remix::isSkyDraw) are rasterized again into six world-aligned cube faces
// around the camera, with the game's shaders and constants and only the
// matrix registers replaced; the faces are read back at the Presents after
// it, one a frame, and become the Remix dome (remix::setSkyFaces) when they
// differ from the one there is.
// The faces accumulate: they are cleared for a new map only, so a face the
// engine does not draw in some frame (it may skip those behind the camera)
// keeps what an earlier capture put there.
// A capture reads 6 * kFaceSize^2 * 4 bytes back (6 MiB) and, when the sky
// changed, resamples (on another thread) and uploads the dome, so captures are spaced: from
// kSkyInterval frames, doubling up to kSkyMaxInterval while the sky stays the
// same, and never costing more than 1 / kSkyCostFactor of the time. A sky
// texture not seen since the map began (a face coming into view) captures
// kSkyFreshInterval frames after the last capture; only the first
// kSkyFreshTextures count (a sky that binds no texture of its own would
// show whatever the draw before it left bound).
namespace skycap {
constexpr uint64_t kSkyInterval = 30, kSkyMaxInterval = 240, kSkyCostFactor = 50, kSkyFreshInterval = 4;
constexpr size_t kSkyFreshTextures = 12;
constexpr UINT kLightScaleRegister = 30; // PSREG_LIGHT_SCALE: the tone mapping scale
struct Faces {
  IDirect3DDevice9 *device = nullptr;
  IDirect3DSurface9 *targets[6] = {}, *readback[6] = {};
  bool failed = false, captured = false;
  int reading = -1;                 // the face read back at this Present (-1: none)
  uint64_t readUs = 0;              // spent on the capture being read
  bool reset = true;                // the targets hold nothing of this map's sky
  uint32_t epoch = 0;               // remix::skyEpoch() the faces belong to
  uint64_t captureFrame = ~0ull, lastCapture = 0, interval = kSkyInterval, notBeforeUs = 0;
  std::unordered_set<const void *> seen; // base textures captured since the reset
  std::vector<uint8_t> pixels[6];
} g;

void release() {
  for (int f = 0; f < 6; ++f) {
    if (g.targets[f])
      g.targets[f]->Release();
    if (g.readback[f])
      g.readback[f]->Release();
    g.targets[f] = g.readback[f] = nullptr;
  }
  g.device = nullptr;
  g.captured = false;
  g.reading = -1;
  g.reset = true; // new targets start undefined
}

bool ready(IDirect3DDevice9 *dev) {
  if (g.device == dev && g.targets[0])
    return true;
  if (g.failed)
    return false;
  release();
  for (int f = 0; f < 6; ++f) {
    if (FAILED(dev->CreateRenderTarget(sky::kFaceSize, sky::kFaceSize, D3DFMT_A8R8G8B8, D3DMULTISAMPLE_NONE, 0, FALSE,
                                       &g.targets[f], nullptr)) ||
        FAILED(dev->CreateOffscreenPlainSurface(sky::kFaceSize, sky::kFaceSize, D3DFMT_A8R8G8B8, D3DPOOL_SYSTEMMEM,
                                                &g.readback[f], nullptr))) {
      release();
      g.failed = true;
      return false;
    }
  }
  g.device = dev;
  return true;
}

// Row-major 4x4, row vectors (D3DX): out = a * b.
void multiply(const float *a, const float *b, float *out) {
  for (int r = 0; r < 4; ++r)
    for (int c = 0; c < 4; ++c) {
      float v = 0;
      for (int k = 0; k < 4; ++k)
        v += a[r * 4 + k] * b[k * 4 + c];
      out[r * 4 + c] = v;
    }
}

bool invert(const float *m, float *out) {
  float a[4][8];
  for (int r = 0; r < 4; ++r)
    for (int c = 0; c < 8; ++c)
      a[r][c] = c < 4 ? m[r * 4 + c] : (c - 4 == r ? 1.f : 0.f);
  for (int c = 0; c < 4; ++c) {
    int pivot = c;
    for (int r = c + 1; r < 4; ++r)
      if (std::fabs(a[r][c]) > std::fabs(a[pivot][c]))
        pivot = r;
    if (std::fabs(a[pivot][c]) < 1e-12f)
      return false;
    for (int k = 0; k < 8; ++k)
      std::swap(a[c][k], a[pivot][k]);
    const float inv = 1 / a[c][c];
    for (int k = 0; k < 8; ++k)
      a[c][k] *= inv;
    for (int r = 0; r < 4; ++r)
      if (r != c && a[r][c] != 0) {
        const float f = a[r][c];
        for (int k = 0; k < 8; ++k)
          a[r][k] -= f * a[c][k];
      }
  }
  for (int r = 0; r < 4; ++r)
    for (int c = 0; c < 4; ++c)
      out[r * 4 + c] = a[r][c + 4];
  return true;
}

// Right-handed D3DX view * projection for a face around `eye` (90 degrees).
// D3D9 samples a pixel at its top-left corner in these terms: the half-pixel
// shift (x - w / size, y + w / size; w = -z) puts texel centres at
// half-integers, as the resampling assumes, so adjacent faces meet. Nothing
// is depth-tested: the planes only have to contain the sky geometry (a box
// of half-width zFar / sqrt(3) around the eye).
void faceViewProjection(int face, const float eye[3], float *out) {
  float right[3], up[3], forward[3];
  sky::faceBasis(face, right, up, forward);
  float view[16] = {};
  for (int i = 0; i < 3; ++i) {
    view[i * 4 + 0] = right[i];
    view[i * 4 + 1] = up[i];
    view[i * 4 + 2] = -forward[i];
  }
  for (int c = 0; c < 3; ++c)
    view[12 + c] = -(eye[0] * view[c] + eye[1] * view[4 + c] + eye[2] * view[8 + c]);
  view[15] = 1;
  constexpr float n = 0.5f, f = 1e6f, h = 1.0f / sky::kFaceSize;
  const float projection[16] = {1, 0, 0, 0, 0, 1, 0, 0, h, -h, f / (n - f), -1, 0, 0, n * f / (n - f), 0};
  multiply(view, projection, out);
}

// Register block (c[k] = column k of the row-vector matrix) <-> matrix.
void fromRegisters(const float *regs, float *m) {
  for (int k = 0; k < 4; ++k)
    for (int j = 0; j < 4; ++j)
      m[j * 4 + k] = regs[k * 4 + j];
}
void toRegisters(const float *m, float *regs) {
  for (int k = 0; k < 4; ++k)
    for (int j = 0; j < 4; ++j)
      regs[k * 4 + j] = m[j * 4 + k];
}

// `fresh`: the draw's base texture was not captured since the reset.
bool due(bool fresh) {
  if (g.captureFrame == g_d3dFrame || g.reset)
    return true; // the frame's other sky draws; a new map
  if (fresh && g_d3dFrame - g.lastCapture >= kSkyFreshInterval)
    return true; // a new face
  return g_d3dFrame - g.lastCapture >= g.interval && nowUs() >= g.notBeforeUs;
}

void capture(IDirect3DDevice9 *dev, D3DPRIMITIVETYPE type, INT baseVertex, UINT minIndex, UINT numVertices,
             UINT startIndex, UINT primCount) {
  ++g_stats.skyDraws;
  if (g.epoch != remix::skyEpoch()) {
    // Another map: its sky starts from cleared faces, captured at once.
    g.epoch = remix::skyEpoch();
    g.reset = true;
    g.captured = false;
  }
  const bool fresh = g.seen.size() < kSkyFreshTextures && !g.seen.count(g_texture0);
  if (!due(fresh) || !ready(dev))
    return;
  float view[16], projection[16];
  if (!remix::viewMatrices(view, projection))
    return;
  float eye[3];
  for (int i = 0; i < 3; ++i)
    eye[i] = -(view[12] * view[i * 4] + view[13] * view[i * 4 + 1] + view[14] * view[i * 4 + 2]);
  float mvp[16], viewProj[16], inverseViewProj[16], model[16];
  fromRegisters(&g_vsConstants[4 * 4], mvp);
  fromRegisters(&g_vsConstants[8 * 4], viewProj);
  if (!invert(viewProj, inverseViewProj))
    return;
  multiply(mvp, inverseViewProj, model);

  float saved[8 * 4];
  std::memcpy(saved, &g_vsConstants[4 * 4], sizeof(saved));
  // HDR skies (Sky_HDR_DX9) scale their output by the engine's auto exposure
  // (c30: x linear, w gamma), which climbs over the first seconds of a dark
  // map (1 to 3 on Entropy : Zero 2's menu): the faces as the texture has
  // them, whatever the exposure, or each capture after the first is brighter.
  float savedLightScale[4];
  std::memcpy(savedLightScale, &g_psConstants[kLightScaleRegister * 4], sizeof(savedLightScale));
  if (kEz2) {
    const float neutral[4] = {1, savedLightScale[1], savedLightScale[2], 1};
    g_setPixelShaderConstantF(dev, kLightScaleRegister, neutral, 1);
  }
  IDirect3DSurface9 *oldTarget = nullptr, *oldDepth = nullptr;
  dev->GetRenderTarget(0, &oldTarget);
  dev->GetDepthStencilSurface(&oldDepth);
  D3DVIEWPORT9 oldViewport;
  dev->GetViewport(&oldViewport);
  // The view's clip planes (water, 3D skybox) do not apply to the faces.
  const DWORD zEnable = g_renderStates[D3DRS_ZENABLE], zWrite = g_renderStates[D3DRS_ZWRITEENABLE],
              scissor = g_renderStates[D3DRS_SCISSORTESTENABLE], clipPlanes = g_renderStates[D3DRS_CLIPPLANEENABLE];
  dev->SetDepthStencilSurface(nullptr);
  g_setRenderState(dev, D3DRS_ZENABLE, FALSE);
  g_setRenderState(dev, D3DRS_ZWRITEENABLE, FALSE);
  g_setRenderState(dev, D3DRS_SCISSORTESTENABLE, FALSE);
  if (clipPlanes)
    g_setRenderState(dev, D3DRS_CLIPPLANEENABLE, 0);
  ensureRealTexturesForD3D(dev);
  const D3DVIEWPORT9 faceViewport = {0, 0, sky::kFaceSize, sky::kFaceSize, 0, 1};
  for (int face = 0; face < 6; ++face) {
    g_setRenderTarget(dev, 0, g.targets[face]);
    dev->SetViewport(&faceViewport);
    if (g.reset)
      dev->Clear(0, nullptr, D3DCLEAR_TARGET, 0, 1, 0);
    float vp[16], m[16], regs[8 * 4];
    faceViewProjection(face, eye, vp);
    multiply(model, vp, m);
    toRegisters(m, regs);
    toRegisters(vp, regs + 16);
    g_setVertexShaderConstantF(dev, 4, regs, 8);
    g_drawIndexedPrimitive(dev, type, baseVertex, minIndex, numVertices, startIndex, primCount);
  }
  if (g.reset)
    g.seen.clear();
  g.reset = false;
  if (g.seen.size() < kSkyFreshTextures)
    g.seen.insert(g_texture0);
  g.captureFrame = g_d3dFrame;
  g.captured = true;
  g_setVertexShaderConstantF(dev, 4, saved, 8);
  if (kEz2)
    g_setPixelShaderConstantF(dev, kLightScaleRegister, savedLightScale, 1);
  g_setRenderTarget(dev, 0, oldTarget);
  dev->SetDepthStencilSurface(oldDepth);
  dev->SetViewport(&oldViewport);
  g_setRenderState(dev, D3DRS_ZENABLE, zEnable);
  g_setRenderState(dev, D3DRS_ZWRITEENABLE, zWrite);
  g_setRenderState(dev, D3DRS_SCISSORTESTENABLE, scissor);
  if (clipPlanes)
    g_setRenderState(dev, D3DRS_CLIPPLANEENABLE, clipPlanes);
  if (oldTarget)
    oldTarget->Release();
  if (oldDepth)
    oldDepth->Release();
}

// At Present: read the captured faces back and hand them to the dome. A
// readback waits for the GPU to have drawn the face and copies 1 MiB, so the
// faces are read one a frame, from the frame after the capture.
void finish(IDirect3DDevice9 *dev) {
  if (g.epoch != remix::skyEpoch())
    g.captured = false, g.reading = -1; // captured before the map changed
  if (g.device != dev)
    return;
  if (g.captured) {
    // This frame's capture: read from the next Present (again, if the faces
    // of the capture before it were still being read).
    g.captured = false;
    g.lastCapture = g_d3dFrame;
    g.reading = 0;
    g.readUs = 0;
    return;
  }
  if (g.reading < 0)
    return;
  const uint64_t t0 = nowUs();
  const int f = g.reading;
  // One sequential copy out of the locked surface; the dome reads the copy.
  D3DLOCKED_RECT locked;
  if (FAILED(g_getRenderTargetData(dev, g.targets[f], g.readback[f])) ||
      FAILED(g.readback[f]->LockRect(&locked, nullptr, D3DLOCK_READONLY))) {
    ++g_stats.skyFailures;
    g.reading = -1;
    return;
  }
  g.pixels[f].resize(size_t(sky::kFaceSize) * sky::kFaceSize * 4);
  for (UINT y = 0; y < sky::kFaceSize; ++y)
    std::memcpy(g.pixels[f].data() + size_t(y) * sky::kFaceSize * 4,
                static_cast<uint8_t *>(locked.pBits) + size_t(y) * locked.Pitch, sky::kFaceSize * 4);
  g.readback[f]->UnlockRect();
  const uint64_t t1 = nowUs();
  g_stats.usSkyReadback += t1 - t0;
  g.readUs += t1 - t0;
  if (++g.reading < 6)
    return;
  g.reading = -1;
  ++g_stats.skyCaptures;
  const uint8_t *pointers[6];
  for (int i = 0; i < 6; ++i)
    pointers[i] = g.pixels[i].data();
  remix::setSkyFaces(pointers);
  // An unchanged sky is looked at less and less often; one whose dome was
  // replaced since the last capture as often as its cost allows.
  const bool changed = remix::takeSkyChanged();
  g_stats.skyUpdates += changed;
  g.interval = changed ? kSkyInterval : std::min(g.interval * 2, kSkyMaxInterval);
  const uint64_t t2 = nowUs();
  g.readUs += t2 - t1;
  g_stats.usSky += g.readUs;
  g.notBeforeUs = t2 + g.readUs * kSkyCostFactor;
}
} // namespace skycap

void wantTargetContents(const void *texture, bool chained);

namespace targetread {
// Small enough to read back, in a format the output takes.
bool readable(const void *texture) {
  const auto target = g_targetTextures.find(texture);
  return target != g_targetTextures.end() && target->second.width <= kMaxSize && target->second.height <= kMaxSize &&
         (target->second.format == D3DFMT_A8R8G8B8 || target->second.format == D3DFMT_X8R8G8B8);
}

// A perspective draw, or one writing a bound depth buffer: the target holds a
// view of the scene, which the scene's own camera traces instead.
bool sceneDraw(IDirect3DDevice9 *dev) {
  if (remix::drawIsPerspective())
    return true;
  if (g_renderStates[D3DRS_ZENABLE] && g_renderStates[D3DRS_ZWRITEENABLE]) {
    // Writing depth: only with a depth buffer bound (a target made without
    // one has none, whatever the material's depth state).
    IDirect3DSurface9 *depth = nullptr;
    if (SUCCEEDED(dev->GetDepthStencilSurface(&depth)) && depth) {
      depth->Release();
      return true;
    }
  }
  return false;
}

// A 2D draw into a target nothing reads now (see Unread).
bool unreadDraw(IDirect3DDevice9 *dev) {
  const void *const texture = g_renderTargetTexture;
  if (!readable(texture))
    return false;
  auto it = g_unread.find(texture);
  if (it == g_unread.end()) {
    if (g_unread.size() >= kUnreadTargets)
      return false;
    it = g_unread.emplace(texture, Unread{}).first;
  }
  Unread &unread = it->second;
  if (unread.scene || unread.ignored)
    return false;
  if (sceneDraw(dev)) {
    unread.scene = true;
    unread.drawn = false;
    return false;
  }
  if (unread.last != g_d3dFrame) {
    unread.run = unread.last && g_d3dFrame - unread.last == 1 ? unread.run + 1 : 1;
    unread.last = g_d3dFrame;
    if (unread.run > kUnreadRunFrames) {
      unread.ignored = true;
      unread.drawn = false;
      return false;
    }
  }
  unread.drawn = true;
  ++g_draws;
  return true;
}

// The draw into the bound render-target texture is to be rasterized.
bool draw(IDirect3DDevice9 *dev) {
  auto it = g_live.find(g_renderTargetTexture);
  if (it != g_live.end() && it->second.scene)
    return false;
  if (it == g_live.end())
    return unreadDraw(dev);
  const Live &live = it->second;
  if (!(live.requested && g_d3dFrame - live.wanted <= kWantedFrames) &&
      !(live.chained && g_d3dFrame - live.sampled <= kChainFrames))
    return unreadDraw(dev);
  if (sceneDraw(dev)) {
    it->second.scene = true;
    return false;
  }
  it->second.dirty = true;
  ++g_draws;
  // The render-target textures this draw samples are wanted with it.
  for (uint32_t stage = 0, bits = g_textureTargets; bits; ++stage, bits >>= 1)
    if ((bits & 1) && g_textures[stage] != g_renderTargetTexture)
      wantTargetContents(g_textures[stage], true);
  return true;
}

// Reads the copy issued for `texture` and hands the image to the output.
void collect(const void *texture, Live &live) {
  if (!live.pending || !live.system)
    return;
  live.pending = false;
  const uint64_t t0 = nowUs();
  D3DLOCKED_RECT locked;
  if (FAILED(live.system->LockRect(&locked, nullptr, D3DLOCK_READONLY))) {
    ++g_failures;
    return;
  }
  remix::onTargetPixels(texture, live.width, live.height, live.format, static_cast<const uint8_t *>(locked.pBits),
                        uint32_t(locked.Pitch));
  live.system->UnlockRect();
  ++g_reads;
  g_collectUs += nowUs() - t0;
}

void read(IDirect3DDevice9 *dev, const void *texture, Live &live, IDirect3DSurface9 *surface);

// Render target 0 is about to leave `surface` (level 0 of the bound texture).
void leave(IDirect3DDevice9 *dev, IDirect3DSurface9 *surface) {
  const void *const texture = g_renderTargetTexture;
  auto it = g_live.find(texture);
  if (it == g_live.end() || !it->second.dirty || !surface)
    return;
  Live &live = it->second;
  live.dirty = false;
  // Read for the scene only: a target that is merely composed into another
  // is drawn, not read.
  if (live.scene || !(live.requested && g_d3dFrame - live.wanted <= kWantedFrames))
    return;
  read(dev, texture, live, surface);
}

// Copies level 0 of `texture` (`surface`) for reading in a later frame.
void read(IDirect3DDevice9 *dev, const void *texture, Live &live, IDirect3DSurface9 *surface) {
  static const bool defer = [] {
    char v[8] = {};
    return !(GetEnvironmentVariableA("OPENREMIX_PROXY_TARGET_READ_DEFER", v, sizeof(v)) && v[0] == '0');
  }();
  const TargetTexture &target = g_targetTextures[texture];
  // At most kReadSize on the longer side, the aspect kept.
  const uint32_t longer = std::max(target.width, target.height);
  const uint32_t width = longer <= kReadSize ? target.width : std::max(1u, target.width * kReadSize / longer);
  const uint32_t height = longer <= kReadSize ? target.height : std::max(1u, target.height * kReadSize / longer);
  // The image of an earlier frame first: its surface receives the new copy.
  // (A copy issued earlier in this frame is not waited for: the new one
  // replaces it.)
  if (live.pending && live.issued != g_d3dFrame)
    collect(texture, live);
  else if (live.pending)
    ++g_superseded;
  const uint64_t t0 = nowUs();
  const bool stretch = width != target.width || height != target.height;
  if (stretch && (width != g_width || height != g_height || target.format != g_format)) {
    if (g_small)
      g_small->Release();
    g_small = nullptr;
    g_width = g_height = 0;
    if (FAILED(dev->CreateRenderTarget(width, height, target.format, D3DMULTISAMPLE_NONE, 0, FALSE, &g_small,
                                       nullptr))) {
      g_small = nullptr;
      ++g_failures;
      return;
    }
    g_width = width, g_height = height, g_format = target.format;
  }
  if (!live.system || live.width != width || live.height != height || live.format != target.format) {
    drop(live);
    if (FAILED(dev->CreateOffscreenPlainSurface(width, height, target.format, D3DPOOL_SYSTEMMEM, &live.system,
                                                nullptr))) {
      live.system = nullptr;
      ++g_failures;
      return;
    }
    live.width = width, live.height = height, live.format = target.format;
  }
  IDirect3DSurface9 *source = surface;
  if (stretch) {
    if (FAILED(dev->StretchRect(surface, nullptr, g_small, nullptr, D3DTEXF_LINEAR))) {
      ++g_failures;
      return;
    }
    source = g_small;
  }
  if (FAILED(g_getRenderTargetData(dev, source, live.system))) {
    live.pending = false;
    ++g_failures;
    return;
  }
  live.pending = true;
  live.issued = g_d3dFrame;
  ++g_issues;
  if (defer) {
    // Nothing presents through D3D (see present): without this the copy
    // could stay queued until the lock, which would then wait as before.
    if (!g_flush && FAILED(dev->CreateQuery(D3DQUERYTYPE_EVENT, &g_flush)))
      g_flush = nullptr;
    if (g_flush && SUCCEEDED(g_flush->Issue(D3DISSUE_END)))
      g_flush->GetData(nullptr, 0, D3DGETDATA_FLUSH);
  }
  g_issueUs += nowUs() - t0;
  if (!defer)
    collect(texture, live);
}

// The frame ends: the images of targets that were not left again since the
// frame before (a screen that stopped changing still gets its last image).
void present(IDirect3DDevice9 *dev) {
  for (auto &[texture, live] : g_live)
    if (live.pending && live.issued != g_d3dFrame)
      collect(texture, live);
  // Targets first asked for this frame that were drawn before (Unread): their
  // contents now, read during the next frame.
  for (auto &[texture, live] : g_live) {
    if (!live.readNow)
      continue;
    live.readNow = false;
    if (live.scene || texture == g_renderTargetTexture)
      continue;
    IDirect3DSurface9 *surface = nullptr;
    auto *d3dTexture = static_cast<IDirect3DTexture9 *>(const_cast<void *>(texture));
    if (FAILED(d3dTexture->GetSurfaceLevel(0, &surface)) || !surface)
      continue;
    read(dev, texture, live, surface);
    surface->Release();
  }
}
} // namespace targetread

// Model views (remix_output.h): 3D the game draws for its 2D interface, which
// no camera of the scene sees. D3D rasterizes them, as the game draws them
// (its shaders, its lighting):
//  * into the back buffer (a model panel: cam.Start3D over a rectangle of
//    the screen inside a panel's Paint): the draws go to a target of the
//    viewport's size instead, with a depth buffer of its own, cleared at the
//    view's first draw of the frame. A spawn icon is one of these too: drawn
//    in a corner of the back buffer before the frame's scene, several times
//    on different colours, each copied into a texture (StretchRect) that the
//    game reads back; the copies are made from the view's image (copyOut). At Present its image is copied out, read
//    at the next Present and handed to the output, which shows it as a 2D
//    draw at the place in the frame's 2D order where the view began: a frame
//    late. The game's shaders write other things than opacity to alpha (depth
//    for soft particles), so alpha is not theirs: it is kept off while they
//    draw, and a pass over the target then writes 1 wherever depth was
//    written. With multisampling the resolve leaves colour times coverage.
//  * into a render-target texture (an addon's own icons, rendered with
//    cam.Start3D into a target of its own): every draw into it is
//    rasterized from then on. A target a world view is drawn into (its
//    "world_lists" marker) is never one.
// The tone mapping scale (c30) is neutral while they draw: the engine's auto
// exposure meters a back buffer nothing is drawn into.
// GMod only; OPENREMIX_PROXY_MODEL_VIEWS=0 turns it off (1: on elsewhere).
namespace modelview {
constexpr uint64_t kIdleFrames = 120;
constexpr size_t kTargets = 48, kTextures = 64, kWorldTextures = 256;
constexpr UINT kLightScale = 30; // PSREG_LIGHT_SCALE: x linear, w gamma
struct Target {
  uint32_t width = 0, height = 0;
  IDirect3DSurface9 *color = nullptr, *depth = nullptr, *resolved = nullptr, *system = nullptr;
  D3DVIEWPORT9 rect = {}; // where its view was drawn last
  uint64_t used = 0;      // g_d3dFrame of that
  uint64_t issued = 0;    // g_d3dFrame of the copy not yet read
  bool dirty = false, pending = false, image = false;
  // Drawn into since the game last copied the back buffer out; copied out
  // this frame (the game's own picture: not shown).
  bool uncopied = false, captured = false;
  // The game cleared the back buffer under its viewport since its last draw:
  // the next draw starts the view anew. keyed: it cleared the colour there,
  // which is the view's background then (opaque, as the game made it).
  bool restart = false, keyed = false;
  D3DCOLOR background = 0;
};
// The game's last clear of the back buffer: a view that starts under the
// same viewport in that frame starts from it.
struct {
  uint64_t frame = ~0ull;
  D3DVIEWPORT9 viewport = {};
  DWORD flags = 0;
  D3DCOLOR color = 0;
} g_cleared;
bool sameRect(const D3DVIEWPORT9 &a, const D3DVIEWPORT9 &b) {
  return a.X == b.X && a.Y == b.Y && a.Width == b.Width && a.Height == b.Height;
}
// A spawn icon is drawn several times in one frame, each time on another
// colour (the game works its transparency out from the differences): every
// clear starts the view again, on that colour.
void noteClear(DWORD flags, D3DCOLOR color) {
  g_cleared.frame = g_d3dFrame;
  g_cleared.viewport = g_viewport;
  g_cleared.flags = flags;
  g_cleared.color = color;
}
void begin(Target &t) {
  const bool cleared = g_cleared.frame == g_d3dFrame && sameRect(g_cleared.viewport, t.rect);
  t.keyed = cleared && (g_cleared.flags & D3DCLEAR_TARGET);
  t.background = t.keyed ? g_cleared.color : 0;
  t.restart = false;
  g_cleared.frame = ~0ull; // taken
}
std::vector<std::unique_ptr<Target>> g_targets;
IDirect3DPixelShader9 *g_cover = nullptr;
IDirect3DQuery9 *g_flush = nullptr;
D3DMULTISAMPLE_TYPE g_samples = D3DMULTISAMPLE_NONE;
bool g_samplesKnown = false;
// Render-target textures: those a world view was drawn into, and the model
// views' (by the frame of the last).
std::unordered_map<const void *, uint64_t> g_worldTextures, g_textures;
std::atomic<uint32_t> g_draws{0}, g_views{0}, g_textureDraws{0}, g_failures{0}, g_reads{0}, g_copies{0};
// ReadPixels calls by what was bound: the back buffer, a model view's
// texture, another render-target texture, another surface.
std::atomic<uint32_t> g_pixelReads[4] = {};

bool enabled() {
  static const bool on = [] {
    char v[8] = {};
    if (GetEnvironmentVariableA("OPENREMIX_PROXY_D3D_DRAWS", v, sizeof(v)) && v[0] == '1')
      return false; // D3D draws everything as it is
    if (GetEnvironmentVariableA("OPENREMIX_PROXY_MODEL_VIEWS", v, sizeof(v)))
      return v[0] != '0';
#ifdef PROXY_GAME_GMOD
    return true;
#else
    return false;
#endif
  }();
  return on;
}

uint64_t idOf(const Target &t) { return uint64_t(reinterpret_cast<uintptr_t>(&t)); }

void drop(Target &t) {
  for (IDirect3DSurface9 **surface : {&t.color, &t.depth, &t.resolved, &t.system}) {
    if (*surface)
      (*surface)->Release();
    *surface = nullptr;
  }
  if (t.image)
    remix::freeModelViewImage(idOf(t));
  t.image = t.pending = t.dirty = false;
}
void release() {
  for (auto &t : g_targets)
    drop(*t);
  g_targets.clear();
  if (g_cover)
    g_cover->Release();
  if (g_flush)
    g_flush->Release();
  g_cover = nullptr;
  g_flush = nullptr;
  g_samplesKnown = false;
}

// Four samples where the device has them for both surfaces.
D3DMULTISAMPLE_TYPE samples(IDirect3DDevice9 *dev) {
  if (g_samplesKnown)
    return g_samples;
  g_samplesKnown = true;
  g_samples = D3DMULTISAMPLE_NONE;
  IDirect3D9 *d3d = nullptr;
  D3DDEVICE_CREATION_PARAMETERS made = {};
  if (SUCCEEDED(dev->GetDirect3D(&d3d)) && d3d && SUCCEEDED(dev->GetCreationParameters(&made)) &&
      SUCCEEDED(d3d->CheckDeviceMultiSampleType(made.AdapterOrdinal, made.DeviceType, D3DFMT_A8R8G8B8, TRUE,
                                                D3DMULTISAMPLE_4_SAMPLES, nullptr)) &&
      SUCCEEDED(d3d->CheckDeviceMultiSampleType(made.AdapterOrdinal, made.DeviceType, D3DFMT_D24S8, TRUE,
                                                D3DMULTISAMPLE_4_SAMPLES, nullptr)))
    g_samples = D3DMULTISAMPLE_4_SAMPLES;
  if (d3d)
    d3d->Release();
  return g_samples;
}

bool create(IDirect3DDevice9 *dev, Target &t) {
  const D3DMULTISAMPLE_TYPE count = samples(dev);
  if (SUCCEEDED(dev->CreateRenderTarget(t.width, t.height, D3DFMT_A8R8G8B8, count, 0, FALSE, &t.color, nullptr)) &&
      SUCCEEDED(dev->CreateDepthStencilSurface(t.width, t.height, D3DFMT_D24S8, count, 0, TRUE, &t.depth, nullptr)) &&
      (count == D3DMULTISAMPLE_NONE ||
       SUCCEEDED(dev->CreateRenderTarget(t.width, t.height, D3DFMT_A8R8G8B8, D3DMULTISAMPLE_NONE, 0, FALSE,
                                         &t.resolved, nullptr))) &&
      SUCCEEDED(dev->CreateOffscreenPlainSurface(t.width, t.height, D3DFMT_A8R8G8B8, D3DPOOL_SYSTEMMEM, &t.system,
                                                 nullptr)))
    return true;
  ++g_failures;
  drop(t);
  return false;
}

// The target of the view being drawn (the viewport's rectangle): the one this
// frame's draws there went to already, else one of that size idle this frame
// (the one last drawn at that place first, so that a panel keeps its image
// while others of its size come and go). `fresh`: its first draw this frame.
Target *session(IDirect3DDevice9 *dev, bool &fresh) {
  const D3DVIEWPORT9 &vp = g_viewport;
  if (!vp.Width || !vp.Height || vp.Width > 8192 || vp.Height > 8192)
    return nullptr;
  Target *idle = nullptr;
  for (auto &t : g_targets) {
    if (t->width != vp.Width || t->height != vp.Height)
      continue;
    const bool here = t->rect.X == vp.X && t->rect.Y == vp.Y;
    if (t->used == g_d3dFrame) {
      if (here) {
        if (g_cleared.frame == g_d3dFrame && sameRect(g_cleared.viewport, t->rect)) {
          begin(*t);
          fresh = true;
        }
        return t.get();
      }
    } else if (!idle || (here && (idle->rect.X != vp.X || idle->rect.Y != vp.Y))) {
      idle = t.get();
    }
  }
  if (!idle) {
    if (g_targets.size() >= kTargets)
      return nullptr;
    auto made = std::make_unique<Target>();
    made->width = vp.Width, made->height = vp.Height;
    if (!create(dev, *made))
      return nullptr;
    idle = made.get();
    g_targets.push_back(std::move(made));
  }
  idle->used = g_d3dFrame;
  idle->rect = vp;
  idle->dirty = true;
  fresh = true;
  begin(*idle);
  ++g_views;
  if (idle->image)
    remix::drawModelViewImage(idOf(*idle), float(vp.X), float(vp.Y), float(vp.X + vp.Width), float(vp.Y + vp.Height));
  return idle;
}

// The viewport is part of the back buffer only (the scene's own views fill it).
bool partOfBackBuffer() {
  uint32_t width = 0, height = 0;
  return g_viewport.Width && backBufferSize(width, height) && (g_viewport.Width < width || g_viewport.Height < height);
}

struct NeutralLightScale {
  IDirect3DDevice9 *dev;
  explicit NeutralLightScale(IDirect3DDevice9 *device) : dev(device) {
    const float *scale = &g_psConstants[kLightScale * 4];
    const float neutral[4] = {1, scale[1], scale[2], 1};
    g_setPixelShaderConstantF(dev, kLightScale, neutral, 1);
  }
  ~NeutralLightScale() { g_setPixelShaderConstantF(dev, kLightScale, &g_psConstants[kLightScale * 4], 1); }
};

// A model view's draw into the back buffer: into its own target. False: not
// taken (no target to be had); the caller goes on as before.
bool draw(IDirect3DDevice9 *dev, D3DPRIMITIVETYPE type, INT baseVertex, UINT minIndex, UINT numVertices,
          UINT startIndex, UINT primCount) {
  bool fresh = false;
  Target *t = session(dev, fresh);
  if (!t)
    return false;
  ++g_draws;
  t->uncopied = true;
  IDirect3DSurface9 *oldDepth = nullptr;
  dev->GetDepthStencilSurface(&oldDepth);
  g_setRenderTarget(dev, 0, t->color);
  dev->SetDepthStencilSurface(t->depth);
  const D3DVIEWPORT9 viewport = {0, 0, t->width, t->height, g_viewport.MinZ, g_viewport.MaxZ};
  g_setViewport(dev, &viewport);
  const DWORD scissor = g_renderStates[D3DRS_SCISSORTESTENABLE], colorWrite = g_renderStates[D3DRS_COLORWRITEENABLE];
  if (fresh) {
    if (scissor) // a clear is clipped by it
      g_setRenderState(dev, D3DRS_SCISSORTESTENABLE, FALSE);
    g_clear(dev, 0, nullptr, D3DCLEAR_TARGET | D3DCLEAR_ZBUFFER | D3DCLEAR_STENCIL, t->background & 0xffffff, 1.0f, 0);
    if (scissor)
      g_setRenderState(dev, D3DRS_SCISSORTESTENABLE, TRUE);
  }
  // The scissor rectangle (a panel clipped by its parent), in the target.
  bool visible = true;
  if (scissor) {
    const LONG x = LONG(t->rect.X), y = LONG(t->rect.Y);
    const RECT r = {std::max<LONG>(g_scissor.left - x, 0), std::max<LONG>(g_scissor.top - y, 0),
                    std::min<LONG>(g_scissor.right - x, LONG(t->width)),
                    std::min<LONG>(g_scissor.bottom - y, LONG(t->height))};
    visible = r.right > r.left && r.bottom > r.top;
    if (visible)
      g_setScissorRect(dev, &r);
  }
  if (visible) {
    ensureRealTexturesForD3D(dev);
    g_setRenderState(dev, D3DRS_COLORWRITEENABLE, colorWrite & ~DWORD(D3DCOLORWRITEENABLE_ALPHA));
    {
      NeutralLightScale neutral(dev);
      g_drawIndexedPrimitive(dev, type, baseVertex, minIndex, numVertices, startIndex, primCount);
    }
    g_setRenderState(dev, D3DRS_COLORWRITEENABLE, colorWrite);
  }
  // (SetRenderTarget resets the viewport and the scissor rectangle.)
  g_setRenderTarget(dev, 0, g_renderTarget0);
  dev->SetDepthStencilSurface(oldDepth);
  if (oldDepth)
    oldDepth->Release();
  if (g_viewport.Width)
    g_setViewport(dev, &g_viewport);
  if (g_scissor.right > g_scissor.left)
    g_setScissorRect(dev, &g_scissor);
  return true;
}

// Alpha 1 wherever the view wrote depth (see above).
void cover(IDirect3DDevice9 *dev, Target &t) {
  if (!g_cover) {
    // ps_2_0: def c0, 1, 1, 1, 1; mov oC0, c0
    static const DWORD code[] = {0xffff0200, 0x05000051, 0xa00f0000, 0x3f800000, 0x3f800000, 0x3f800000,
                                 0x3f800000, 0x02000001, 0x800f0800, 0xa0e40000, 0x0000ffff};
    if (FAILED(g_createPixelShader(dev, code, &g_cover)) || !g_cover) {
      g_cover = nullptr;
      ++g_failures;
      return;
    }
  }
  IDirect3DStateBlock9 *saved = nullptr;
  if (FAILED(dev->CreateStateBlock(D3DSBT_ALL, &saved)) || !saved)
    return;
  IDirect3DSurface9 *oldDepth = nullptr;
  dev->GetDepthStencilSurface(&oldDepth);
  g_setRenderTarget(dev, 0, t.color);
  dev->SetDepthStencilSurface(t.depth);
  const D3DVIEWPORT9 viewport = {0, 0, t.width, t.height, 0, 1};
  g_setViewport(dev, &viewport);
  // Past the hooks: the state block restores the device, and their tracking
  // would not see that.
  g_setVertexShader(dev, nullptr);
  g_setPixelShader(dev, g_cover);
  g_setFVF ? g_setFVF(dev, D3DFVF_XYZRHW) : dev->SetFVF(D3DFVF_XYZRHW);
  static const std::pair<D3DRENDERSTATETYPE, DWORD> states[] = {
      {D3DRS_ZENABLE, D3DZB_TRUE}, {D3DRS_ZWRITEENABLE, FALSE},
      {D3DRS_COLORWRITEENABLE, D3DCOLORWRITEENABLE_ALPHA}, {D3DRS_CULLMODE, D3DCULL_NONE},
      {D3DRS_ALPHABLENDENABLE, FALSE}, {D3DRS_ALPHATESTENABLE, FALSE}, {D3DRS_STENCILENABLE, FALSE},
      {D3DRS_FOGENABLE, FALSE}, {D3DRS_CLIPPLANEENABLE, 0}, {D3DRS_DEPTHBIAS, 0}, {D3DRS_SLOPESCALEDEPTHBIAS, 0},
      {D3DRS_SCISSORTESTENABLE, FALSE}, {D3DRS_FILLMODE, D3DFILL_SOLID}, {D3DRS_SRGBWRITEENABLE, FALSE},
      {D3DRS_MULTISAMPLEANTIALIAS, TRUE}};
  for (auto [state, value] : states)
    g_setRenderState(dev, state, value);
  g_setRenderState(dev, D3DRS_ZFUNC, t.keyed ? D3DCMP_ALWAYS : D3DCMP_NOTEQUAL); // keyed: opaque all over
  // At the far plane, where a cleared depth buffer is: NOTEQUAL passes where
  // something was drawn.
  const float w = float(t.width) - .5f, h = float(t.height) - .5f;
  const float quad[4][4] = {{-.5f, -.5f, 1, 1}, {w, -.5f, 1, 1}, {-.5f, h, 1, 1}, {w, h, 1, 1}};
  g_drawPrimitiveUP(dev, D3DPT_TRIANGLESTRIP, 2, quad, sizeof(quad[0]));
  g_setRenderTarget(dev, 0, g_renderTarget0);
  dev->SetDepthStencilSurface(oldDepth);
  if (oldDepth)
    oldDepth->Release();
  saved->Apply();
  saved->Release();
}

// At Present: the images copied out at the Present before, then this frame's
// views copied out for the next.
void present(IDirect3DDevice9 *dev) {
  bool issued = false;
  for (auto it = g_targets.begin(); it != g_targets.end();) {
    Target &t = **it;
    if (t.pending && t.issued != g_d3dFrame) {
      t.pending = false;
      D3DLOCKED_RECT locked = {};
      if (SUCCEEDED(t.system->LockRect(&locked, nullptr, D3DLOCK_READONLY)) && locked.pBits) {
        t.image = remix::modelViewImage(idOf(t), t.width, t.height, static_cast<const uint8_t *>(locked.pBits),
                                        uint32_t(locked.Pitch), t.image);
        t.system->UnlockRect();
        ++g_reads;
      } else {
        ++g_failures;
      }
    }
    if (t.captured) {
      t.captured = t.dirty = false;
      if (t.image)
        remix::freeModelViewImage(idOf(t));
      t.image = false;
    }
    if (t.dirty) {
      t.dirty = false;
      cover(dev, t);
      IDirect3DSurface9 *source = t.color;
      if (t.resolved)
        source = SUCCEEDED(g_stretchRect(dev, t.color, nullptr, t.resolved, nullptr, D3DTEXF_NONE)) ? t.resolved
                                                                                                    : nullptr;
      if (source && SUCCEEDED(g_getRenderTargetData(dev, source, t.system))) {
        t.pending = true;
        t.issued = g_d3dFrame;
        issued = true;
      } else {
        ++g_failures;
      }
    }
    if (!t.pending && g_d3dFrame - t.used > kIdleFrames) {
      drop(t);
      it = g_targets.erase(it);
    } else {
      ++it;
    }
  }
  // Nothing presents through D3D (see present): the copies are submitted now,
  // so that the locks a frame later find them done.
  if (issued) {
    if (!g_flush && FAILED(dev->CreateQuery(D3DQUERYTYPE_EVENT, &g_flush)))
      g_flush = nullptr;
    if (g_flush && SUCCEEDED(g_flush->Issue(D3DISSUE_END)))
      g_flush->GetData(nullptr, 0, D3DGETDATA_FLUSH);
  }
}

void describe(IDirect3DSurface9 *surface, char *out, size_t size);
// The game copies `rect` of the back buffer (nullptr: all of it) into
// something of its own (`dst`): with this frame's model views there (colour
// times coverage, alpha the coverage). A rectangle inside one view is copied
// from that view's image itself, alpha and all (true: done, the game's copy
// is not made); otherwise the views are put into the back buffer first, where
// the game drew them (whose format may have no alpha).
bool copyOut(IDirect3DDevice9 *dev, const RECT *rect, IDirect3DSurface9 *dst, const RECT *dstRect,
             D3DTEXTUREFILTERTYPE filter) {
  for (auto &target : g_targets) {
    Target &t = *target;
    if (t.used != g_d3dFrame || (!t.uncopied && !t.captured))
      continue;
    const RECT place = {LONG(t.rect.X), LONG(t.rect.Y), LONG(t.rect.X + t.width), LONG(t.rect.Y + t.height)};
    if (rect && (rect->left >= place.right || rect->right <= place.left || rect->top >= place.bottom ||
                 rect->bottom <= place.top))
      continue;
    IDirect3DSurface9 *source = t.color;
    if (t.uncopied) {
      cover(dev, t);
      if (t.resolved && FAILED(g_stretchRect(dev, t.color, nullptr, t.resolved, nullptr, D3DTEXF_NONE))) {
        ++g_failures;
        continue;
      }
    }
    if (t.resolved)
      source = t.resolved;
    const bool first = t.uncopied;
    t.uncopied = false;
    t.captured = true;
    if (rect && rect->left >= place.left && rect->top >= place.top && rect->right <= place.right &&
        rect->bottom <= place.bottom) {
      const RECT inside = {rect->left - place.left, rect->top - place.top, rect->right - place.left,
                           rect->bottom - place.top};
      const HRESULT copied = g_stretchRect(dev, source, &inside, dst, dstRect, filter);
      if (tracing()) {
        char text[256];
        describe(dst, text, sizeof(text));
        D3DSURFACE_DESC back = {};
        g_backBuffer->GetDesc(&back);
        diag::stage("model views: copy out of a view %ux%u [%ld %ld %ld %ld] -> %s: HRESULT %08lx, filter %u, back buffer format %u",
                    t.width, t.height, inside.left, inside.top, inside.right, inside.bottom, text,
                    static_cast<unsigned long>(copied), unsigned(filter), unsigned(back.Format));
      }
      if (SUCCEEDED(copied)) {
        ++g_copies;
        return true;
      }
      ++g_failures;
    }
    if (first) {
      if (FAILED(g_stretchRect(dev, source, nullptr, g_backBuffer, &place, D3DTEXF_NONE)))
        ++g_failures;
      else
        ++g_copies;
    }
  }
  return false;
}

// The draw being issued goes into a model view's render-target texture (the
// bound one): one already, or one from now on.
bool textureDraw() {
  const void *const texture = g_renderTargetTexture;
  if (auto it = g_textures.find(texture); it != g_textures.end()) {
    it->second = g_d3dFrame;
    return true;
  }
  if (g_worldTextures.count(texture) || texture == g_nativeBound || g_nativeTargets.count(texture) ||
      g_textures.size() >= kTextures || !remix::modelView(true))
    return false;
  g_textures[texture] = g_d3dFrame;
  return true;
}
void forget(const void *texture) {
  g_worldTextures.erase(texture);
  g_textures.erase(texture);
}

bool tracing() {
  static const bool on = [] {
    char v[8] = {};
    return GetEnvironmentVariableA("OPENREMIX_PROXY_MODEL_VIEW_TRACE", v, sizeof(v)) && v[0] == '1';
  }();
  return on;
}
std::deque<std::pair<std::string, uint32_t>> g_trace;
uint32_t g_traceDumps = 0;
void trace(const char *fmt, ...) {
  char text[300];
  va_list args;
  va_start(args, fmt);
  vsnprintf(text, sizeof(text), fmt, args);
  va_end(args);
  if (!g_trace.empty() && g_trace.back().first == text) {
    ++g_trace.back().second;
    return;
  }
  g_trace.emplace_back(text, 1);
  if (g_trace.size() > 120)
    g_trace.pop_front();
}
void traceDump(const char *why) {
  if (g_traceDumps >= 6)
    return;
  ++g_traceDumps;
  diag::stage("model view trace (%s), frame %llu:", why, static_cast<unsigned long long>(g_d3dFrame));
  for (const auto &[text, count] : g_trace)
    diag::stage("   %s x%u", text.c_str(), count);
  g_trace.clear();
}

// Diagnostics (shaderapi_proxy_diag.log): one line per render target, the
// first time something of interest happens to it.
std::unordered_set<const void *> g_toldDraw, g_toldRead;
void describe(IDirect3DSurface9 *surface, char *out, size_t size) {
  D3DSURFACE_DESC desc = {};
  if (!surface || FAILED(surface->GetDesc(&desc))) {
    std::snprintf(out, size, "surface %p", static_cast<void *>(surface));
    return;
  }
  IDirect3DTexture9 *container = nullptr;
  if (SUCCEEDED(surface->GetContainer(IID_IDirect3DTexture9, reinterpret_cast<void **>(&container))) && container)
    container->Release();
  std::snprintf(out, size, "surface %p %ux%u format %u samples %u usage %lx, texture %p%s%s%s", static_cast<void *>(surface),
                desc.Width, desc.Height, unsigned(desc.Format), unsigned(desc.MultiSampleType), desc.Usage,
                static_cast<void *>(container), container && g_targetTextures.count(container) ? " (target)" : "",
                container && g_worldTextures.count(container) ? " (world views)" : "",
                container && g_textures.count(container) ? " (model views)" : "");
}
// A perspective draw outside world lists into something else than the back buffer.
void tellDraw() {
  if (g_toldDraw.size() >= 48 || g_toldDraw.count(g_renderTarget0) || remix::insideWorldLists() ||
      !remix::drawIsPerspective())
    return;
  g_toldDraw.insert(g_renderTarget0);
  char text[256];
  describe(g_renderTarget0, text, sizeof(text));
  diag::stage("model views: 3D draw outside world lists into %s | bound target texture %p, a model view: %d, frame %llu",
              text, g_renderTargetTexture, int(remix::modelView(true)), static_cast<unsigned long long>(g_d3dFrame));
}
// The game reads a render target back (GetRenderTargetData).
void noteRead(IDirect3DSurface9 *source) {
  IDirect3DTexture9 *container = nullptr;
  if (source && SUCCEEDED(source->GetContainer(IID_IDirect3DTexture9, reinterpret_cast<void **>(&container))) &&
      container)
    container->Release();
  if (g_toldRead.size() < 48 && g_toldRead.insert(source).second) {
    char text[256];
    describe(source, text, sizeof(text));
    diag::stage("model views: the game reads back %s%s | render target 0 is %p, frame %llu", text,
                source == g_backBuffer ? " (the back buffer)" : "", static_cast<void *>(g_renderTarget0),
                static_cast<unsigned long long>(g_d3dFrame));
  }
}
} // namespace modelview

HRESULT STDMETHODCALLTYPE getRenderTargetData(IDirect3DDevice9 *dev, IDirect3DSurface9 *source,
                                              IDirect3DSurface9 *destination) {
  if (remix::enabled())
    modelview::noteRead(source);
  if (modelview::tracing()) {
    modelview::trace("GetRenderTargetData %p -> %p", static_cast<void *>(source), static_cast<void *>(destination));
    if (source != g_backBuffer)
      modelview::traceDump("readback");
  }
  bool relSrc = false, relDst = false;
  IDirect3DSurface9 *rSrc = realizeVirtualSurface(dev, source, relSrc);
  IDirect3DSurface9 *rDst = realizeVirtualSurface(dev, destination, relDst);
  const HRESULT hr = (rSrc && rDst) ? g_getRenderTargetData(dev, rSrc, rDst) : D3DERR_INVALIDCALL;
  if (relSrc) rSrc->Release();
  if (relDst) rDst->Release();
  return hr;
}

void wantTargetContents(const void *texture, bool chained) {
  auto target = g_targetTextures.find(texture);
  if (target == g_targetTextures.end() || target->second.width > targetread::kMaxSize ||
      target->second.height > targetread::kMaxSize ||
      (target->second.format != D3DFMT_A8R8G8B8 && target->second.format != D3DFMT_X8R8G8B8))
    return;
  auto it = targetread::g_live.find(texture);
  if (it == targetread::g_live.end()) {
    if (targetread::g_live.size() >= 16)
      return;
    it = targetread::g_live.emplace(texture, targetread::Live{}).first;
  }
  if (chained) {
    it->second.chained = true;
    it->second.sampled = g_d3dFrame;
  } else {
    it->second.requested = true;
    it->second.wanted = g_d3dFrame;
  }
  // Drawn while nothing read it: what it holds now (targetread::present).
  if (auto unread = targetread::g_unread.find(texture); unread != targetread::g_unread.end()) {
    if (unread->second.drawn)
      it->second.readNow = true;
    unread->second = targetread::Unread{};
  }
}

HRESULT STDMETHODCALLTYPE drawIndexedPrimitive(IDirect3DDevice9 *dev, D3DPRIMITIVETYPE type, INT baseVertex,
                                               UINT minIndex, UINT numVertices, UINT startIndex, UINT primCount) {
  ++g_stats.dip;
  g_stats.dipPrims += primCount;
  if (remix::enabled()) {
    if (modelview::tracing())
      modelview::trace("draw into %p%s texture %p | perspective %d world lists %d model view %d/%d | viewport %lu %lu %lu %lu",
                       static_cast<void *>(g_renderTarget0), g_renderTarget0 == g_backBuffer ? " (back buffer)" : "",
                       g_renderTargetTexture, int(remix::drawIsPerspective()), int(remix::insideWorldLists()),
                       int(remix::modelView(false)), int(remix::modelView(true)), g_viewport.X, g_viewport.Y,
                       g_viewport.Width, g_viewport.Height);
    // Model views: rasterized by D3D, never the scene's.
    if (modelview::enabled()) {
      if (g_renderTargetTexture) {
        if (modelview::textureDraw()) {
          ++modelview::g_textureDraws;
          // Read for a 2D draw that shows it (requestModelViewTexture).
          if (auto live = targetread::g_live.find(g_renderTargetTexture); live != targetread::g_live.end()) {
            live->second.scene = false;
            live->second.dirty = true;
          }
          modelview::NeutralLightScale neutral(dev);
          ensureRealTexturesForD3D(dev);
          return g_drawIndexedPrimitive(dev, type, baseVertex, minIndex, numVertices, startIndex, primCount);
        }
      } else if (g_renderTarget0 == g_backBuffer && remix::modelView(modelview::partOfBackBuffer()) &&
                 modelview::draw(dev, type, baseVertex, minIndex, numVertices, startIndex, primCount)) {
        return D3D_OK;
      }
      if (g_renderTarget0 != g_backBuffer)
        modelview::tellDraw();
      else
        modelview::g_cleared.frame = ~0ull; // the clear was the scene's or the interface's own
    }
    // Before the draw is taken (hostpass's record asks paintedNative).
    const bool painted = g_renderTargetTexture && paintedDraw();
    if (captureDraw(type, baseVertex, minIndex, numVertices, startIndex, primCount))
      skycap::capture(dev, type, baseVertex, minIndex, numVertices, startIndex, primCount);
    // Phase 2b: Remix presents the frame, so D3D9 no longer rasterizes it.
    // OPENREMIX_PROXY_D3D_DRAWS=1 keeps the original rendering (hidden window).
    static const bool keep = [] {
      char v[8] = {};
      return GetEnvironmentVariableA("OPENREMIX_PROXY_D3D_DRAWS", v, sizeof(v)) && v[0] == '1';
    }();
    if (!keep && g_renderTargetTexture && nativeTarget(g_renderTargetTexture)) {
      ++g_nativeDraws;
      ensureRealTexturesForD3D(dev);
      return g_drawIndexedPrimitive(dev, type, baseVertex, minIndex, numVertices, startIndex, primCount);
    }
    if (!keep && painted) {
      ++g_paintedDraws;
      targetread::draw(dev); // its own accounting of the target; rasterized either way
      ensureRealTexturesForD3D(dev);
      return g_drawIndexedPrimitive(dev, type, baseVertex, minIndex, numVertices, startIndex, primCount);
    }
    if (!keep && g_renderTargetTexture && targetread::draw(dev)) {
      ensureRealTexturesForD3D(dev);
      return g_drawIndexedPrimitive(dev, type, baseVertex, minIndex, numVertices, startIndex, primCount);
    }
    if (!keep) {
      // D3D9 keeps only depth, for the game's occlusion queries (sun glow
      // pixel visibility): depth-writing opaque draws and the query draws
      // themselves are rasterized with color writes off.
      // OPENREMIX_PROXY_D3D_DEPTH=0 skips every draw.
      static const bool depth = [] {
        char v[8] = {};
        return !(GetEnvironmentVariableA("OPENREMIX_PROXY_D3D_DEPTH", v, sizeof(v)) && v[0] == '0');
      }();
      const bool query = !g_openOcclusion.empty();
      bool writesDepth = g_renderStates[D3DRS_ZENABLE] && g_renderStates[D3DRS_ZWRITEENABLE] &&
                         !g_renderStates[D3DRS_ALPHABLENDENABLE];
      // The occluders stand in for the world's and static props' draws.
      // Entities (props, NPCs, doors, the view model) still draw their depth:
      // without it a glow sprite's pixel-visibility query saw through them.
      if (writesDepth && !query && g_occluders.vb && g_occluders.device == dev && !g_occluders.failed &&
          bsp::active() && remix::drawOfWorldOrStaticProp())
        writesDepth = false;
      if (writesDepth && !query) {
        auto it = g_queryTargets.find(g_renderTarget0);
        writesDepth = it != g_queryTargets.end() && g_d3dFrame - it->second <= kQueryTargetFrames;
      }
      if (!depth || !(query || writesDepth))
        return D3D_OK;
      ++g_stats.depthDraws;
      if (g_renderStates[D3DRS_ALPHATESTENABLE])
        ensureRealTexturesForD3D(dev);
      const DWORD colorWrite = g_renderStates[D3DRS_COLORWRITEENABLE];
      if (colorWrite)
        g_setRenderState(dev, D3DRS_COLORWRITEENABLE, 0);
      const HRESULT hr = g_drawIndexedPrimitive(dev, type, baseVertex, minIndex, numVertices, startIndex, primCount);
      if (colorWrite)
        g_setRenderState(dev, D3DRS_COLORWRITEENABLE, colorWrite);
      return hr;
    }
  }
  ensureRealTexturesForD3D(dev);
  return g_drawIndexedPrimitive(dev, type, baseVertex, minIndex, numVertices, startIndex, primCount);
}

HRESULT STDMETHODCALLTYPE drawPrimitiveUP(IDirect3DDevice9 *dev, D3DPRIMITIVETYPE type, UINT count, const void *data,
                                          UINT stride) {
  ++g_stats.dpUP;
  if (modelview::tracing())
    modelview::trace("DrawPrimitiveUP into %p", static_cast<void *>(g_renderTarget0));
  if (g_renderTargetTexture)
    paintedDraw();
  ensureRealTexturesForD3D(dev);
  return g_drawPrimitiveUP(dev, type, count, data, stride);
}

HRESULT STDMETHODCALLTYPE drawIndexedPrimitiveUP(IDirect3DDevice9 *dev, D3DPRIMITIVETYPE type, UINT minIndex,
                                                 UINT numVertices, UINT primCount, const void *indices,
                                                 D3DFORMAT format, const void *vertices, UINT stride) {
  ++g_stats.dipUP;
  if (g_renderTargetTexture)
    paintedDraw();
  ensureRealTexturesForD3D(dev);
  return g_drawIndexedPrimitiveUP(dev, type, minIndex, numVertices, primCount, indices, format, vertices, stride);
}

void hookDevice(IDirect3DDevice9 *device) {
  if (g_present)
    return; // all devices share the vtable
  void **vt = vtableOf(device);
  hookSlot(vt, kReset, &reset, g_reset);
  hookSlot(vt, kPresent, &present, g_present);
  hookSlot(vt, kGetRenderTargetData, &getRenderTargetData, g_getRenderTargetData);
  hookSlot(vt, kCreateTexture, &createTexture, g_createTexture);
  if (kEz2)
    hookSlot(vt, kCreateVolumeTexture, &createVolumeTexture, g_createVolumeTexture);
  hookSlot(vt, kUpdateTexture, &updateTexture, g_updateTexture);
  hookSlot(vt, kUpdateSurface, &updateSurface, g_updateSurface);
  hookSlot(vt, kCreateVertexBuffer, &createVertexBuffer, g_createVertexBuffer);
  hookSlot(vt, kCreateIndexBuffer, &createIndexBuffer, g_createIndexBuffer);
  hookSlot(vt, kSetRenderTarget, &setRenderTarget, g_setRenderTarget);
  hookSlot(vt, kClear, &clear, g_clear);
  hookSlot(vt, kStretchRect, &stretchRect, g_stretchRect);
  hookSlot(vt, kSetViewport, &setViewport, g_setViewport);
  hookSlot(vt, kSetScissorRect, &setScissorRect, g_setScissorRect);
  hookSlot(vt, kSetSamplerState, &setSamplerState, g_setSamplerState);
  hookSlot(vt, kSetVertexShaderConstantI, &setVertexShaderConstantI, g_setVertexShaderConstantI);
  hookSlot(vt, kSetVertexShaderConstantB, &setVertexShaderConstantB, g_setVertexShaderConstantB);
  hookSlot(vt, kSetPixelShaderConstantI, &setPixelShaderConstantI, g_setPixelShaderConstantI);
  hookSlot(vt, kSetPixelShaderConstantB, &setPixelShaderConstantB, g_setPixelShaderConstantB);
  hookSlot(vt, kGetTexture, &getTexture, g_getTexture);
  hookSlot(vt, kSetTexture, &setTexture, g_setTexture);
  hookSlot(vt, kSetRenderState, &setRenderState, g_setRenderState);
  hookSlot(vt, kDrawPrimitive, &drawPrimitive, g_drawPrimitive);
  hookSlot(vt, kDrawIndexedPrimitive, &drawIndexedPrimitive, g_drawIndexedPrimitive);
  hookSlot(vt, kDrawPrimitiveUP, &drawPrimitiveUP, g_drawPrimitiveUP);
  hookSlot(vt, kDrawIndexedPrimitiveUP, &drawIndexedPrimitiveUP, g_drawIndexedPrimitiveUP);
  hookSlot(vt, kSetVertexDeclaration, &setVertexDeclaration, g_setVertexDeclaration);
  hookSlot(vt, kCreateVertexShader, &createVertexShader, g_createVertexShader);
  hookSlot(vt, kSetVertexShader, &setVertexShader, g_setVertexShader);
  hookSlot(vt, kCreatePixelShader, &createPixelShader, g_createPixelShader);
  hookSlot(vt, kSetPixelShader, &setPixelShader, g_setPixelShader);
  hookSlot(vt, kSetVertexShaderConstantF, &setVertexShaderConstantF, g_setVertexShaderConstantF);
  hookSlot(vt, kSetPixelShaderConstantF, &setPixelShaderConstantF, g_setPixelShaderConstantF);
  hookSlot(vt, kSetStreamSource, &setStreamSource, g_setStreamSource);
  hookSlot(vt, kSetIndices, &setIndices, g_setIndices);
  hookSlot(vt, kCreateQuery, &createQuery, g_createQuery);
  if (kEz2)
    hookSlot(vt, kSetFVF, &setFVF, g_setFVF);
  if (game::kFixedFunction) {
    hookSlot(vt, kSetTransform, &setTransform, g_setTransform);
    hookSlot(vt, kMultiplyTransform, &multiplyTransform, g_multiplyTransform);
    if (!kEz2)
      hookSlot(vt, kSetFVF, &setFVF, g_setFVF);
    hookSlot(vt, kSetTextureStageState, &setTextureStageState, g_setTextureStageState);
    hookSlot(vt, kSetMaterial, &setMaterial, g_setMaterial);
    hookSlot(vt, kSetLight, &setLight, g_setLight);
    hookSlot(vt, kLightEnable, &lightEnable, g_lightEnable);
  }
}

HRESULT STDMETHODCALLTYPE createDevice(IDirect3D9 *d3d, UINT adapter, D3DDEVTYPE type, HWND focus, DWORD flags,
                                       D3DPRESENT_PARAMETERS *pp, IDirect3DDevice9 **out) {
  remix::onCreateDevice(focus, pp);
  const HRESULT hr = g_createDevice(d3d, adapter, type, focus, flags, pp, out);
  if (FAILED(hr))
    diag::stage("D3D CreateDevice failed: HRESULT 0x%08lx, adapter %u, type %u, flags 0x%lx, "
                "size %ux%u, format %u, samples %u, swap %u, windowed %d, interval 0x%x",
                static_cast<unsigned long>(hr), adapter, unsigned(type), static_cast<unsigned long>(flags),
                pp ? pp->BackBufferWidth : 0, pp ? pp->BackBufferHeight : 0,
                pp ? unsigned(pp->BackBufferFormat) : 0, pp ? unsigned(pp->MultiSampleType) : 0,
                pp ? unsigned(pp->SwapEffect) : 0, pp ? int(pp->Windowed) : -1,
                pp ? pp->PresentationInterval : 0);
  if (SUCCEEDED(hr) && out && *out) {
    hookDevice(*out);
    refreshBackBuffer(*out);
    g_renderStates[D3DRS_COLORWRITEENABLE] = 0xf;
    g_renderStates[D3DRS_STENCILFUNC] = D3DCMP_ALWAYS;
    g_renderStates[D3DRS_STENCILPASS] = g_renderStates[D3DRS_STENCILFAIL] = g_renderStates[D3DRS_STENCILZFAIL] =
        D3DSTENCILOP_KEEP;
    g_renderStates[D3DRS_STENCILMASK] = g_renderStates[D3DRS_STENCILWRITEMASK] = 0xffffffff;
    g_renderStates[D3DRS_ZWRITEENABLE] = TRUE;
    g_renderStates[D3DRS_ZENABLE] = D3DZB_TRUE;
    g_renderStates[D3DRS_ZFUNC] = D3DCMP_LESSEQUAL;
    g_renderStates[D3DRS_SRCBLEND] = D3DBLEND_ONE;
    g_renderStates[D3DRS_DESTBLEND] = D3DBLEND_ZERO;
    g_renderStates[D3DRS_BLENDOP] = D3DBLENDOP_ADD;
    g_renderStates[D3DRS_SRCBLENDALPHA] = D3DBLEND_ONE;
    g_renderStates[D3DRS_DESTBLENDALPHA] = D3DBLEND_ZERO;
    g_renderStates[D3DRS_BLENDOPALPHA] = D3DBLENDOP_ADD;
    g_renderStates[D3DRS_ALPHAFUNC] = D3DCMP_ALWAYS;
    if (game::kFixedFunction)
      ff::reset();
    remix::onDeviceCreated(*out);
  }
  return hr;
}

#if defined(PROXY_GAME_SDK2013SP_X32)
HRESULT STDMETHODCALLTYPE createDeviceEx(IDirect3D9Ex *d3d, UINT adapter, D3DDEVTYPE type, HWND focus, DWORD flags,
                                         D3DPRESENT_PARAMETERS *pp, D3DDISPLAYMODEEX *fullscreenMode,
                                         IDirect3DDevice9Ex **out) {
  proxy::diag::stage("CreateDeviceEx called (hwnd %p, adapter %u, flags 0x%x)", focus, adapter, flags);
  remix::onCreateDevice(focus, pp);
  const HRESULT hr = g_createDeviceEx(d3d, adapter, type, focus, flags, pp, fullscreenMode, out);
  proxy::diag::stage("CreateDeviceEx -> hr 0x%08lX, device %p", hr, out ? static_cast<void *>(*out) : nullptr);
  if (SUCCEEDED(hr) && out && *out) {
    hookDevice(*out);
    refreshBackBuffer(*out);
    g_renderStates[D3DRS_COLORWRITEENABLE] = 0xf;
    g_renderStates[D3DRS_STENCILFUNC] = D3DCMP_ALWAYS;
    g_renderStates[D3DRS_STENCILPASS] = g_renderStates[D3DRS_STENCILFAIL] = g_renderStates[D3DRS_STENCILZFAIL] =
        D3DSTENCILOP_KEEP;
    g_renderStates[D3DRS_STENCILMASK] = g_renderStates[D3DRS_STENCILWRITEMASK] = 0xffffffff;
    g_renderStates[D3DRS_ZWRITEENABLE] = TRUE;
    g_renderStates[D3DRS_ZENABLE] = D3DZB_TRUE;
    g_renderStates[D3DRS_ZFUNC] = D3DCMP_LESSEQUAL;
    g_renderStates[D3DRS_SRCBLEND] = D3DBLEND_ONE;
    g_renderStates[D3DRS_DESTBLEND] = D3DBLEND_ZERO;
    g_renderStates[D3DRS_BLENDOP] = D3DBLENDOP_ADD;
    g_renderStates[D3DRS_SRCBLENDALPHA] = D3DBLEND_ONE;
    g_renderStates[D3DRS_DESTBLENDALPHA] = D3DBLEND_ZERO;
    g_renderStates[D3DRS_BLENDOPALPHA] = D3DBLENDOP_ADD;
    g_renderStates[D3DRS_ALPHAFUNC] = D3DCMP_ALWAYS;
    if (game::kFixedFunction)
      ff::reset();
    remix::onDeviceCreated(*out);
  }
  return hr;
}
#endif

IDirect3D9 *WINAPI direct3DCreate9(UINT sdk) {
  proxy::diag::stage("direct3DCreate9(sdk %u) called", sdk);
  IDirect3D9 *d3d = g_create(sdk);
  proxy::diag::stage("direct3DCreate9 -> %p", static_cast<void *>(d3d));
  if (d3d && !g_createDevice)
    hookSlot(vtableOf(d3d), kD3DCreateDevice, &createDevice, g_createDevice);
  return d3d;
}

#if defined(PROXY_GAME_SDK2013SP_X32)
HRESULT WINAPI direct3DCreate9Ex(UINT sdk, IDirect3D9Ex **out) {
  proxy::diag::stage("direct3DCreate9Ex(sdk %u) called", sdk);
  HRESULT hr = g_createEx(sdk, out);
  proxy::diag::stage("direct3DCreate9Ex -> hr 0x%08lX, pD3DEx %p", hr, out ? static_cast<void *>(*out) : nullptr);
  if (SUCCEEDED(hr) && out && *out) {
    if (!g_createDevice)
      hookSlot(vtableOf(*out), kD3DCreateDevice, &createDevice, g_createDevice);
    if (!g_createDeviceEx)
      hookSlot(vtableOf(*out), kD3DCreateDeviceEx, &createDeviceEx, g_createDeviceEx);
  }
  return hr;
}
#endif

// A shader API that loads d3d9.dll itself and asks for Direct3DCreate9 by
// name (TF2's x64 one: LoadLibraryA("d3d9.dll"), then GetProcAddress for
// Direct3DCreate9, or Direct3DCreate9Ex without -nod3d9ex) gets the hook from
// its GetProcAddress import. Entropy : Zero 2's asks for Direct3DCreate9Ex.
FARPROC WINAPI getProcAddress(HMODULE module, LPCSTR name) {
  const FARPROC found = g_getProcAddress(module, name);
  // By name only: an ordinal's value fits in the low word.
  if (found && reinterpret_cast<uintptr_t>(name) > 0xffff && std::strcmp(name, "Direct3DCreate9") == 0) {
    g_create = reinterpret_cast<CreateFn>(reinterpret_cast<void *>(found));
    return reinterpret_cast<FARPROC>(reinterpret_cast<void *>(&direct3DCreate9));
  }
#if defined(PROXY_GAME_SDK2013SP_X32)
  if (found && reinterpret_cast<uintptr_t>(name) > 0xffff && std::strcmp(name, "Direct3DCreate9Ex") == 0) {
    g_createEx = reinterpret_cast<CreateExFn>(reinterpret_cast<void *>(found));
    proxy::diag::stage("hooked GetProcAddress(Direct3DCreate9Ex)");
    return reinterpret_cast<FARPROC>(reinterpret_cast<void *>(&direct3DCreate9Ex));
  }
#endif
  return found;
}

// Rewrites `module`'s IAT entry for dll!name.
void *patchImport(HMODULE module, const char *dll, const char *name, void *hook) {
  auto *base = reinterpret_cast<uint8_t *>(module);
  auto *nt = reinterpret_cast<IMAGE_NT_HEADERS *>(base + reinterpret_cast<IMAGE_DOS_HEADER *>(base)->e_lfanew);
  const auto &dir = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT];
  for (auto *imp = reinterpret_cast<IMAGE_IMPORT_DESCRIPTOR *>(base + dir.VirtualAddress); imp->Name; ++imp) {
    if (_stricmp(reinterpret_cast<char *>(base + imp->Name), dll) != 0)
      continue;
    auto *names = reinterpret_cast<IMAGE_THUNK_DATA *>(base + imp->OriginalFirstThunk);
    auto *iat = reinterpret_cast<IMAGE_THUNK_DATA *>(base + imp->FirstThunk);
    for (; names->u1.AddressOfData; ++names, ++iat) {
      if (names->u1.Ordinal & IMAGE_ORDINAL_FLAG)
        continue;
      auto *byName = reinterpret_cast<IMAGE_IMPORT_BY_NAME *>(base + names->u1.AddressOfData);
      if (std::strcmp(reinterpret_cast<char *>(byName->Name), name) != 0)
        continue;
      DWORD old;
      VirtualProtect(&iat->u1.Function, sizeof(iat->u1.Function), PAGE_READWRITE, &old);
      void *previous = reinterpret_cast<void *>(iat->u1.Function);
      iat->u1.Function = reinterpret_cast<ULONG_PTR>(hook);
      VirtualProtect(&iat->u1.Function, sizeof(iat->u1.Function), old, &old);
      return previous;
    }
  }
  return nullptr;
}

} // namespace

void *patchModuleImport(HMODULE module, const char *dll, const char *name, void *hook) {
  return patchImport(module, dll, name, hook);
}

bool install(HMODULE module) {
  g_create = reinterpret_cast<CreateFn>(
      patchImport(module, "d3d9.dll", "Direct3DCreate9", reinterpret_cast<void *>(&direct3DCreate9)));
#if defined(PROXY_GAME_SDK2013SP_X32)
  // The shader API asks for Direct3DCreate9Ex by name at run time.
  g_getProcAddress = reinterpret_cast<GetProcAddressFn>(
      patchImport(module, "KERNEL32.dll", "GetProcAddress", reinterpret_cast<void *>(&getProcAddress)));
  return g_create != nullptr || g_getProcAddress != nullptr;
#else
  if (g_create)
    return true;
  g_getProcAddress = reinterpret_cast<GetProcAddressFn>(
      patchImport(module, "KERNEL32.dll", "GetProcAddress", reinterpret_cast<void *>(&getProcAddress)));
  return g_getProcAddress != nullptr;
#endif
}

#if defined(PROXY_GAME_SDK2013SP_X32)
// HL2VR: whether the eyes' target is bound (and its left eye's viewport).
bool hl2vrEyesBound(bool &left) {
  int w = 0, h = 0;
  if (!g_renderTargetTexture || !hl2vrEyeTarget(w, h))
    return false;
  const auto it = g_targetTextures.find(g_renderTargetTexture);
  if (it == g_targetTextures.end() || it->second.width != uint32_t(w) || it->second.height != uint32_t(h))
    return false;
  left = g_viewport.X < uint32_t(w) / 2;
  return true;
}
#endif
// The left eye's half of HL2VR's eyes' target stands for the back buffer (the
// main view's world is drawn there).
bool backBufferBound() {
  if (g_renderTarget0 == g_backBuffer)
    return true;
#if defined(PROXY_GAME_SDK2013SP_X32)
  bool left = false;
  if (hl2vrEyesBound(left))
    return left;
#endif
  return false;
}
bool backBufferSize(uint32_t &width, uint32_t &height) {
  D3DSURFACE_DESC desc = {};
  if (!g_backBuffer || FAILED(g_backBuffer->GetDesc(&desc)))
    return false;
  width = desc.Width;
  height = desc.Height;
  return true;
}
const void *boundTargetTexture() {
#if defined(PROXY_GAME_SDK2013SP_X32)
  // HL2VR's eyes are no screen camera's view (the right eye's is dropped).
  bool left = false;
  if (hl2vrEyesBound(left))
    return nullptr;
#endif
  return g_renderTargetTexture && g_targetTextures.count(g_renderTargetTexture) ? g_renderTargetTexture : nullptr;
}
bool targetTexture(const void *texture, uint32_t &width, uint32_t &height, uint32_t &format) {
  auto it = g_targetTextures.find(texture);
  if (it == g_targetTextures.end())
    return false;
  width = it->second.width;
  height = it->second.height;
  format = it->second.format;
  return true;
}
std::shared_ptr<const std::vector<uint32_t>> shaderCode(const void *shader) {
  std::lock_guard<std::mutex> lock(g_vertexProgramLock);
  auto it = g_shaderCode.find(shader);
  return it == g_shaderCode.end() ? nullptr : it->second;
}
void requestTargetContents(const void *texture) {
  noteSceneSample(texture);
  wantTargetContents(texture, false);
}
bool paintedContents(const void *texture, uint32_t &version) {
  const auto it = g_painted.find(texture);
  if (it == g_painted.end() || !it->second.valid)
    return false;
  version = it->second.version;
  return true;
}
bool paintedNative(const void *texture) {
  const auto it = g_painted.find(texture);
  // Every one whose contents are known: a replayed pass can be lost (the
  // runtime replays the host's latest list, and a list it never drew before
  // the next arrived is gone), which a target painted once never recovers
  // from (a mask baked at startup). OPENREMIX_PROXY_PAINTED_REPLAY=1: only
  // those that cannot be replayed (Painted::native).
  static const bool replay = [] {
    char v[8] = {};
    return GetEnvironmentVariableA("OPENREMIX_PROXY_PAINTED_REPLAY", v, sizeof(v)) && v[0] == '1';
  }();
  return it != g_painted.end() && it->second.valid && (it->second.native || !replay);
}
bool readPainted(const void *texture, uint32_t &width, uint32_t &height, std::vector<uint8_t> &pixels) {
  auto *object = const_cast<IDirect3DTexture9 *>(static_cast<const IDirect3DTexture9 *>(texture));
  IDirect3DSurface9 *level = nullptr, *copy = nullptr;
  IDirect3DDevice9 *device = nullptr;
  D3DSURFACE_DESC desc = {};
  bool read = false;
  if (SUCCEEDED(object->GetSurfaceLevel(0, &level)) && level && SUCCEEDED(level->GetDesc(&desc)) &&
      (desc.Format == D3DFMT_A8R8G8B8 || desc.Format == D3DFMT_X8R8G8B8) && SUCCEEDED(level->GetDevice(&device)) &&
      device &&
      SUCCEEDED(device->CreateOffscreenPlainSurface(desc.Width, desc.Height, desc.Format, D3DPOOL_SYSTEMMEM, &copy,
                                                    nullptr)) &&
      copy && SUCCEEDED(g_getRenderTargetData(device, level, copy))) {
    D3DLOCKED_RECT locked = {};
    if (SUCCEEDED(copy->LockRect(&locked, nullptr, D3DLOCK_READONLY)) && locked.pBits) {
      width = desc.Width;
      height = desc.Height;
      pixels.resize(size_t(width) * height * 4);
      for (uint32_t y = 0; y < height; ++y)
        std::memcpy(pixels.data() + size_t(y) * width * 4,
                    static_cast<const uint8_t *>(locked.pBits) + size_t(y) * size_t(locked.Pitch), size_t(width) * 4);
      if (desc.Format == D3DFMT_X8R8G8B8)
        for (size_t i = 3; i < pixels.size(); i += 4)
          pixels[i] = 255;
      copy->UnlockRect();
      read = true;
    }
  }
  if (copy)
    copy->Release();
  if (device)
    device->Release();
  if (level)
    level->Release();
  return read;
}
void noteNativeView(bool nested) {
  if (!g_renderTargetTexture || !g_targetTextures.count(g_renderTargetTexture))
    return;
  if (nested) {
    g_nativeBound = g_renderTargetTexture;
    ++g_nativeViews;
    return;
  }
  if (g_nativeTargets.size() >= 64 && !g_nativeTargets.count(g_renderTargetTexture))
    return;
  g_nativeTargets[g_renderTargetTexture] = g_d3dFrame;
  ++g_nativeViews;
}
bool nativeTarget(const void *texture) {
  if (texture && texture == g_nativeBound)
    return true;
  const auto it = g_nativeTargets.find(texture);
  if (it == g_nativeTargets.end() || g_d3dFrame - it->second > kNativeFrames)
    return false;
  const auto sampled = g_sceneSampled.find(texture);
  return sampled == g_sceneSampled.end() || g_d3dFrame - sampled->second > kSceneSampleFrames;
}
void noteSceneSample(const void *texture) {
  if (g_targetTextures.count(texture))
    g_sceneSampled[texture] = g_d3dFrame;
}
void noteWorldView() {
  const void *const texture = g_renderTargetTexture;
  if (!texture)
    return;
  modelview::g_textures.erase(texture);
  if (modelview::g_worldTextures.size() < modelview::kWorldTextures || modelview::g_worldTextures.count(texture))
    modelview::g_worldTextures[texture] = g_d3dFrame;
}
void noteReadPixels() {
  const void *const texture = g_renderTargetTexture;
  if (!texture) {
    ++modelview::g_pixelReads[g_renderTarget0 == g_backBuffer ? 0 : 3];
    return;
  }
  ++modelview::g_pixelReads[modelview::g_textures.count(texture) ? 1 : 2];
}
bool requestModelViewTexture(const void *texture) {
  if (!modelview::g_textures.count(texture))
    return false;
  const auto before = targetread::g_live.find(texture);
  const bool wanted = before != targetread::g_live.end() && before->second.requested &&
                      g_d3dFrame - before->second.wanted <= targetread::kWantedFrames;
  wantTargetContents(texture, false);
  // Drawn before anything asked: what it holds now, at this frame's Present.
  if (!wanted)
    if (auto live = targetread::g_live.find(texture); live != targetread::g_live.end()) {
      live->second.scene = false;
      live->second.readNow = true;
    }
  return true;
}
uint32_t volumeVersion(const void *texture) {
  std::lock_guard<std::mutex> lock(g_volumeMutex);
  const auto it = g_volumeCopies.find(texture);
  return it == g_volumeCopies.end() ? 0 : it->second.version;
}
bool volumeCopy(const void *texture, uint32_t &width, uint32_t &height, uint32_t &depth, std::vector<uint8_t> &pixels) {
  std::lock_guard<std::mutex> lock(g_volumeMutex);
  const auto it = g_volumeCopies.find(texture);
  if (it == g_volumeCopies.end())
    return false;
  width = it->second.width;
  height = it->second.height;
  depth = it->second.depth;
  pixels = it->second.pixels;
  return true;
}

void dumpStatistics(FILE *out) {
  const uint32_t frames = g_stats.frames.exchange(0);
  const double f = frames ? frames : 1;
  if (queryProfiling())
    g_queryProfile.dump(out, f);
  fprintf(out, "== D3D9 per frame (%u frames): DIP %.1f (%.0f prims) DP %.1f DIPUP %.1f DPUP %.1f, depth DIP %.1f (occlusion queries %.1f: visible %.1f hidden %.1f; occluder passes %.1f, whose view was not the last draw's %.1f, depth clears after one %.1f)\n",
          frames, g_stats.dip.exchange(0) / f, g_stats.dipPrims.exchange(0) / f, g_stats.dp.exchange(0) / f,
          g_stats.dipUP.exchange(0) / f, g_stats.dpUP.exchange(0) / f, g_stats.depthDraws.exchange(0) / f, g_stats.occlusionQueries.exchange(0) / f,
          g_stats.queriesVisible.exchange(0) / f, g_stats.queriesHidden.exchange(0) / f, g_stats.occluderDraws.exchange(0) / f,
          g_stats.occluderViewChanged.exchange(0) / f, g_stats.occluderClears.exchange(0) / f);
  fprintf(out, "   ms/frame in D3D9: Present %.2f, buffer Lock %.2f\n", g_stats.usPresent.exchange(0) / f / 1000,
          g_stats.usLock.exchange(0) / f / 1000);
  fprintf(out, "   buffer shadow copies per frame: %.1f (%.2f MiB, %.2f ms), whole-buffer locks %.1f\n",
          g_stats.shadowCopies.exchange(0) / f, g_stats.shadowBytes.exchange(0) / f / 1048576.0,
          g_stats.usShadow.exchange(0) / f / 1000, g_stats.wholeLocks.exchange(0) / f);
  {
    std::lock_guard<std::mutex> lock(g_shadowLock);
    for (auto &[key, c] : g_copyClasses)
      fprintf(out, "     usage 0x%x pool %u lock 0x%x: %.1f copies %.3f MiB %.2f ms (%.0f MB/s)\n",
              unsigned(key >> 32), unsigned((key >> 24) & 0xff), unsigned(key & 0xffffff), c.copies / f,
              c.bytes / f / 1048576.0, c.us / f / 1000, c.us ? c.bytes / double(c.us) : 0.0);
    g_copyClasses.clear();
  }
  {
    // The 2D sky capture (skycap), over the interval: no draws = the engine
    // drew no 2D sky (or its draws are not recognized: remix::isSkyDraw).
    const uint32_t captures = g_stats.skyCaptures.exchange(0);
    const double c = captures ? captures : 1;
    fprintf(out, "   2D sky: draws %.2f per frame; captures %u (dome updates %u, failed readbacks %u), %.1f ms each (readback of %u^2 x 6: %.1f ms)\n",
            g_stats.skyDraws.exchange(0) / f, captures, g_stats.skyUpdates.exchange(0), g_stats.skyFailures.exchange(0),
            g_stats.usSky.exchange(0) / c / 1000, sky::kFaceSize, g_stats.usSkyReadback.exchange(0) / c / 1000);
  }
  {
    const uint32_t reads = targetread::g_reads.exchange(0), issues = targetread::g_issues.exchange(0);
    size_t scene = 0;
    for (const auto &[texture, live] : targetread::g_live)
      scene += live.scene;
    // issue: StretchRect, GetRenderTargetData and the flush, when the target
    // is left; lock: LockRect and the copy out, a frame later.
    fprintf(out, "   render-target contents: %zu textures sampled by the scene (%zu scene views, left alone); 2D draws "
                 "rasterized %.2f per frame, readbacks issued %.2f and read %.2f per frame (replaced unread %u), "
                 "issue %.2f ms + lock %.2f ms each, failed %u\n",
            targetread::g_live.size(), scene, targetread::g_draws.exchange(0) / f, issues / f, reads / f,
            targetread::g_superseded.exchange(0), targetread::g_issueUs.exchange(0) / (issues ? issues : 1) / 1000.0,
            targetread::g_collectUs.exchange(0) / (reads ? reads : 1) / 1000.0, targetread::g_failures.exchange(0));
  }
  {
    size_t valid = 0, native = 0;
    for (const auto &[texture, painted] : g_painted) {
      valid += painted.valid;
      native += painted.valid && painted.native;
    }
    fprintf(out, "   painted render targets (2D draws only, rasterized by D3D): %zu, %zu with contents known (taken from D3D), %zu that "
                 "could not be replayed (cleared in parts, or many draws a frame); draws %.1f per frame\n",
            g_painted.size(), valid, native, g_paintedDraws.exchange(0) / f);
  }
  fprintf(out, "   model views rasterized by D3D%s: on the back buffer %.2f views and %.1f draws per frame, %zu targets "
               "(%s), %.2f images read per frame; into render-target textures %.1f draws per frame, %zu textures; "
               "%u failures, %u put into the back buffer for the game's own copies | ReadPixels of the back buffer %u, a model view's texture %u, another texture %u, "
               "another surface %u\n",
          modelview::enabled() ? "" : " (off)", modelview::g_views.exchange(0) / f, modelview::g_draws.exchange(0) / f,
          modelview::g_targets.size(), modelview::g_samples ? "4 samples" : "1 sample",
          modelview::g_reads.exchange(0) / f, modelview::g_textureDraws.exchange(0) / f, modelview::g_textures.size(),
          modelview::g_failures.exchange(0), modelview::g_copies.exchange(0), modelview::g_pixelReads[0].exchange(0),
          modelview::g_pixelReads[1].exchange(0), modelview::g_pixelReads[2].exchange(0),
          modelview::g_pixelReads[3].exchange(0));
  fprintf(out, "   addon render-target views rasterized by D3D (render.RenderView into a target not named _rt_...): "
               "%.2f views and %.1f draws per frame, %zu targets\n",
          g_nativeViews.exchange(0) / f, g_nativeDraws.exchange(0) / f, g_nativeTargets.size());
  fprintf(out, "   resource classes hooked (native D3D9 has several per interface, DXVK one): vertex buffers %u, index "
               "buffers %u, textures %u, texture surfaces %u, occlusion queries %u\n",
          g_vbClasses.classes(), g_ibClasses.classes(), g_textureClasses.classes(), g_surfaceClasses.classes(),
          g_queryClasses.classes());
  fprintf(out, "   RT changes %.1f, SetTexture %.1f, SetStreamSource %.1f, SetVSConstF %.1f\n",
          g_stats.rtChanges.exchange(0) / f, g_stats.textureBinds.exchange(0) / f, g_stats.streamSets.exchange(0) / f,
          g_stats.vsConstCalls.exchange(0) / f);
  if (game::kFixedFunction)
    fprintf(out, "   fixed function: DIP without a vertex shader %.1f (layout from SetFVF %.1f) | SetTransform %.1f, "
                 "SetFVF %.1f, SetTextureStageState %.1f, SetLight %.1f per frame; world matrices set since launch %u; "
                 "lights enabled now %08X\n",
            g_stats.fixedDraws.exchange(0) / f, g_stats.fvfDraws.exchange(0) / f, g_stats.setTransforms.exchange(0) / f,
            g_stats.setFVFs.exchange(0) / f, g_stats.stageStates.exchange(0) / f, g_stats.setLights.exchange(0) / f,
            ff::g_worldsSet, ff::g_lightsEnabled);
  {
    std::lock_guard<std::mutex> lock(g_vertexProgramLock);
    size_t runnable = 0, expanding = 0;
    for (const auto &[shader, program] : g_vertexPrograms)
      if (program) {
        runnable += vsprog::info(*program).supported;
        expanding += vsprog::info(*program).expands;
      }
    fprintf(out, "   vertex shaders decoded since launch %u; live %zu: %zu the proxy can run (the others skin), %zu "
                 "build their geometry (particles)\n",
            g_stats.vertexPrograms.load(), g_vertexPrograms.size(), runnable, expanding);
  }
  size_t shadowBytes = 0, shadowCount = 0;
  {
    std::lock_guard<std::mutex> lock(g_shadowLock);
    shadowCount = g_shadows.size();
    for (auto &[b, s] : g_shadows)
      shadowBytes += s.data.size();
  }
  {
    // 32-bit address space is the constraint that matters in the game process.
    MEMORYSTATUSEX mem = {};
    mem.dwLength = sizeof(mem);
    GlobalMemoryStatusEx(&mem);
    PROCESS_MEMORY_COUNTERS_EX pmc = {};
    pmc.cb = sizeof(pmc);
    K32GetProcessMemoryInfo(GetCurrentProcess(), reinterpret_cast<PROCESS_MEMORY_COUNTERS *>(&pmc), sizeof(pmc));
    fprintf(out, "   process memory: address space used %.0f of %.0f MiB, private %.0f MiB\n",
            (mem.ullTotalVirtual - mem.ullAvailVirtual) / 1048576.0, mem.ullTotalVirtual / 1048576.0,
            pmc.PrivateUsage / 1048576.0);
  }
  fprintf(out, "   buffer shadows: %zu buffers, %.1f MiB; partial texture locks %u\n", shadowCount,
          shadowBytes / 1048576.0, g_stats.partialTextureLocks.exchange(0));
  fprintf(out, "   virtual managed textures: %llu live (%.1f MiB CPU, %.1f MiB raw, %.1f MiB dropped), %llu realized on D3D9\n",
          static_cast<unsigned long long>(g_virtualTexCount.load(std::memory_order_relaxed)),
          g_virtualTexBytes.load(std::memory_order_relaxed) / 1048576.0,
          g_virtualTexRawBytes.load(std::memory_order_relaxed) / 1048576.0,
          g_virtualTexDroppedBytes.load(std::memory_order_relaxed) / 1048576.0,
          static_cast<unsigned long long>(g_virtualTexD3dRealized.load(std::memory_order_relaxed)));
  remix::dumpStatistics(out);
  hostpass::dumpStatistics(out);
}

bool readVirtualTextureChain(const void *texture, std::vector<uint8_t> &chain, uint32_t &mipLevels, bool &complete) {
  std::lock_guard<std::mutex> lock(g_virtualLock);
  auto it = g_virtualTextures.find(static_cast<const VirtualManagedTexture *>(texture));
  if (it == g_virtualTextures.end())
    return false;
  const VirtualManagedTexture *v = *it;
  if (v->mips.empty() || !v->mips[0].written || v->mips[0].dropped || v->mips[0].storedBytes() == 0)
    return false;
  bool all = true;
  size_t total = 0;
  for (const auto &m : v->mips) {
    if (!m.written || m.dropped || m.storedBytes() == 0) {
      all = false;
      break;
    }
    total += m.rawBytes();
  }
  if (v->levels > 1 && all) {
    chain.resize(total);
    size_t offset = 0;
    for (const auto &m : v->mips) {
      const size_t sz = m.rawBytes();
      if (!VirtualManagedTexture::decompressLevel(m, chain.data() + offset, sz)) {
        chain.clear();
        return false;
      }
      offset += sz;
    }
    mipLevels = v->levels;
    complete = true;
  } else {
    const size_t sz = v->mips[0].rawBytes();
    chain.resize(sz);
    if (!VirtualManagedTexture::decompressLevel(v->mips[0], chain.data(), sz)) {
      chain.clear();
      return false;
    }
    mipLevels = 1;
    complete = false;
  }
  return true;
}

bool readVirtualTextureLevel0(const void *texture, uint32_t &width, uint32_t &height, uint32_t &format,
                              std::vector<uint8_t> &out) {
  std::lock_guard<std::mutex> lock(g_virtualLock);
  auto it = g_virtualTextures.find(static_cast<const VirtualManagedTexture *>(texture));
  if (it == g_virtualTextures.end())
    return false;
  const VirtualManagedTexture *v = *it;
  if (v->mips.empty() || !v->mips[0].written)
    return false;
  const auto &m = v->mips[0];
  const size_t sz = m.rawBytes();
  if (!m.dropped && m.storedBytes() > 0) {
    out.resize(sz);
    if (!VirtualManagedTexture::decompressLevel(m, out.data(), sz)) {
      out.clear();
      return false;
    }
  } else if (v->realTex && (v->d3dSyncedMask & 1u)) {
    out.resize(sz);
    D3DLOCKED_RECT rlr = {};
    if (FAILED(v->realTex->LockRect(0, &rlr, nullptr, D3DLOCK_READONLY))) {
      out.clear();
      return false;
    }
    const auto *src = static_cast<const uint8_t *>(rlr.pBits);
    for (UINT r = 0; r < m.rows; ++r)
      std::memcpy(out.data() + size_t(r) * m.rowBytes, src + size_t(r) * rlr.Pitch, m.rowBytes);
    v->realTex->UnlockRect(0);
  } else {
    return false;
  }
  width = v->width;
  height = v->height;
  format = uint32_t(v->format);
  return true;
}

void onVirtualTextureUploaded(const void *texture) {
  std::lock_guard<std::mutex> lock(g_virtualLock);
  auto it = g_virtualTextures.find(static_cast<const VirtualManagedTexture *>(texture));
  if (it == g_virtualTextures.end())
    return;
  auto *v = const_cast<VirtualManagedTexture *>(*it);
  v->uploadedToRemix = true;
  // Always drop mip levels 1..N-1 once OpenRemix has taken the chain.
  for (UINT i = 1; i < v->levels; ++i)
    if (!v->mips[i].dropped && v->mips[i].storedBytes() > 0)
      VirtualManagedTexture::dropLevelLocked(v->mips[i]);
  // Drop level 0 too if D3D9 already holds a synced realTex copy (otherwise
  // keep LZ4-compressed level 0 so spawnmenu model views / UI still work).
  if (v->realTex && (v->d3dSyncedMask & 1u) && !v->mips[0].dropped && v->mips[0].storedBytes() > 0)
    VirtualManagedTexture::dropLevelLocked(v->mips[0]);
}

} // namespace proxy::d3d
