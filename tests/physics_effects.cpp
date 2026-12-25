// Explosion detection (src/physics_effects.h) over replayed frames: a
// grenade, a muzzle flash, sprites alone, the cooldown, material names, and
// sprites as volume sources and their groups.
#include "physics_effects.h"
#include <cstdio>
#include <cstdlib>

using namespace proxy::physics_effects;

namespace {
void require(bool value, const char *message) {
  if (!value) {
    std::fprintf(stderr, "%s\n", message);
    std::exit(1);
  }
}
DLightSample light(uint64_t hash, float x, float radius, float r = 1, float g = .86f, float b = .5f) {
  DLightSample d;
  d.hash = hash;
  d.position[0] = x;
  d.radius = radius;
  d.color[0] = r, d.color[1] = g, d.color[2] = b;
  return d;
}
void sprite(ExplosionTracker &t, float x, float extent = 100) {
  const float p[3] = {x, 0, 20};
  t.noteMaterial(p, extent);
}
} // namespace

int main() {
  {
    // Names.
    require(explosionMaterial("sprites/zerogxplode"), "zerogxplode was not an explosion");
    require(explosionMaterial("Materials\\Sprites\\ZeroGXplode.vmt"), "Case and slashes were not folded");
    require(explosionMaterial("effects/fire_cloud1"), "fire_cloud1 was not an explosion");
    require(explosionMaterial("sprites/fexplo1"), "fexplo1 was not an explosion");
    require(!explosionMaterial("effects/fire_embers1"), "Embers were taken as an explosion");
    require(!explosionMaterial("particle/smokesprites_0001"), "Smoke alone was taken as an explosion");
    require(!explosionMaterial("") && !explosionMaterial(nullptr), "An empty name matched");
    require(matchesPrefixes("custom/boom2", "a/b, custom/boom"), "A prefix list was not read");
    require(smokeMaterial("particle/particle_noisesphere") && smokeMaterial("particle/smokesprites_0003"),
            "An explosion's smoke was not smoke");
    require(emberMaterial("effects/fire_embers2") && !emberMaterial("effects/fleck_cement1"),
            "Embers or debris were taken wrong");
  }
  {
    // A grenade: its dlight, then its sprites the next frame.
    ExplosionTracker t;
    auto out = t.update(1, .016, {light(7, 0, 300)});
    require(out.empty(), "A dlight alone confirmed an explosion");
    sprite(t, 30);
    sprite(t, -40);
    out = t.update(2, .016, {light(7, 0, 280)});
    require(out.size() == 1 && out[0].light == 7, "The grenade was not confirmed by its dlight");
    require(out[0].position[0] == 0 && out[0].radius == 150, "The explosion was not at the light, half its radius");
    require(t.replacedLight(7), "The grenade's dlight was not left to the runtime");
    // Its sprites go on: nothing new.
    for (uint64_t f = 3; f < 30; ++f) {
      sprite(t, 10);
      require(t.update(f, .016, f < 8 ? std::vector<DLightSample>{light(7, 0, 200)} : std::vector<DLightSample>{}).empty(),
              "An explosion's sprites confirmed another");
    }
    require(!t.replacedLight(7), "A gone dlight stayed replaced");
    require(t.confirmed() == 1, "The count was wrong");
  }
  {
    // A muzzle flash: a warm, wide dlight with no explosion material.
    ExplosionTracker t;
    t.update(1, .016, {light(3, 0, 250, 1, .75f, .25f)});
    t.update(2, .016, {});
    require(t.update(3, .016, {}).empty() && t.confirmed() == 0, "A muzzle flash was an explosion");
    require(!t.decisions().empty(), "The rejected candidate was not logged");
    // Narrow or cold lights are no candidates at all.
    t.update(4, .016, {light(4, 0, 60), light(5, 500, 300, .4f, .6f, 1)});
    sprite(t, 0);
    sprite(t, 500);
    require(t.update(5, .016, {}).empty(), "A narrow or cold light was a candidate");
  }
  {
    // Sprites alone, two frames in a row.
    ExplosionTracker t;
    sprite(t, 1000, 220);
    require(t.update(1, .016, {}).empty(), "One frame of sprites confirmed");
    sprite(t, 1010, 200);
    const auto out = t.update(2, .016, {});
    require(out.size() == 1 && out[0].light == 0 && out[0].radius == 220, "Sprites alone did not confirm");
    // One frame only (a sprite flickering into view) does not.
    ExplosionTracker u;
    sprite(u, 0);
    u.update(1, .016, {});
    u.update(2, .016, {});
    sprite(u, 0);
    require(u.update(3, .016, {}).empty(), "Sprites in separate frames confirmed");
  }
  {
    // The cooldown ends: a second grenade at the same spot later.
    ExplosionTracker t;
    t.update(1, .016, {light(1, 0, 300)});
    sprite(t, 0);
    require(t.update(2, .016, {light(1, 0, 300)}).size() == 1, "The first grenade was missed");
    t.update(3, 2.0, {}); // two seconds pass
    t.update(4, .016, {light(2, 0, 300)});
    sprite(t, 0);
    require(t.update(5, .016, {light(2, 0, 300)}).size() == 1, "A later grenade at the same spot was missed");
    // Two at once, far apart.
    t.update(6, 2.0, {});
    t.update(7, .016, {light(8, 0, 300), light(9, 2000, 300)});
    sprite(t, 0);
    sprite(t, 2000);
    require(t.update(8, .016, {light(8, 0, 300), light(9, 2000, 300)}).size() == 2, "Two explosions were not two");
  }
  {
    // Sprites as sources: two quads, each its centre and half size; the
    // density is brightness for fire, alpha for smoke; empty ones dropped.
    proxy::particles::Vertex v[12] = {};
    auto quad = [&](int at, float x, float half, uint32_t colour) {
      const float corners[4][2] = {{-1, -1}, {1, -1}, {1, 1}, {-1, 1}};
      for (int c = 0; c < 4; ++c) {
        v[at + c].position[0] = x + corners[c][0] * half;
        v[at + c].position[1] = 5;
        v[at + c].position[2] = 10 + corners[c][1] * half;
        v[at + c].color = colour;
      }
    };
    quad(0, 0, 10, 0xffffffffu);  // white, opaque
    quad(4, 100, 20, 0x80000000u); // black, half alpha
    quad(8, 200, 5, 0x00000000u);  // nothing
    auto fire = spriteSources(v, 12, nullptr, 1, true, true);
    require(fire.size() == 1 && fire[0].position[0] == 0 && fire[0].radius == 10 && fire[0].density > .99f,
            "A bright sprite was not one fire source of its size");
    auto smoke = spriteSources(v, 12, nullptr, 1, false, true);
    require(smoke.size() == 2 && smoke[1].position[0] == 100 && smoke[1].radius == 20 &&
                smoke[1].density > .49f && smoke[1].density < .51f,
            "A smoke sprite's density was not its alpha");
    const float shift[3][4] = {{1, 0, 0, 1000}, {0, 1, 0, 0}, {0, 0, 1, 0}};
    require(spriteSources(v, 4, shift, 1, true, true)[0].position[0] == 1000, "The transform was not applied");
    auto odd = spriteSources(v, 6, nullptr, 1, false, true);
    require(odd.size() == 1 && odd[0].radius > 50, "Vertices not in quads were not one source");
    require(spriteSources(v, 4, nullptr, 2, true, true)[0].density > 1.99f, "The colour gain was not applied");
  }
  {
    // Groups: an explosion's sources share its group near it, for its
    // smoke's time; none elsewhere or later; each explosion its own.
    ExplosionTracker t;
    t.update(1, .016, {light(7, 0, 300)});
    sprite(t, 0);
    auto out = t.update(2, .016, {light(7, 0, 300)});
    require(out.size() == 1 && out[0].group != 0, "A confirmed explosion had no group");
    const float near[3] = {100, 0, 20}, far[3] = {5000, 0, 0};
    require(t.groupAt(near) == out[0].group, "A sprite near the explosion was not in its group");
    require(t.groupAt(far) == 0, "A far sprite was in a group");
    t.update(3, 3, {});
    require(t.groupAt(near) == out[0].group, "The group went with the cooldown");
    t.update(4, 6, {});
    require(t.groupAt(near) == 0, "The group stayed past its time");
  }
  {
    // Splashes: the rising sprites (not the rings), one splash a cluster, a cooldown, the
    // host's own plumes keeping their sprites from starting another.
    require(splashMaterial("effects/splash2") && splashMaterial("Materials/Effects/Splash4.vmt"),
            "A splash sprite was not a splash");
    require(!splashMaterial("effects/splashwake1") && !splashMaterial("effects/splashring1"),
            "A splash's ring on the surface was taken");
    require(!splashMaterial("effects/fire_cloud1"), "Fire was a splash");
    SplashTracker t;
    const float a[3] = {10, 20, 40}, b[3] = {14, 24, 60}, far[3] = {600, 20, 40};
    t.noteSprite(a, 16, 30);
    t.noteSprite(b, 20, 30);
    t.noteSprite(far, 8, 30);
    auto out = t.update(.016);
    require(out.size() == 2, "Two clusters did not make two splashes");
    require(out[0].position[2] == 30 && out[0].energy > .2f && out[0].energy <= 6,
            "A splash was not on the water's surface, or its energy was out of range");
    t.noteSprite(a, 16, 30);
    require(t.update(.1).empty(), "A splash's later sprites started another");
    t.update(1);
    t.noteSprite(a, 16, 30);
    require(t.update(.016).size() == 1, "The cooldown outlasted its time");
    t.update(1);
    // A big splash's sprites spread wide: one splash, and none from its outer sprites after.
    const float centre[3] = {-900, 0, 60}, side[3] = {-830, 0, 50}, outer[3] = {-780, 40, 40};
    t.noteSprite(centre, 40, 30);
    t.noteSprite(side, 40, 30);
    require(t.update(.016).size() == 1, "A wide splash's sprites made more than one splash");
    t.noteSprite(outer, 20, 30);
    require(t.update(.05).empty(), "A wide splash's outer sprites started another");
    t.update(1);
    Splash plume;
    plume.position[0] = 300, plume.position[2] = 30;
    plume.kind = 1;
    t.noteSpawned(plume);
    const float nearPlume[3] = {310, 0, 50};
    t.noteSprite(nearPlume, 30, 30);
    require(t.update(.016).empty(), "An explosion's plume had a second splash from its sprites");
    require(t.spawned() == 4, "The splashes were not counted");
  }
  std::puts("physics effects ok");
}
