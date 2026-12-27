#pragma once
#include <cstdint>
#include <memory>
#include <vector>
#include <windows.h>

#include <cstdio>

// D3D9 interception below the original shader API: patches the original
// module's Direct3DCreate9 import and then vtable entries of the objects it
// creates. Every draw the game issues passes through here.
namespace proxy::d3d {

// Rewrites `module`'s import table entry for dll!name; returns what it held
// (nullptr when the module does not import it).
void *patchModuleImport(HMODULE module, const char *dll, const char *name, void *hook);

// Hooks `module`'s import of d3d9!Direct3DCreate9, or when it has none its
// GetProcAddress import (which then answers "Direct3DCreate9" with the hook).
// Call once, before the shader API creates its device.
bool install(HMODULE module);

// Whether render target 0 is the back buffer (render thread): the views the
// proxy takes draws from.
bool backBufferBound();
// The device's back buffer size. False before a device exists.
bool backBufferSize(uint32_t &width, uint32_t &height);
// The render-target texture render target 0 is (nullptr: the back buffer or
// another surface). Render thread.
const void *boundTargetTexture();
// The scene samples this render-target texture (a scope's lens showing an
// addon's 2D vignette): its 2D draws are rasterized by D3D and its contents
// read back (remix::onTargetPixels) while it stays wanted.
void requestTargetContents(const void *texture);
// Views an addon renders into a render target of its own (render.RenderView
// into a GetRenderTargetEx texture: a phone's camera feed, a photo read with
// render.Capture) are rasterized by D3D as the game draws them: what reads
// the target (2D draws composing a screen, a capture) wants its pixels, which
// the runtime does not make. noteNativeView: such a view starts on the bound
// render-target texture (the engine's "native_view" marker); `nested`: on a
// target of the engine's pushed inside such a view (its water refraction),
// rasterized while it stays bound. nativeTarget: draws into that texture are
// rasterized; false once the scene samples the texture itself (a monitor:
// the runtime traces what its camera sees, a screen camera).
// noteSceneSample: the scene does. Render thread.
void noteNativeView(bool nested);
// Painted render targets: a render-target texture (A8R8G8B8 or X8R8G8B8, up
// to 2048 a side) that received only 2D draws sampling no render target,
// clears and copies from such targets since its last whole clear. D3D
// rasterizes those, so it holds what the game painted (an addon's paint map,
// written a few texels at a time; a mask baked once at startup), whatever the
// host-pass setting was at the time. paintedContents: it does, with a number
// that changes with its contents. paintedNative: its passes are not replayed
// by the runtime at all, its contents are taken from D3D instead
// (readPainted, B8G8R8A8 rows): a target cleared a rectangle at a time (a
// replayed clear is the whole target's) or drawn into more than a frame's
// passes can carry. Render thread.
bool paintedContents(const void *texture, uint32_t &version);
bool paintedNative(const void *texture);
bool readPainted(const void *texture, uint32_t &width, uint32_t &height, std::vector<uint8_t> &pixels);
bool nativeTarget(const void *texture);
void noteSceneSample(const void *texture);
// Model views (remix_output.h) drawn into a render-target texture are
// rasterized by D3D. noteWorldView: a world view starts on the bound
// render-target texture (its "world_lists" marker): never a model view's.
// requestModelViewTexture: a 2D draw of the frame shows such a texture (an
// addon's icon drawn on the HUD): its contents are read back as the scene's
// targets are (requestTargetContents); false when it is not one. Render thread.
void noteWorldView();
// The game reads render target 0 back (IShaderAPI::ReadPixels): counted, by
// what was bound (statistics).
void noteReadPixels();
bool requestModelViewTexture(const void *texture);

// A render-target texture's size and D3DFORMAT (false: not one).
bool targetTexture(const void *texture, uint32_t &width, uint32_t &height, uint32_t &format);
// A shader object's D3D9 bytecode (nullptr: not seen at creation).
std::shared_ptr<const std::vector<uint32_t>> shaderCode(const void *shader);

// A volume texture's contents as the engine last wrote them (B8G8R8A8), for
// a default-pool volume that cannot be locked (Entropy : Zero 2 only). The
// version counts the writes (0: none seen).
uint32_t volumeVersion(const void *texture);
bool volumeCopy(const void *texture, uint32_t &width, uint32_t &height, uint32_t &depth, std::vector<uint8_t> &pixels);

// Reads a VirtualManagedTexture's mip chain (all written levels if complete,
// else level 0) for lazy OpenRemix CreateTexture realization.
bool readVirtualTextureChain(const void *texture, std::vector<uint8_t> &chain, uint32_t &mipLevels, bool &complete);
// Reads level 0 of a VirtualManagedTexture for UI texturePixels().
bool readVirtualTextureLevel0(const void *texture, uint32_t &width, uint32_t &height, uint32_t &format,
                              std::vector<uint8_t> &out);
// Called once OpenRemix CreateTexture has taken a VirtualManagedTexture's mip
// chain: releases mip levels 1..N-1 (and level 0 too if D3D9 already holds a
// synced realTex copy).
void onVirtualTextureUploaded(const void *texture);

// Writes per-interval draw statistics and resets the interval counters.
void dumpStatistics(FILE *out);

} // namespace proxy::d3d
