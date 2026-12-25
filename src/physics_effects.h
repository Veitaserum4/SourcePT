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
//     cooldownSeconds (its sprites go on for many frames, a second dlight).
// While physics effects are on, the explosion materials are not drawn and
// the dlights that light an explosion (replacedLight) are left to the
// runtime, which lights its fire itself.
#include "particles.h"

#include <cstdint>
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
// The same, against a given comma-separated prefix list.
bool matchesPrefixes(const char *name, const std::string &prefixes);

// A sprite as a volume source (remixapi_VolumeSourceEXT): its centre
// (world), half its size and its density (brightness for fire, opacity for
// smoke; 1 a full sprite).
struct SpriteSource {
  float position[3] = {};
  float radius = 0;
  float density = 0;
};
// A particle draw's expanded vertices as sprites: four vertices a sprite
// when the draw is made of whole quads, else the draw as one. toWorld: the
// vertices' space to world (null: world already). gain: what the stored
// colours were divided by. fire: the density is the colour's brightness
// (times alpha with useAlpha), else the alpha alone. Sprites with no density
// are left out.
std::vector<SpriteSource> spriteSources(const particles::Vertex *vertices, uint32_t count,
                                        const float (*toWorld)[4], float gain, bool fire, bool useAlpha);

struct Settings {
  float candidateRadius = 120;   // units: a dlight at least this wide may be an explosion
  float warmth = .8f;             // blue over red at most
  uint32_t confirmFrames = 2;
  float materialReach = 192;      // units: materials within this of each other are one explosion
  float cooldownDistance = 160;   // units
  double cooldownSeconds = 1.5;
  double groupSeconds = 8;        // an explosion's smoke is taken over this long (groupAt)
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
  bool cooling(const float position[3]) const;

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

// Water splashes (remix_physics_ext.h SpawnSplashEXT): Source draws a splash
// (a bullet's, a body's or a prop's into the water, env_splash) as sprites of
// effects/splash* rising from the surface over a few frames, with a ring
// (effects/splashwake*) lying on it. While the runtime simulates splashes,
// the rising sprites near water are its splashes instead: their cluster, the
// first frame it is seen, becomes one splash at the water's surface beneath
// it, its energy from the sprites' reach. The rings stay the game's.
//
// effects/splash1..4, effects/slime1 (or OPENREMIX_PROXY_SPLASH_MATERIALS's
// prefixes); never effects/splashwake* or splashring*.
bool splashMaterial(const char *name);

struct SplashSettings {
  float clusterReach = 48;      // units: sprites within this of each other are one splash
  float cooldownDistance = 64;  // units: no new splash this near a recent one...
  float cooldownSeconds = .6f;  // ...for this long (its sprites go on for many frames)
  float unitsPerEnergy = 40;    // a sprite reach of this many units is energy 1
};

struct Splash {
  float position[3] = {}; // on the water's surface
  float radius = 0;        // units: what went in
  float energy = 1;        // remixapi_SplashInfoEXT::energy
  uint32_t kind = 0;       // REMIXAPI_SPLASH_*_EXT
};

class SplashTracker {
public:
  explicit SplashTracker(SplashSettings settings = {}) : m_settings(settings) {}
  // A splash sprite's draw (render thread): its centre (world), its reach
  // and the height of the water beneath it.
  void noteSprite(const float position[3], float extent, float surface);
  // A splash the host made itself (an explosion's plume): no sprite near it
  // starts another for the cooldown.
  void noteSpawned(const Splash &splash);
  // The frame's new splashes (Present).
  std::vector<Splash> update(double seconds);
  uint32_t spawned() const;

private:
  struct Note {
    float position[3] = {};
    float extent = 0, surface = 0;
  };
  struct Recent {
    float position[3] = {};
    float reach = 0; // units: no new splash within this (the cooldown distance, or its size)
    double age = 0;
  };
  bool cooling(const float position[3]) const;
  SplashSettings m_settings;
  mutable std::mutex m_mutex;
  std::vector<Note> m_notes;
  std::vector<Recent> m_recent;
  uint32_t m_spawned = 0;
};

} // namespace proxy::physics_effects
