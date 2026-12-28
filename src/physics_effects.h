#pragma once
// Explosions as OpenRemix physics effects (remix_physics_ext.h): which of the
// engine's draws and dynamic lights are an explosion, decided from what the
// renderer sees (no game code). Pure logic; remix_output.cpp feeds it and
// starts the explosions it confirms.
//
// An explosion in Source (env_explosion, a grenade, a rocket) makes a dlight
// (warm, a few hundred units wide, a tenth of a second) and draws its
// fireball sprites (sprites/zerogxplode, effects/fire_cloud*, ...). Either
// alone is not enough: a muzzle flash makes a dlight much like it, and a map
// may draw an explosion sprite as decoration. So:
//   - a new warm dlight at least candidateRadius wide is a candidate; an
//     explosion material drawn within its radius within confirmFrames
//     frames confirms it, at the light;
//   - explosion materials drawn in confirmFrames frames in a row, near each
//     other, with no candidate, confirm at their centre;
//   - nothing new is confirmed within cooldownDistance of an explosion for
//     cooldownSeconds (its sprites go on for many frames), but by a new
//     dlight, after repeatSeconds (one explosion may make two at once).
// While physics effects are on, the explosion materials are not drawn and
// the dlights that light an explosion (replacedLight) are left to the
// runtime, which lights its fire itself.
#include "particles.h"

#include <array>
#include <cstdint>
#include <map>
#include <unordered_map>
#include <mutex>
#include <string>
#include <vector>

namespace proxy::physics_effects {

// sprites/zerogxplode, sprites/fexplo*, effects/fire_cloud*, effects/explosion*
// (case and slashes ignored), or, with OPENREMIX_PROXY_FLOW_MATERIALS set,
// its comma-separated prefixes instead.
bool explosionMaterial(const char *name);
// particle/smokesprites*, particle/particle_smokegrenade*,
// particle/particle_noisesphere* (or OPENREMIX_PROXY_FLOW_SMOKE's prefixes):
// smoke, taken over only around an explosion (ExplosionTracker::groupAt).
bool smokeMaterial(const char *name);
// effects/fire_embers* (or OPENREMIX_PROXY_FLOW_EMBERS's): an explosion's
// burning bits, taken over as fire around one likewise.
bool emberMaterial(const char *name);
// particle/fire_burning_character/*, particle/fire_particle_*, flamelets, ...
// (or OPENREMIX_PROXY_FLOW_FLAMES's): the flames of a fire that goes on
// burning (env_fire, a burning prop or character), see FireTracker.
bool flameMaterial(const char *name);
// sprites/light_ignorez: a glow; at a fire the runtime shows it is not needed.
bool fireGlowMaterial(const char *name);
// Those of them that a burning model wears (burning_character): each stays
// where it is on the model, none has risen from another.
bool bodyFlameMaterial(const char *name);
// particle/smoke1/, particle/smoke2/, particle/vistasmokev1/ (or
// OPENREMIX_PROXY_FLOW_FIRE_SMOKE's): the smoke such a fire draws.
bool fireSmokeMaterial(const char *name);
// The same, against a given comma-separated prefix list.
bool matchesPrefixes(const char *name, const std::string &prefixes);

// A sprite as a volume source (remixapi_VolumeSourceEXT): its centre
// (world), half its size and its density (brightness for fire, opacity for
// smoke; 1 a full sprite).
struct SpriteSource {
  float position[3] = {};
  float radius = 0;
  float density = 0;
  bool body = false; // a flame held to a burning model's surface (bodyFlameMaterial)
  float shade = 1;   // its colour's brightness, whatever its opacity
};
// A particle draw's expanded vertices as sprites: four vertices a sprite
// when the draw is made of whole quads, else the draw as one. toWorld: the
// vertices' space to world (null: world already). gain: what the stored
// colours were divided by. fire: the density is the colour's brightness
// (times alpha with useAlpha), else the alpha alone. Sprites with no density
// are left out.
std::vector<SpriteSource> spriteSources(const particles::Vertex *vertices, uint32_t count,
                                        const float (*toWorld)[4], float gain, bool fire, bool useAlpha);

// effects/splashwake* (or OPENREMIX_PROXY_WATER_SPLASHES's): the ring the
// engine draws on the water where something strikes it. Not the drops', which
// fly off it (effects/splash1-4).
bool splashMaterial(const char *name);
// The rings' sprites as strikes: each new place once, and again when more
// rings are drawn there than the frame before.
class SplashTracker {
public:
  struct Splash {
    float position[3] = {}; // the ring's, or its lowest sprite's
    float radius = 0;       // units, of the hole
  };
  void note(const std::vector<SpriteSource> &sprites);
  // Each Present, after the frame's draws: the new ones.
  std::vector<Splash> update(double seconds);
  static constexpr float kReach = 40;                       // units
  static constexpr double kRepeatSeconds = .08, kKeep = .25; // s, at least between strikes; a place without rings is kept

private:
  struct Place {
    float position[3] = {};
    double unseen = 0, since = 0;
    uint32_t rings = 0, before = 0; // drawn there this frame, and the last
  };
  std::mutex m_mutex;
  std::vector<SpriteSource> m_sprites;
  std::vector<Place> m_places;
};

// decals/blood*, decals/yblood*, decals/flesh/blood*, decals/bloodyflesh/blood*
// (or OPENREMIX_PROXY_BLOOD_DECALS's prefixes): the stains the engine paints
// where blood strikes; yellow: an alien's.
bool bloodDecalMaterial(const char *name, bool *yellow = nullptr);
// effects/blood*, particle/blood*, sprites/blood*: what flies from the wound.
bool bloodSpriteMaterial(const char *name);
// A stain's picture within the texture it is drawn with (all of it, or a
// rectangle of the page the engine batches its decals in), in its coordinates.
struct BloodPicture {
  float low[2] = {0, 0}, high[2] = {1, 1};
  bool yellow = false;
};
// The engine's blood stains, seen in the triangles that draw them each frame:
// each new one is a hit, from the wound whose sprites were seen a moment ago,
// or, without any, one that was there before it came into view.
class BloodTracker {
public:
  struct Hit {
    uint64_t key = 0;
    float position[3] = {}, normal[3] = {}, origin[3] = {};
    float radius = 0; // units, half the picture's size
    bool yellow = false, settled = false;
    uint32_t seed = 0;
  };
  // A triangle of a decal. True: it is blood that the runtime shows instead.
  bool note(const float (&position)[3][3], const float (&uv)[3][2], const std::vector<BloodPicture> &pictures);
  void noteSprites(const std::vector<SpriteSource> &sprites);
  // Each Present in which the world was drawn from `eye` along `forward`: the
  // new hits. cleared: the engine's stains went at once (its decals were
  // cleared); those made since are hits again, there before.
  std::vector<Hit> update(double seconds, const float eye[3], const float forward[3], bool &cleared);
  // The runtime could not place a hit: its stain is the engine's to draw.
  void refuse(uint64_t key);
  // Where the map itself has blood: stains there are its maker's, metres wide
  // some of them, and stay the engine's. (Kept by clear().)
  void setMapStains(std::vector<std::array<float, 3>> places);
  void clear();
  size_t size() const;
  // Blood sprites were seen about here a moment ago.
  bool wounded(const float position[3], float reach) const;
  static constexpr double kWound = .5, kWait = .01; // s: a wound's sprites count; a stain waits for them
  static constexpr double kGone = .12;              // s: a stain in plain view and not drawn is gone
  static constexpr float kNear = 1200;              // units from the eye: stains there before are the runtime's
  static constexpr float kReach = 500;              // units, from the wound to the stain

private:
  struct Stain {
    Hit hit;
    double age = 0;
    bool sent = false, refused = false;
    bool far_ = false;       // too far to be the runtime's yet: the engine's to draw
    bool drawn = true;       // this frame
    bool waited = false;     // a frame, for its wound
    float from[3] = {};      // the eye it was last drawn for
    double missing = 0;      // seconds it was not, though it lies in view as it did then
  };
  struct Wound {
    float position[3] = {};
    double age = 0, since = 0; // since its first sprite, and its last
  };
  mutable std::mutex m_mutex;
  std::map<uint64_t, Stain> m_stains;
  std::vector<std::array<float, 3>> m_mapStains;
  std::vector<Wound> m_wounds;
};

// Blood on what moves (characters, props): the engine draws each stain on the
// model's own triangles, one picture across coordinates 0..1. Each becomes a
// canvas of the runtime's (REMIXAPI_SPLATTER_CANVAS_EXT), known again by its
// triangles' coordinates, which stay as the model moves or turns ragdoll.
class BodyBlood {
public:
  struct Piece {
    float position[3][3] = {}; // world
    float uv[3][2] = {};       // in the picture
  };
  struct Canvas {
    uint64_t key = 0, handle = 0; // handle: the runtime's (0: not yet)
    float radius = 0;             // units, half the picture's size on the model
    float middle[3] = {};         // world
    float down[2] = {}, told[2] = {-9, -9}; // gravity along the picture, and as the runtime last heard
    float low[2] = {}, high[2] = {}; // what its triangles span of the picture
    double age = 0, unseen = 0;
    bool refused = false;
    uint64_t material = 0;
    // On the model's own mesh instead (BodyCover): which, where it was struck
    // in the model's bind pose, and how often it was drawn without one.
    uint64_t cover = 0;
    float bind[3] = {};
    uint32_t waited = 0;
    std::vector<uint64_t> pieces;
  };
  static constexpr size_t kMost = 96;
  static constexpr double kKeep = 90; // s: a stain not drawn (its model out of view) is kept
  // One draw's triangles: each one's canvas (by key), and those canvases'
  // place now. New triangles are one new stain.
  std::vector<uint64_t> sort(const std::vector<Piece> &pieces);
  Canvas *find(uint64_t key);
  // Each Present: the runtime's handles of those gone.
  std::vector<uint64_t> update(double seconds);
  void clear();
  size_t size() const { return m_canvases.size(); }
  std::mutex mutex; // held by the callers of all of these

private:
  std::map<uint64_t, Canvas> m_canvases;
  std::unordered_map<uint64_t, uint64_t> m_pieces; // a triangle's coordinates: its canvas
  uint64_t m_next = 1;
};

// A square over a model about where it was struck, in its bind pose: blood
// spreads and runs further there than the engine's small stains reach.
struct BodyCover {
  uint64_t id = 0, handle = 0, material = 0; // the runtime's canvas
  float centre[3] = {}, normal[3] = {0, 0, 1}, across[3] = {1, 0, 0}, along[3] = {0, 1, 0}; // bind pose
  float half = 20;        // units
  float anchor[3] = {};   // a place on the model (bind), and where its stain was last drawn (world)
  float at[3] = {};
  uint64_t anchorStain = 0, seen = 0; // the frame any stain of it was last drawn in
  double unseen = 0;
  float told[2] = {-9, -9};
  // What of it blood may reach: about each splash, and below it.
  struct Splash {
    float u = 0, v = 0, radius = 0; // shares of its width
  };
  std::vector<Splash> splashes; // (none: all of it)
  void place(const float bind[3], float (&uv)[2], float &off) const;
};
// The triangles of a part of a model that a cover lies on (all of a triangle,
// or none), with their vertices' coordinates on it.
struct BodyPatch {
  std::vector<uint32_t> indices; // as the draw's
  std::vector<float> uv;         // two for each vertex from `low` on
  uint32_t low = 0, count = 0;
};
// positions: the part's vertices from `low` on, three floats each; winding:
// +1 when a triangle's (b - a) x (c - a) points out of the model, else -1.
BodyPatch patchFor(const BodyCover &cover, const std::vector<float> &positions, const std::vector<uint32_t> &triangles,
                   uint32_t low, float winding);

struct Settings {
  float candidateRadius = 120;   // units: a dlight at least this wide may be an explosion
  float warmth = .8f;             // blue over red at most
  uint32_t confirmFrames = 2;
  float materialReach = 192;      // units: materials within this of each other are one explosion
  float cooldownDistance = 160;   // units
  double cooldownSeconds = 1.5;
  double repeatSeconds = .25;     // but a new dlight with its material after this is another explosion
  double groupSeconds = 4;        // an explosion's smoke is taken over this long (groupAt)
  float defaultRadius = 150;      // units: a material-only explosion's radius
};

struct DLightSample {
  uint64_t hash = 0; // the engine light's identity (engine_lights::Light::hash)
  float position[3] = {};
  float radius = 0;
  float color[3] = {}; // linear
};

struct Explosion {
  float position[3] = {};
  float radius = 0; // units
  float energy = 1; // remixapi_ExplosionInfoEXT::energy
  uint64_t light = 0; // the dlight it was confirmed by, 0 for materials alone
  uint64_t group = 0; // its volume sources' group (groupAt)
};

struct Decision {
  uint64_t frame = 0;
  std::string what;
};

class ExplosionTracker {
public:
  explicit ExplosionTracker(const Settings &settings = {}) : m_settings(settings) {}

  // A draw of an explosion material: its centre (world) and half extent.
  void noteMaterial(const float position[3], float extent);
  // Each Present, after the frame's draws: its dlights. Returns the
  // explosions confirmed this frame.
  std::vector<Explosion> update(uint64_t frame, double seconds, const std::vector<DLightSample> &dlights);
  // The volume source group (remixapi_VolumeSourceEXT::group) of the
  // explosion confirmed near `position` within groupSeconds (within twice
  // its radius): 0 when there is none.
  uint64_t groupAt(const float position[3]) const;
  // Whether any explosion's group is live (groupSeconds since it was confirmed).
  bool active() const;
  // Whether the runtime lights this dlight (it lights an explosion).
  bool replacedLight(uint64_t hash) const;

  // The last decisions, newest last (the physics request dump).
  std::vector<Decision> decisions() const;
  uint32_t confirmed() const { return m_confirmed; }

private:
  struct Candidate {
    DLightSample light;
    uint32_t frames = 0;
  };
  struct Cluster {
    float sum[3] = {};
    float extent = 0;
    uint32_t draws = 0, frames = 0;
    bool seenThisFrame = false;
    float centre(int axis) const { return sum[axis] / float(draws ? draws : 1); }
  };
  struct Recent {
    float position[3] = {};
    float radius = 0;
    double until = 0;      // the cooldown's end
    double groupUntil = 0; // its sources' group's end
    uint64_t group = 0;
  };
  struct Note {
    float position[3] = {};
    float extent = 0;
  };
  void log(uint64_t frame, std::string what);
  bool cooling(const float position[3], bool light = false) const;

  Settings m_settings;
  mutable std::mutex m_mutex;
  std::vector<Note> m_notes;            // this frame's material draws
  std::vector<uint64_t> m_previous;     // last frame's dlights
  std::vector<Candidate> m_candidates;
  std::vector<Cluster> m_clusters;
  std::vector<Recent> m_recent;
  std::vector<uint64_t> m_replaced;     // dlights the runtime lights (this frame's)
  std::vector<Decision> m_decisions;
  double m_time = 0;
  uint32_t m_confirmed = 0;
  uint64_t m_nextGroup = 1;
};

// Fires that go on burning, as the runtime's (remixapi_VolumeSourceEXT
// FLAME). The engine draws one as tens of flame sprites (a burning character:
// two hundred), born at the base and carried up; the runtime wants the base
// alone, its simulation makes the flames. So each Present the frame's flame
// sprites are gathered into fires, a fire's into a few flames (the sprites
// with nothing burning below them count, those above little), and the fires
// near enough are the runtime's, up to maxFires. A new fire's sprites are not
// drawn at all: the simulation's flames are its first. One that burned already
// when it came into view (kBurning sprites at once) keeps them until its
// simulation has had warmupSeconds at full strength (longer at less), and every
// fire keeps the engine's light as long.
//
// Out of the camera's view the engine draws no sprites, so a fire there is
// kept as it was last seen (its light still reaches what is in view), for
// holdSeconds.
struct FireSettings {
  float reach = 72;           // units: sprites within this of a fire (beside its bounds) are its own
  float smokeReach = 96, smokeHeight = 400; // units beside and above a fire its smoke may be
  float smallest = 6;         // units: fires of smaller sprites stay sprites (the simulation's cells are coarser)
  float farthest = 1600;      // units from the camera; a fire taken over stays to 1.25 times this
  uint32_t maxFires = 8, maxFlames = 12; // fires at once, sources of each
  // One on more ground than this (units squared) has as many more, up to so many.
  float largeGround = 120 * 120;
  uint32_t maxLargeFlames = 48;
  float largeStrength = 1.3f; // its flames join and stand higher
  uint32_t maxBodyFlames = 28;           // and of each burning model
  float flameScale = .4f;     // a source's radius over its sprites' half size
  float bodyScale = .7f;      // likewise on a burning model (its limbs are inside)
  float bodyStrength = .6f;   // and its density (many small flames join above it)
  float drop = .4f;           // and how far below their centre it is
  // A fire moves (a running character) when it is faster than this; its
  // flames are then this far ahead of its sprites: the simulation's picture
  // is as much older than the frame.
  float slowest = 40;         // units/s
  float leadSeconds = .2f;
  // The engine fades a new fire's sprites in: at their strength it would
  // hardly catch. For its first kindleSeconds its strongest flame has at
  // least this, the others in proportion.
  float kindleStrength = .9f;
  double kindleSeconds = .3;
  double growSeconds = .5; // and so long its flames are no smaller than this
  float growRadius = 4.5f;
  double warmupSeconds = .18, graceSeconds = .25, holdSeconds = 20;
  double trailSeconds = 3; // the smoke where a fire was so long ago is its own
};
struct Camera {
  float eye[3] = {}, forward[3] = {};
  float cosHalfAngle = -1; // of a cone around the whole view (-1: everything is in view)
};
struct FlameSource {
  float position[3] = {};
  float velocity[3] = {}; // units/s: its fire's (0 for one that stays)
  float radius = 0, density = 0;
  uint64_t group = 0;
};
class FireTracker {
public:
  explicit FireTracker(const FireSettings &settings = {}) : m_settings(settings) {}
  // A flame draw's sprites (world). True: the runtime shows this fire, the
  // draw is not needed.
  bool noteFlames(const std::vector<SpriteSource> &sprites);
  // Whether smoke drawn at `position` is that of a fire the runtime shows.
  bool ownsSmoke(const float position[3]) const;
  // Whether a dlight at `position` lights a fire the runtime shows (warm, at the fire).
  bool ownsLight(const float position[3], const float color[3]) const;
  // Each Present, after the frame's draws: this frame's sources.
  std::vector<FlameSource> update(double seconds, const Camera &camera);
  static constexpr uint32_t kBurning = 12;   // sprites
  static constexpr double kUndecided = .1;   // s: a new fire of tiny sprites may yet grow into the runtime's
  struct Status {
    float position[3] = {};
    uint32_t sprites = 0, flames = 0;
    bool taken = false, shown = false, held = false;
  };
  std::vector<Status> status() const;
  void clear();

private:
  struct Fire {
    uint64_t group = 0;
    float low[3] = {}, high[3] = {}; // its sprites' centres, when last seen
    float mean[3] = {}, velocity[3] = {}; // of its sprites' centres; smoothed
    std::vector<FlameSource> flames;
    uint32_t sprites = 0;
    double unseen = 0, burning = 0; // seconds since last drawn; since taken over
    double fed = 0;                 // of those, as many at full strength
    double age = 0;                 // since first seen
    bool taken = false, shown = false, held = false;
    bool warm = false; // its simulation burns
    bool young = false; // it began in view
    float centre(int axis) const { return (low[axis] + high[axis]) * .5f; }
  };
  float beside(const Fire &fire, const float position[3]) const; // distance to its bounds
  FireSettings m_settings;
  mutable std::mutex m_mutex;
  std::vector<SpriteSource> m_sprites; // this frame's
  std::vector<Fire> m_fires;
  uint32_t m_taken = 0;     // of them
  struct Passed {
    float position[3] = {}, reach = 0;
    double age = 0;
    uint64_t group = 0;
  };
  std::vector<Passed> m_trail; // where those shown were lately
  float m_eye[3] = {};      // the last frame's
  uint64_t m_nextGroup = 1;
};

// The game's other smoke and steam (env_steam, env_smokestack, a pipe's leak,
// the dust of a bullet): sprites that hang about in one place become the
// runtime's (VAPOUR), white steam or smoke by their own shade. Each sprite
// is a source while the engine draws it, so the volume has its shape, its
// strength and its timing. The sprites go on being drawn until it had
// warmupSeconds to show.
//
// particle/particle_smokegrenade*, particle/smokestack*, particle/smokesprites*,
// particle/particle_noisesphere*, particles/smokey*, sprites/steam* (or
// OPENREMIX_PROXY_FLOW_STEAM_MATERIALS's prefixes).
bool steamMaterial(const char *name);
// Fog: the few sprites, tens of metres wide, with which func_smokevolume fills a
// street. No simulation holds it, and it hangs still: it stays the engine's.
constexpr float kFogRadius = 200; // units (func_smokevolume's: 400 and more; a chimney's largest: 150)
bool fogSprites(const std::vector<SpriteSource> &sprites);
// effects/muzzleflash*, effects/combinemuzzle*, sprites/muzzleflash*: where a shot began.
bool muzzleMaterial(const char *name);
struct SteamSettings {
  float reach = 40;        // units: sprites within this of a cloud's bounds are its own
  float smallest = 8;      // units: a cloud with no larger sprite stays sprites (the cells are coarser)
  float farthest = 1500;   // units from the camera; one taken over stays to 1.25 times this
  float widest = 500;      // units: a cloud wider than this both ways is fog, of small sprites
  uint32_t maxClouds = 6, maxSources = 40; // at once, and of each
  double warmupSeconds = .25, graceSeconds = .4, holdSeconds = 20;
  double settledSeconds = .8; // from when it has a group (the runtime then looks up the scene around it)
};
struct SteamSource {
  float position[3] = {};
  float radius = 0, density = 0;
  float shade = 1;
  uint64_t group = 0; // 0: not yet
};
// A bullet's way, from who fired it to what it struck.
struct Shot {
  float from[3] = {}, to[3] = {};
};
// The shots that struck something: new tiny puffs of dust, wherever they are
// drawn (steamMaterial), from the muzzle seen a moment ago, or from the eye
// where it looks at them.
class ShotTracker {
public:
  void noteDust(const std::vector<SpriteSource> &sprites);
  void noteMuzzle(const std::vector<SpriteSource> &sprites);
  // Each Present, after the frame's draws.
  std::vector<Shot> update(double seconds, const Camera &camera);
  static constexpr float kYoung = 5, kReach = 20; // units: a puff just born; puffs this near each other are one hit's

private:
  struct Place {
    float position[3] = {};
    uint32_t young = 0, before = 0;
    float smallest = 1e30f, smallestBefore = 1e30f; // radii of its puffs, this frame and the last
    double since = 1, unseen = 0;
  };
  std::mutex m_mutex;
  std::vector<SpriteSource> m_dust;
  std::vector<Place> m_places, m_muzzles; // (a muzzle's `since`: its age)
};
class SteamTracker {
public:
  explicit SteamTracker(const SteamSettings &settings = {}) : m_settings(settings) {}
  // A draw's sprites (world). True: the runtime shows this cloud, the draw is not needed.
  bool note(const std::vector<SpriteSource> &sprites);
  // Each Present, after the frame's draws: this frame's sources.
  std::vector<SteamSource> update(double seconds, const Camera &camera);
  struct Status {
    float position[3] = {}, largest = 0, shade = 0;
    uint32_t sprites = 0, sources = 0;
    bool taken = false, shown = false, held = false;
  };
  std::vector<Status> status() const;
  void clear();

private:
  struct Cloud {
    uint64_t group = 0;
    float low[3] = {}, high[3] = {}, largest = 0, shade = 1;
    std::vector<SteamSource> sources;
    uint32_t sprites = 0;
    double unseen = 0, age = 0, fed = 0;
    bool fog = false;
    bool taken = false, shown = false, held = false;
  };
  float beside(const Cloud &cloud, const float position[3]) const;
  SteamSettings m_settings;
  mutable std::mutex m_mutex;
  std::vector<SpriteSource> m_sprites;
  std::vector<Cloud> m_clouds;
  uint64_t m_nextGroup = 1;
};

} // namespace proxy::physics_effects
