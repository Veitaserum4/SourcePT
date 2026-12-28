#pragma once
#include <windows.h>

#include <d3d9.h>

#include <cstdint>
#include <string>
#include <vector>
#include <cstdio>

// Converts the draws the original shader API issues into Remix API calls
// (through remix_bridge.dll) and presents them into the game window.
namespace proxy::engine_materials {
struct Shading;
}
namespace proxy::vsprog {
struct Program;
}
namespace proxy::remix {

struct VertexStream {
  const uint8_t *data = nullptr; // shadow copy of the vertex buffer (nullptr if unknown)
  uint32_t size = 0;
  uint32_t offset = 0;
  uint32_t stride = 0;
  const void *buffer = nullptr; // D3D buffer identity
  uint32_t version = 0;
  bool dynamic = false;          // D3DUSAGE_DYNAMIC: rewritten continuously
};

struct IndexStream {
  const uint8_t *data = nullptr;
  uint32_t size = 0;
  bool is32 = false;
  const void *buffer = nullptr;
  uint32_t version = 0;
  bool dynamic = false;
};

// D3D9's fixed-function state, as the D3D hooks track it where the game
// draws that way (game::kFixedFunction): what a draw with no vertex shader
// is transformed, blended and textured by. Matrices are D3D's (row-major
// D3DX, row vectors: p' = p M).
struct FixedFunction {
  const float (*worlds)[16] = nullptr;   // D3DTS_WORLDMATRIX(0..255); 0 is D3DTS_WORLD
  const float *view = nullptr, *projection = nullptr; // D3DTS_VIEW, D3DTS_PROJECTION
  const float (*textures)[16] = nullptr; // D3DTS_TEXTURE0..7
  const DWORD (*stages)[33] = nullptr;   // [stage 0..7][D3DTEXTURESTAGESTATETYPE]
  const DWORD *renderStates = nullptr;   // [D3DRENDERSTATETYPE], 256
  uint32_t fvf = 0;                      // the layout came from SetFVF (0: a vertex declaration)
  uint32_t worldsSet = 0;                // highest WORLDMATRIX index set since the device was made, + 1
  const uint32_t *worldDraw = nullptr;   // [n]: `draw` of the draw before which WORLDMATRIX(n) was last set (probe)
  uint32_t draw = 0;                     // this draw's number among the fixed-function draws
  // Diagnostics (the fixed-function probe): the material and lights.
  const D3DMATERIAL9 *material = nullptr;
  const D3DLIGHT9 *lights = nullptr; // indices 0..31
  uint32_t lightsEnabled = 0;        // bit n: LightEnable(n, TRUE)
};

// Everything a DrawIndexedPrimitive needs, gathered by the D3D hooks.
struct Draw {
  D3DPRIMITIVETYPE type;
  int baseVertex;
  uint32_t minIndex, numVertices, startIndex, primCount;
  VertexStream streams[4];
  IndexStream indices;
  const D3DVERTEXELEMENT9 *elements = nullptr; // terminated by D3DDECL_END
  const void *declaration = nullptr;
  const float *vsConstants = nullptr;          // 256 float4 registers
  const float *psConstants = nullptr;          // 224 float4 pixel shader registers
  const void *vertexShader = nullptr;          // IDirect3DVertexShader9 identity
  const void *pixelShader = nullptr;           // IDirect3DPixelShader9 identity
  const vsprog::Program *vertexProgram = nullptr; // it, decoded (nullptr: not seen at creation)
  const void *texture0 = nullptr;              // texture bound to sampler 0 (base texture)
  const void *texture1 = nullptr;              // texture bound to sampler 1 (Eyes shader: the iris)
  const void *stageTextures[8] = {};           // samplers 0-7 (diagnostics: the shader probe)
  bool mainTarget = false;                     // render target 0 is the back buffer
  uint32_t colorWrite = 0xf;                   // D3DRS_COLORWRITEENABLE
  bool blend = false;                          // D3DRS_ALPHABLENDENABLE
  bool srgbWrite = false;                      // D3DRS_SRGBWRITEENABLE
  uint32_t srcBlend = D3DBLEND_ONE, dstBlend = D3DBLEND_ZERO;
  uint32_t blendOp = D3DBLENDOP_ADD;
  bool separateAlpha = false;                  // D3DRS_SEPARATEALPHABLENDENABLE
  uint32_t srcBlendAlpha = D3DBLEND_ONE, dstBlendAlpha = D3DBLEND_ZERO, blendOpAlpha = D3DBLENDOP_ADD;
  bool alphaTest = false;
  uint32_t alphaRef = 0;
  uint32_t alphaFunc = D3DCMP_ALWAYS;
  bool depthBias = false;       // D3DRS_DEPTHBIAS / SLOPESCALEDEPTHBIAS set (decals, overlays)
  uint32_t cullMode = D3DCULL_CCW; // D3DRS_CULLMODE
  bool stencil = false;                 // D3DRS_STENCILENABLE
  uint32_t stencilFunc = D3DCMP_ALWAYS; // D3DRS_STENCILFUNC
  uint32_t stencilPass = D3DSTENCILOP_KEEP; // D3DRS_STENCILPASS
  bool depthTest = true;                // D3DRS_ZENABLE and ZFUNC != ALWAYS
  uint32_t stencilRef = 0, stencilMask = 0xffffffff, stencilWriteMask = 0xffffffff;
  uint32_t stencilFail = D3DSTENCILOP_KEEP, stencilZFail = D3DSTENCILOP_KEEP;
  uint32_t zFunc = D3DCMP_LESSEQUAL; // D3DRS_ZFUNC
  uint32_t fillMode = D3DFILL_SOLID;  // D3DRS_FILLMODE (the Wireframe shader: D3DFILL_WIREFRAME)
  bool zEnable = true, zWrite = true;
  // Render target 0 when it is a render-target texture (nullptr: the back
  // buffer or a plain surface), and whether sampler 0 holds such a texture.
  const void *target = nullptr;
  uint32_t targetWidth = 0, targetHeight = 0, targetFormat = 0;
  bool texture0Target = false;
  uint32_t forkCategories = 0; // dxvk-remix fork InstanceCategories (render state 42, set by l4d2-rtx)
  uint32_t categories = 0;     // REMIXAPI_INSTANCE_CATEGORY_BIT_* the proxy itself adds
  // For host passes (screen-space effects replayed by the runtime).
  const void *const *textures = nullptr;        // the 16 pixel samplers' textures
  uint32_t textureTargets = 0;                  // bit n: textures[n] is a render-target texture
  const DWORD (*samplerStates)[16] = nullptr;   // [sampler][D3DSAMPLERSTATETYPE]
  const int32_t *psConstantsI = nullptr;        // 16 int4 pixel shader registers
  const int32_t *vsConstantsI = nullptr;        // 16 int4 vertex shader registers
  uint32_t psBools = 0, vsBools = 0;            // 16 boolean registers each
  D3DVIEWPORT9 viewport = {};
  RECT scissor = {};
  bool scissorTest = false;
  // No vertex shader is bound, in a game that draws through the
  // fixed-function pipeline: its state (nullptr for shader draws, and in the
  // games that have none). onDraw converts such a draw into the shader draws'
  // terms (fixed_function.h) and sets `fixedFunctionConverted`.
  const FixedFunction *fixedFunction = nullptr;
  bool fixedFunctionConverted = false;
};

bool enabled();
// The directory the runtime reads USD mods from: OPENREMIX_PROXY_MODS (0:
// none), else rtx-remix\mods beside the game's executable. Empty: none, also
// when the ANSI code page the runtime takes it in cannot name it.
std::wstring modsDirectory();

// A texture's contents as the proxy keeps them (its CPU copy): size, the
// version its contents are at, whether the pixels are BGRA (else RGBA) and,
// when `pixels` is given, the pixels themselves, decoded. False: unknown.
bool texturePixels(const void *texture, uint32_t &width, uint32_t &height, uint32_t &version, bool &bgra,
                   std::vector<uint8_t> *pixels);

// The runtime's last presented frame as 8-bit BGRA (alpha 255), scaled to
// width x height: what the back buffer would hold, for the engine's
// screenshots. Read back once per presented frame and size. Null: the
// runtime cannot provide it.
const std::vector<uint8_t> *presentedImage(uint32_t width, uint32_t height);

// Called from IDirect3D9::CreateDevice. May redirect presentation to a hidden
// window; `gameWindow` receives Remix's output.
void onCreateDevice(HWND gameWindow, D3DPRESENT_PARAMETERS *pp);
void onDeviceCreated(IDirect3DDevice9 *device);
void onDraw(const Draw &draw);

// Texture contents: level 0 of a 2D texture was written (`pitch` = bytes per
// row, or per block row for BC formats; `levels`: the texture's mip count).
void onTextureUpload(const void *texture, uint32_t width, uint32_t height, D3DFORMAT format, const uint8_t *data,
                     uint32_t pitch, uint32_t levels);
// After onTextureUpload, of a texture whose pixels D3D keeps where they can be
// read again (the managed pool): the proxy's own copy of them, for the UI, is
// dropped and read back when something asks for it. Most textures are never
// drawn in 2D; their copies were 190 MiB of a 32-bit game's address space.
void onTextureReadable(const void *texture);
// A whole level above 0 was written (`width`, `height`: level 0's).
void onTextureLevel(const void *texture, uint32_t level, uint32_t width, uint32_t height, uint32_t levelWidth,
                    uint32_t levelHeight, D3DFORMAT format, const uint8_t *data, uint32_t pitch, uint32_t levels);
// A sub-rectangle of level 0 was written (`data` points at the rect's first row).
void onTexturePartialUpload(const void *texture, uint32_t width, uint32_t height, D3DFORMAT format, const RECT &rect,
                            const uint8_t *data, uint32_t pitch);
// UpdateTexture(src, dst): dst now shows src's contents.
void onTextureCopy(const void *source, const void *destination);
// Pre-allocates a CPU texture record for UI drawing so subsequent sub-rectangle
// updates (e.g. UpdateSurface) have a destination buffer ready.
void initCpuTexture(const void *texture, uint32_t width, uint32_t height, D3DFORMAT format);
// A system-memory texture over the caller's memory (D3D9Ex): its level 0 is
// read from there when it is copied (onTextureCopy).
void onUserMemoryTexture(const void *texture, uint32_t width, uint32_t height, D3DFORMAT format, const uint8_t *bits);
// UpdateSurface sub-rectangle copy (source surface to destination surface).
void onTextureSubCopy(const void *source, const void *destination, const RECT *srcRect, const POINT *dstPoint);
// A virtual D3DPOOL_MANAGED texture finished writing level 0 (whole): hashes
// in place and defers g_api.CreateTexture until the texture is actually used.
void onVirtualTextureLevel0(const void *texture, uint32_t width, uint32_t height, D3DFORMAT format, uint32_t levels,
                            uint8_t *data, size_t size);
// A virtual D3DPOOL_MANAGED texture finished writing a level above 0.
void onVirtualTextureLevel(const void *texture, uint32_t level);
// A virtual D3DPOOL_MANAGED texture received a partial write to level 0.
void onVirtualTexturePartial(const void *texture, uint32_t width, uint32_t height, D3DFORMAT format, const RECT &rect,
                             const uint8_t *fullData, size_t fullSize, const uint8_t *rectData, uint32_t pitch);
void onTextureReleased(const void *texture);
// IShaderAPI::Bind (engine_materials): the material now bound and its name.
void onMaterialBound(const engine_materials::Shading &shading, const char *material);
// Contents read back from a render-target texture the scene samples (32-bit,
// B8G8R8A8 rows). They rewrite the texture's image in place, at once (the
// runtime's dynamic texture: nothing is created); the first image of a
// texture makes its record after this frame's Present.
void onTargetPixels(const void *texture, uint32_t width, uint32_t height, D3DFORMAT format, const uint8_t *data,
                    uint32_t pitch);
// The draw being captured has a perspective projection (not 2D).
bool drawIsPerspective();
// Model views: 3D the game draws outside its scene, for the 2D interface (a
// model panel's cam.Start3D in a panel's Paint, a spawn icon rendered into a
// render target and read back). No camera of the scene sees them, so the
// runtime has nothing to show there: D3D rasterizes them (d3d_hooks.cpp).
// modelView: the draw being issued is one, by its matrices: perspective,
// outside any world lists, with a view of its own (not identity, a
// camera-space draw's) turned differently from every world view of the frame
// (the 3D skybox, the view model and Lua's cam.Start3D() in a scene hook keep
// the main view's rotation). In a frame with no world view yet it is one only
// if the frame before had none either (a menu without a map), or if it is
// `apart` from where the scene's own views go: into a render-target texture
// (those announce themselves, d3d::noteWorldView), or into a viewport that is
// part of the back buffer only (a spawn icon is drawn in a corner of it
// before the frame's scene, copied into a texture and read back). Render thread.
bool modelView(bool apart);
// The engine is inside DrawWorldLists (or a portal view's). Render thread.
bool insideWorldLists();
// A model view's image for the interface (B8G8R8A8 rows, colour times
// coverage, alpha the coverage), under `id`; `update`: one of that size is
// registered already. drawModelViewImage appends it to this frame's 2D draws,
// over the rectangle given in back-buffer pixels. Render thread.
bool modelViewImage(uint64_t id, uint32_t width, uint32_t height, const uint8_t *bgra, uint32_t pitch, bool update);
void freeModelViewImage(uint64_t id);
void drawModelViewImage(uint64_t id, float x0, float y0, float x1, float y1);
// Appends a quad of one colour (RGBA, as the engine has it: gamma values) over
// the whole screen to this frame's 2D draws. `modulate`: it multiplies the
// picture, by its colour as far as its alpha says, instead of covering it.
void drawScreenFade(const float color[4], bool modulate);
// The engine is drawing world lists (IVRenderView::DrawWorldLists: the
// world's surfaces) or static props, not entities (props, NPCs, doors...).
bool drawOfWorldOrStaticProp();
// The engine's current view times projection (its matrix stacks'; row
// vectors, as D3D's). False without the engine's interface.
bool currentViewProjection(float out[16]);
void onPresent();
#ifdef PROXY_GAME_SFM
void discardFrame(); // drops what was drawn since the last Present
void onTick();       // drops it and presents the held frame again
bool sfmShowIn(HWND target, HWND device); // whether a Present into `target` gets the runtime's frame
#endif
// The game is shutting its renderer down: stop OpenRemix while every thread
// is alive (exit-time teardown after ExitProcess hung on its workers).
void shutdown();

// IShaderAPI::SetLights(int count, const LightDesc_t *lights): the lights the
// game hands to models (including the map's directional sun).
void onSetLights(int count, const void *lights);
// IShaderDynamicAPI::LoadBoneMatrix (Garry's Mod): the bones a mounted
// Half-Life 2 RTX model's strips load in the model's order.
void onLoadBoneMatrix(int bone, const float *matrix);

// IShaderAPI::SetPIXMarker text starting "openremix:" (l4d2-rtx signals sent
// through IMatRenderContext::SetPIXMarker, so they stay ordered with the
// draws also when the material system queues rendering to its own thread):
//   world_lists 0|1, overlays 0|1  (engine draws the BSP world replaces)
//   body 0|1                       (the local player's first-person body)
//   map <name>                     (the map loading; empty when leaving)
// Returns whether the marker was one of these.
bool onMarker(const char *text);

// The skinning matrices of the model the engine is about to draw (3x4 rows,
// 12 floats a bone, in studio bone order: Half-Life 2 RTX's keys, game.h
// hl2rtxHashes): kept for its draws, which may come later on the material
// system's thread. Returns the ticket its "openremix:model <name> <ticket>"
// marker names (0: not kept).
uint32_t storeModelBones(const float *rows, uint32_t bones);

// Supplies the real shader API object for matrix queries (GetMatrix).
void setShaderApi(void *realShaderApi);

// The current view and projection (row-major D3DX), from the shader API.
bool viewMatrices(float view[16], float projection[16]);

// Whether a draw belongs to the 2D skybox (dynamic-buffer opaque draws inside
// IVRenderView::DrawWorldLists): captured by the D3D hooks, not submitted.
bool isSkyDraw(const Draw &draw);

// Half-Life 2 RTX's keys (game.h hl2rtxHashes) for a 2D sky face drawn with
// an HDR material (skybox/<sky>_hdr<face>, mat_hdr_level 2; the sky by the
// map's skyname, the face by where it lies: this engine names no material
// to the proxy): the texture of its LDR face, what Half-Life 2 RTX's engine draws and its mod and rtx.conf
// key, when rtx.conf lists that sky (one of its faces) as sky textures. Drawn
// as a sky instance with it, as there, the mod's replacement shows.
// Returns whether it drew the draw so; false for any other draw (captured
// into the dome as before).
bool drawHl2rtxSkyFace(Draw &draw);

// The 2D skybox as six BGRA faces (proxy::sky::faceBasis, kFaceSize square):
// becomes the dome light (environment and background). Returns whether the
// faces differed from the dome's (false: nothing was resampled or uploaded).
void setSkyFaces(const uint8_t *const faces[6]);
// A dome was made from faces given since the last call (the faces are
// compared and resampled on another thread, some frames after they are given).
bool takeSkyChanged();
// Counts the times the dome was dropped (a new map): faces captured before
// belong to another sky.
uint32_t skyEpoch();

void dumpStatistics(FILE *out);
// Around the statistics thread's whole dump (shaderapi_proxy_spikes.log says
// whether a slow frame fell within one).
void noteStatisticsDump(bool begin);
// The thread that presents and how long its current frame has run (ms since
// the last onPresent began); false before the first frame.
bool frameInProgress(unsigned long &thread, double &milliseconds);

} // namespace proxy::remix
