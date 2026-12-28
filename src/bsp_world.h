#pragma once
#include <array>
#include <cstdint>
#include <cstdio>
#include <memory>
#include <string>
#include <vector>

#define REMIX_ALLOW_X86
#include <remix/remix_c.h>
#include <remix/remix_bake_ext.h>

#include "engine_materials.h"

// The map's static world (world brushes and displacements of the BSP's world
// model), built once from the map file and submitted every frame as static
// instances. The engine's own world draws are then dropped (see
// openremix_proxy_world_lists): the whole map stays in the scene regardless
// of Source's visibility, and the per-frame capture cost goes away.
namespace proxy::bsp {

struct MaterialRef {
  remixapi_MaterialHandle handle = nullptr;
  std::shared_ptr<void> keep; // keeps the material (and its texture) alive
};
// The material the proxy made for an uploaded texture with this dxvk hash
// (null handle: not uploaded yet). emission (may be null): its unlit or self-
// illuminated variant, masked by the first uploaded texture among
// maskCandidates (null handle while none of them is).
// blend (may be null): a displacement's second texture as a sheet whose
// coverage the first uploaded of `candidates` modulates per texel
// (remixapi_MaterialBlendModulationEXT, with `transform` from the mesh's
// coordinates; null handle while none of them is uploaded).
struct BlendMask {
  std::string texture; // Source asset name for offline replay
  const std::vector<uint64_t> *candidates = nullptr;
  float transform[2][3] = {{1, 0, 0}, {0, 1, 0}};
};
using MaterialLookup = MaterialRef (*)(uint64_t textureHash, const engine_materials::Shading *emission,
                                       const std::vector<uint64_t> *maskCandidates, bool nearest,
                                       const BlendMask *blend);

// dxvk hashes a texture ("models/x/y", as materials name it) can be uploaded
// under: its largest mips, from the VTF file. Empty: no file, or a format the
// proxy does not upload. frame: of an animated texture (Source uploads each
// as its own texture). Render thread.
std::vector<uint64_t> textureCandidates(const std::string &name, uint32_t frame = 0);
// The water the eye is in (the map's leaves), as the runtime's camera medium:
// its colour (linear) and measurement distance. False: in air, or unknown.
// fogEnd (may be null): the water's fog end when it fades as Source's water
// fog does (remixapi_CameraMediumFogEXT), 0 when it absorbs.
bool waterAt(const float eye[3], float color[3], float &distance, float *fogEnd = nullptr);
// A texture's mean luminance as stored (0..1, gamma; its smallest mip), or
// -1 when its file is missing or in a format not read. Cached by name.
float textureLuminance(const std::string &name);
// A texture's mean colour and alpha as stored (0..1; sRGB values for colour
// textures), from its VTF. False for a missing file or a format not read.
bool textureMeanColor(const std::string &name, float rgba[4]);
// Whether a $selfillummask material's glow only stands in for ambient light: a
// mask of one value throughout and a dim $selfillumtint. Portal 2's container
// ride has every wall and piece of furniture so ("[0.025 0.025 0.025]" under a
// flat grey or white mask), against the black of an unlit model. A light has a
// mask that says where it is, or is bright. Such a surface is path traced as
// lit: its glow showed instead of the room's light (all of it, under a white
// mask), and every triangle of the moving container was a light.
bool ambientSelfIllumination(const std::string &mask, const float tint[3], float maskScale);
// A texture's largest mip (first frame) as RGBA8, R in the lowest byte, from
// its VTF. False for a missing file or a format not read.
bool textureRgba(const std::string &name, uint32_t &width, uint32_t &height, std::vector<uint8_t> &rgba);
// Every frame of an animated texture (one of a still one), each RGBA8.
bool textureRgbaFrames(const std::string &name, uint32_t &width, uint32_t &height,
                       std::vector<std::vector<uint8_t>> &frames);

// A "Subrect" material: the material whose texture it is a rectangle of, and
// the rectangle in that texture's coordinates (0 to 1). False: not one.
bool subRectMaterial(const std::string &name, std::string &page, float low[2], float high[2]);

// Loads `maps/<mapName>.bsp` from the search paths; an empty name unloads.
// Returns whether the map's world is now provided from the BSP. The host
// enables styled lights only when it can supply current engine lightstyles.
struct LoadOptions {
  bool lightStylesAvailable = false;
  bool decodeSkybox = false;
  bool freezeAnimation = false;
  bool operator==(const LoadOptions &other) const {
    return lightStylesAvailable == other.lightStylesAvailable &&
           decodeSkybox == other.decodeSkybox && freezeAnimation == other.freezeAnimation;
  }
};
bool load(const remixapi_Interface &api, const std::string &mapName, LoadOptions options = {});
// Where the last load's time went, by step (milliseconds), for the diagnostics log.
const std::string &loadTimings();
struct SkyboxFace {
  uint32_t width = 0, height = 0;
  std::vector<uint8_t> rgba;
  // HDR sky materials are decoded before interpolation; no display transform.
  std::vector<float> linearRgba;
};
struct SkyboxImages {
  std::string name, error;
  // Source world axes: +X, -X, +Y, -Y, +Z, -Z.
  std::array<SkyboxFace, 6> faces;
};
const SkyboxImages &skyboxImages();

// Offline replay uses the same Source search paths and VTF decoder as the game.
// Animated images are refused unless the diagnostic host explicitly requests
// a frozen frame-zero snapshot. This is not engine animation playback.
bool textureImage(const std::string &name, uint32_t &width, uint32_t &height,
                  std::vector<uint8_t> &rgba, std::string &error, bool freezeAnimation = false);
bool materialSource(uint64_t textureHash, std::string &baseTexture);
// Legacy XXH64 replacement key for the same upload bytes/mip as a current
// texture candidate. Offline hosts need this because decoded DDSs have new IDs.
uint64_t textureReplacementHash(const std::string &name, uint64_t sourceHash);
bool playerStart(float origin[3], float angles[3]);

// The BSP world is loaded: world draws are dropped.
bool active();
// The loaded map's name (lower case, no folder or extension); empty without one.
const std::string &mapName();
// The decals the map places (infodecal): where, and their material.
struct MapDecal {
  float origin[3] = {};
  std::string material;
};
const std::vector<MapDecal> &mapDecals();

// The BSP world draws the map's overlays: engine overlay draws are dropped.
bool overlaysActive();

// The next submit finds every material again (the lookup's answer changed:
// the tab's Materials options).
void refreshMaterials();

// Resolves materials, builds pending meshes and draws this frame's instances.
// eye: the main view's camera, for the detail props' distance cut (null:
// no cut).
void submit(MaterialLookup lookup, const float *eye = nullptr);

// Publish the complete retained BSP scene for load-time baking. Static map
// lights and the captured sky use ordinary handles. Stationary styled lights
// provide separate fully-on authored handles and live identities; never dlights/flashlights. The native runtime captures inputs once per map/material revision.
// Diagnostic hosts may override the probe domain; ordinary gameplay uses the full map.
void publishBakeScene(const std::vector<remixapi_LightHandle> &lights,
                      const std::vector<remixapi_BakeStyledLightEXT> &styled = {},
                      const std::array<float, 6> *probeBounds = nullptr);

// Whether a draw's model-to-world rows (3x4, as in vertex shader c58) place
// one of the map's static props, which the BSP world draws itself. eye: the
// view's camera; props the engine draws from inside the 3D skybox are left
// to it from then on.
// blended: the draw is (in the view of a path-traced skybox such a draw is
// the BSP world's only when the model has no part left to the engine).
bool isStaticProp(const float *modelRows, const float eye[3], bool blended = false);
// For the statistics, of a draw isStaticProp did not take: 0 no static prop
// placed within a unit of its origin, 1 one with its placement, 2 the same but
// taken for a prop of the 3D skybox, 3 one there with another rotation or
// scale.
int staticPropNear(const float *modelRows);

// Whether a triangle (model-space corners) lies on corners of the func_lod
// brushes the BSP world bakes: the engine's draw of one, which goes.
bool isBakedBrushEntity(const float *a, const float *b, const float *c);

// Brush entities (func_breakable, func_physbox, doors, ...): their opaque
// faces built from the BSP once per map and placed where the engine draws
// the entity, in place of the engine's own draws of those faces.
// takeBrushEntity (the thread that renders views): whether the BSP world
// draws this brush model (model_t's first face and face count) for this
// entity at origin/angles this frame; then the engine draws only its
// translucent faces. Thread-safe. place false (another view: a water
// reflection, a monitor's camera): taken when a main view placed the entity
// just before; the path tracer's own rays see it there.
bool takeBrushEntity(const void *entity, int firstFace, int numFaces, const float origin[3], const float angles[3],
                     bool place = true);
// A main view began (that thread): entities not drawn for a few views are
// hidden. Returns its number, which the caller sends through the render
// context ("openremix:brushes <number>"): with queued rendering
// (mat_queue_mode 2) that thread is a frame ahead of the one that draws, and
// the marker says how far the draws have come (brushViewReached, render
// thread). Entities are placed as of there, where the frame's camera is.
uint32_t brushViewBegan();
void brushViewReached(uint32_t view);

// A static light of the map, in the engine's LightDesc_t terms (type 1 point,
// 2 directional, 3 spot, internal 4 surface; color in Source intensity units).
struct Light {
  int type = 0;
  float color[3] = {}, position[3] = {}, direction[3] = {};
  // Where the map compiled it (the engine passes it to models from there);
  // position differs when the light was moved out of a prop (unsealLights).
  float sourcePosition[3] = {};
  float attenuation[3] = {}; // constant, linear, quadratic
  float thetaDot = 0, phiDot = 0; // spot inner and outer cone cosines
  float forwardCutoff = 0; // compiled cutoff for point/spot lights
  uint64_t hash = 0;
  int style = 0; // lightstyle scaling the color each frame (0: none)
};
// The map's static lights, submitted every frame.
const std::vector<Light> &lights();

// Whether a light the engine passes to a model is one of lights() (matched
// by position, or by direction for directional lights).
bool providesLight(int type, const float position[3], const float direction[3]);

// Depth occluders for the game's occlusion queries (light glows, the sun):
// the map's opaque faces and static props as a world-space triangle list.
// version changes with the map.
struct Occluders {
  std::vector<float> positions; // xyz per vertex
  std::vector<uint32_t> indices;
  uint64_t version = 0;
};
const Occluders &occluders();

// Whether the BSP world draws the static prop at this placement (3x4 model-
// to-world rows), so the engine need not. Thread-safe. Not claimed: 3D
// skybox props, models that failed to load, and models with translucent or
// ignored meshes (the engine still draws those).
bool providesProp(const float *rows);

// A model's strips at LOD 0 (every body part, body and mesh), each with the
// dxvk geometry hash of the engine's draw of it as Half-Life 2 RTX's engine
// makes that draw (the strip group's vertices in VTX order, as static props'
// keys: loadPropModel): its index count, vertex range, first vertex position.
struct ModelStrip {
  uint32_t indexCount = 0, vertexCount = 0;
  float first[3] = {};
  uint64_t geometry = 0;
  // dx90Bones: the studio bone in each hardware bone slot while the strip is
  // drawn (-1: none set), the bone state changes of it and of every strip
  // before it in the file, as studiorender loads them one after another.
  std::vector<int16_t> bones;
};
// path: "models/....mdl". False if its files cannot be read. dx90Bones: the
// strips of .dx90.vtx (what shader engines draw), with their bones.
bool modelStrips(const std::string &path, std::vector<ModelStrip> &out, bool dx90Bones = false);

// The map's sky_camera (3D skybox origin and scale), if any.
bool skyCamera(float origin[3], float &scale);

// The 3D skybox is path traced in world space (the engine's sky-view draws of what
// it holds are redundant): the distance its geometry reaches from the playable map's
// centre, or 0 when it is rasterized by the sky camera.
float skyTracedReach();
// Whether the path-traced skybox is a backdrop (seen through the map's sky
// faces only: remixapi_InstanceInfoBackdropEXT), as what else is drawn in it
// has to be.
bool skyBackdrop();
// Whether a view's camera stands in the 3D skybox while that is path traced:
// what the engine draws there goes into the traced skybox.
bool tracedSkyboxView(const float eye[3]);

// The BSP material using a texture (for statistics), or empty.
std::string materialName(uint64_t textureHash);

// The path-traced mirror for a LightmappedReflective material (reflective
// glass, which the engine draws from its reflection render target), by the
// material system's name; null for other materials, before a map is read or
// with OPENREMIX_PROXY_MIRRORS=0. Render thread.
remixapi_MaterialHandle mirrorMaterial(const char *materialName);
// The path-traced glass for a Refract material (the sheet the map's own
// Refract brushes get: its normal map, tint and scroll), by the material
// system's name, for a draw of the engine's with that material (a model's:
// models/shadertest/shader3, which the material tool puts on any prop). Null
// for other materials, one the importer refuses, and before a map is read.
// Render thread.
remixapi_MaterialHandle refractMaterial(const char *materialName);
// Whether a material (as the material system names it) is a water surface's
// $bottommaterial by its VMT: "$abovewater" "0", the surface as seen from
// below. (The engine keeps no such parameter on a LightmappedGeneric one, so
// the file is read; once per name.) Render thread.
bool waterBottomMaterial(const char *materialName);
// Whether a material (as the material system names it) is one the map's own
// water faces have here: a translucent body in place of the engine's draws of
// them. Render thread.
bool providesWater(const char *materialName);
// The black surface of Source's Black shader, for an engine draw with it
// (`shader`: the bound material's); null for other shaders, and before a map
// is read. Render thread.
remixapi_MaterialHandle blackMaterial(const char *shader);
// The rate (texture coordinates a second) at which a material's TextureScroll
// proxy moves the texture transform `variable` ("$texture2transform"), by its
// VMT. False without one. (A fast one wraps between frames: not measurable
// from the transforms the engine draws with.) Once per material. Render thread.
bool textureScroll(const char *materialName, const char *variable, float scroll[2]);
// Whether reflective glass is path traced (OPENREMIX_PROXY_MIRRORS, default on).
bool mirrorsOn();
// Whether a material (as the material system names it) is one of a static
// prop's that the BSP world does not build, its engine draws being what
// shows it: what the material does each frame is the engine's to say (two
// textures moved by proxies, a self-illumination tint a proxy cycles). Such a
// draw is not blended, so only this tells it from the parts built. Render
// thread.
bool leftToEngine(const char *materialName);

// Whether `materialName` (as the material system names it, lower case) is the
// map's detail sprite material: worldspawn's "detailmaterial", else the
// engine's default "detail/detailsprites". The client's detail object system
// draws the map's grass and other detail sprites with it (UnlitGeneric,
// $vertexcolor), their vertex colours the lighting the map compiler baked at
// each sprite. Render thread (the map is read when its marker arrives).
bool isDetailSpriteMaterial(const char *materialName);

// The BSP world draws the map's detail props itself, built once from its
// detail lump (OPENREMIX_PROXY_BSP_DETAIL, default on), and the engine's
// per-frame draws of them go: providesDetailSprites for a draw with the
// detail sprite material (true once the sprites' meshes are built), and
// isDetailModel for a draw whose model-to-world rows place one of its detail
// models. eye: the view's camera; from inside the 3D skybox both are false
// (that view's detail props are left out and stay with the engine). Render
// thread.
bool providesDetailSprites(const float eye[3]);
bool isDetailModel(const float *modelRows, const float eye[3]);

void dumpStatistics(FILE *out);

} // namespace proxy::bsp
