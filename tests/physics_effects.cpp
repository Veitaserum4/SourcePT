// Explosion detection (src/physics_effects.h) over replayed frames: a
// grenade, a muzzle flash, sprites alone, the cooldown, material names, and
// sprites as volume sources and their groups.
#include "physics_effects.h"
#include <array>
#include <algorithm>
#include <cmath>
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
    // Grenades in quick succession on one spot: each new light with its
    // sprites is one, a second light of the same explosion is not.
    ExplosionTracker t;
    t.update(1, .016, {light(1, 0, 300)});
    sprite(t, 0);
    require(t.update(2, .016, {light(1, 0, 300)}).size() == 1, "The first of several grenades was missed");
    sprite(t, 0);
    require(t.update(3, .016, {light(2, 0, 300)}).empty(), "An explosion's second light was another explosion");
    t.update(4, .3, {});
    sprite(t, 0);
    require(t.update(5, .016, {light(3, 0, 300)}).size() == 1, "A grenade soon after another was missed");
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
    // Fires that go on burning: a campfire's sprites (small ones at the
    // ground, larger ones risen), its smoke, light, view and end.
    require(flameMaterial("particle\\fire_burning_character\\fire_env_fire.vmt") && flameMaterial("particle/fire_particle_4/fire_particle_4"),
            "A fire's flames were not flames");
    require(!flameMaterial("effects/fire_cloud1") && !flameMaterial("particle/smoke1/smoke1"), "Not flames, taken as flames");
    require(fireSmokeMaterial("particle/vistasmokev1/vistasmokev1_nearcull"), "A fire's smoke was not its smoke");
    auto campfire = [](float x) {
      std::vector<SpriteSource> v;
      for (int i = 0; i < 12; ++i)
        v.push_back({{x + float(i % 4) * 6 - 9, float(i / 4) * 6 - 6, 20}, 24, .6f});
      for (int i = 0; i < 5; ++i)
        v.push_back({{x, 0, 60 + float(i) * 12}, 40, .6f});
      return v;
    };
    Camera camera; // at the origin, looking along +x, 90 degrees wide
    camera.forward[0] = 1;
    camera.cosHalfAngle = .7f;
    FireTracker t;
    const float smoke[3] = {300, 30, 250}, elsewhere[3] = {900, 0, 30}, warm[3] = {1, .6f, .2f}, blue[3] = {.2f, .4f, 1};
    require(!t.noteFlames(campfire(300)), "A new fire's sprites were dropped at once");
    auto flames = t.update(.05, camera);
    require(!flames.empty() && flames.size() <= 12, "A fire was not a few flames");
    float strongest = 0, height = 0;
    for (const auto &f : flames) {
      require(f.group == flames[0].group && f.group != 0, "One fire was in several groups");
      if (f.density > strongest)
        strongest = f.density, height = f.position[2];
      require(f.position[2] < 40 || f.density < .3f, "A risen sprite burnt as the base does");
    }
    require(strongest > .9f && height < 40, "The base did not burn");
    require(!t.ownsSmoke(smoke) && !t.ownsLight(smoke, warm), "A fire took its smoke before it was shown");
    for (int i = 0; i < 5; ++i) {
      t.noteFlames(campfire(300));
      require(t.update(.1, camera).at(0).group == flames[0].group, "A fire changed its group");
    }
    require(t.noteFlames(campfire(300)), "A shown fire's sprites were still drawn");
    require(t.ownsSmoke(smoke) && !t.ownsSmoke(elsewhere), "The smoke taken was not the fire's");
    const float at[3] = {300, 0, 40};
    require(t.ownsLight(at, warm) && !t.ownsLight(at, blue) && !t.ownsLight(elsewhere, warm), "The light taken was not the fire's");
    t.update(.1, camera);
    // Behind the camera: kept as it was; in view and not drawn: gone.
    Camera away = camera;
    away.forward[0] = -1;
    require(!t.update(5, away).empty(), "A fire out of view went out");
    require(t.update(.01, camera).empty() && t.status().empty(), "A fire no longer drawn went on");
    // Out of view it does not burn for ever.
    t.noteFlames(campfire(300));
    t.update(.1, camera);
    require(t.update(60, away).empty(), "A fire out of view burnt for ever");
    // One that begins in view: never the engine's sprites, its light until the
    // simulation burns; a ninth fire stays the engine's.
    t.clear();
    auto spark = [](float x, float radius) { return std::vector<SpriteSource>{{{x, 0, 20}, radius, .3f}}; };
    require(t.noteFlames(spark(300, 3)), "A new fire's first sprite was drawn");
    t.update(.016, camera);
    require(t.noteFlames(spark(300, 12)), "A new fire's sprites were drawn while it was undecided");
    t.update(.016, camera);
    require(t.noteFlames(spark(300, 12)) && !t.ownsLight(at, warm), "A new fire was not the runtime's, or dark");
    for (int i = 0; i < 40; ++i)
      t.noteFlames(spark(300, 12)), t.update(.016, camera);
    require(t.ownsLight(at, warm), "A burning fire's light was still the engine's");
    t.clear();
    for (int i = 0; i < 8; ++i)
      t.noteFlames(spark(200 + 150.f * float(i), 12));
    t.update(.016, camera);
    require(!t.noteFlames(spark(1500, 12)), "A fire past the most was not drawn");
    // Thrown: the smoke it left on its way is not drawn either, for a while.
    t.clear();
    for (int i = 0; i < 40; ++i)
      t.noteFlames(spark(300 + 25.f * float(i), 12)), t.update(.016, camera);
    const float left[3] = {320, 0, 60};
    require(t.ownsSmoke(left), "A thrown fire's smoke was drawn");
    for (int i = 0; i < 250; ++i)
      t.noteFlames(spark(1275, 12)), t.update(.016, camera);
    require(!t.ownsSmoke(left), "Smoke where a fire once passed was never drawn again");
    require(flameMaterial("particle\\vfire\\vfire_flame"), "vFire's flames were not flames");
    // Small ones that never grow are the engine's soon.
    t.clear();
    for (int i = 0; i < 12; ++i)
      t.noteFlames(spark(300, 3)), t.update(.016, camera);
    require(!t.noteFlames(spark(300, 3)), "A candle was never drawn");
  }
  {
    // Budgets: the nearest fires, two apart are two, tiny and far ones none.
    FireSettings s;
    s.maxFires = 2;
    FireTracker t(s);
    for (float x : {300.f, 900.f, 600.f, 1700.f})
      t.noteFlames({{{x, 0, 20}, 24, .6f}});
    auto flames = t.update(.016, Camera{});
    require(flames.size() == 2 && flames[0].group != flames[1].group, "The fire budget was not kept");
    for (const auto &f : flames)
      require(f.position[0] < 700, "A farther fire was taken before a nearer one");
    FireTracker tiny;
    tiny.noteFlames({{{100, 0, 0}, 2, 1}});
    require(tiny.update(.016, Camera{}).empty(), "A match was simulated");
    // A burning crate: its flames stay on its faces, up its whole height.
    require(bodyFlameMaterial("particle/fire_burning_character/fire_burning_character") &&
                !bodyFlameMaterial("particle/fire_burning_character/fire_env_fire"),
            "A burning model's flames were told wrong");
    FireTracker crate;
    std::vector<SpriteSource> faces;
    for (int i = 0; i < 200; ++i) {
      const float along = float(i % 10) * 4 - 18, z = float((i / 10) % 5) * 9;
      const float side = i % 2 ? 20.f : -20.f;
      faces.push_back({{(i / 100) ? along : side, (i / 100) ? side : along, z}, 10, .5f, true});
    }
    crate.noteFlames(faces);
    float top = 0;
    const auto worn = crate.update(.016, Camera{});
    require(worn.size() >= 8 && worn.size() <= 28, "A burning crate's flames were not its own number");
    for (const auto &f : worn) {
      require(std::max(std::fabs(f.position[0]), std::fabs(f.position[1])) > 13, "A crate burnt inside");
      require(f.density > .5f, "A crate's flame was taken as risen");
      top = std::max(top, f.position[2]);
    }
    require(top > 25, "A crate did not burn at its top");
    // A burning character's two hundred sprites, walking.
    FireTracker walker;
    uint64_t group = 0;
    for (int step = 0; step < 40; ++step) {
      std::vector<SpriteSource> body;
      for (int i = 0; i < 200; ++i)
        body.push_back({{float(step) * 6 + float(i % 7) * 3, float(i % 5) * 4, float(i % 23) * 3}, 12, .5f});
      walker.noteFlames(body);
      const auto out = walker.update(.03, Camera{});
      require(!out.empty() && out.size() <= 12, "A burning character was not a few flames");
      require(!group || group == out[0].group, "A walking fire became another");
      group = out[0].group;
      // Six units in .03 s: 200 a second, once it is known to walk.
      require(step < 20 || (std::fabs(out[0].velocity[0] - 200) < 20 && std::fabs(out[0].velocity[1]) < 5),
              "A walking fire's velocity was not its own");
    }
    FireTracker still;
    for (int step = 0; step < 20; ++step) {
      still.noteFlames({{{float(step % 2), 0, 20}, 24, .6f}, {{10, 0, 20}, 24, .6f}});
      for (const auto &f : still.update(.03, Camera{}))
        require(f.velocity[0] == 0, "A flickering fire was taken as moving");
    }
    // Sprites the engine only fades in light the runtime's fire at once.
    FireTracker lit;
    for (int step = 0; step < 7; ++step) {
      const bool replaced = lit.noteFlames({{{0, 0, 20}, 10, .04f}, {{10, 0, 20}, 10, .03f}});
      require(replaced, "A new fire's sprites were drawn");
      const auto out = lit.update(.04, Camera{});
      require(!out.empty() && out[0].density > .5f, "A new fire was as faint as its sprites");
    }
  }
  {
    // A pyre (d1_town_01's): 45 fires on 300 x 250 units, their sprites rising.
    std::vector<SpriteSource> pyre;
    for (int i = 0; i < 45; ++i)
      for (int k = 0; k < 18; ++k)
        pyre.push_back({{float(i % 9) * 36 + float(k % 3) * 4, float(i / 9) * 60 + float(k % 4) * 3, 12 + float(k) * 6},
                        20 + float(k), .5f});
    FireTracker t;
    t.noteFlames(pyre);
    const auto flames = t.update(.016, Camera{});
    require(flames.size() > 24 && flames.size() <= 48, "A pyre was not many flames");
    // Every fire of it has a flame that reaches it.
    for (int i = 0; i < 45; ++i) {
      float nearest = 1e9f;
      for (const auto &f : flames) {
        require(f.position[2] < 60, "What rose from a pyre burnt as its base");
        nearest = std::min(nearest, std::hypot(f.position[0] - float(i % 9) * 36, f.position[1] - float(i / 9) * 60) - f.radius);
      }
      require(nearest < 12, "A part of a pyre did not burn");
    }
  }
  {
    // func_smokevolume's fog, and fog of small sprites over a wide street.
    require(fogSprites({{{0, 0, 0}, 420, .1f}}) && !fogSprites({{{0, 0, 0}, 150, .1f}}), "Fog was told wrongly");
    SteamTracker t;
    std::vector<SpriteSource> street;
    for (int i = 0; i < 900; ++i)
      street.push_back({{float(i % 30) * 30, float(i / 30) * 30, 0}, 30, .1f});
    for (int i = 0; i < 60; ++i) {
      require(!t.note({{{300, 0, 0}, 500, .1f}}) && !t.note(street), "Fog was taken from the engine");
      require(t.update(.02, Camera{}).empty(), "Fog was simulated");
    }
  }
  {
    require(splashMaterial("effects/splashwake1") && !splashMaterial("effects/splash2"), "Rings on water told wrongly");
    SplashTracker t;
    std::vector<SpriteSource> rings = {{{0, 0, 5}, 8, 1}, {{4, 2, 5}, 8, 1}, {{200, 0, 5}, 8, 1}};
    t.note(rings);
    require(t.update(.01).size() == 2, "Two strikes were not two splashes");
    for (int i = 0; i < 40; ++i) {
      t.note(rings);
      require(t.update(.01).empty(), "A strike's lasting rings struck again");
    }
    rings.push_back({{195, 3, 5}, 8, 1});
    t.note(rings);
    const auto again = t.update(.01);
    require(again.size() == 1 && again[0].position[0] == 200, "Another strike at the same place was missed");
  }
  {
    // A cover on a box 20 wide: its front alone, laid flat over the cover's square.
    BodyCover cover;
    const float place[3] = {0, 0, 10}, normal[3] = {1, 0, 0}, across[3] = {0, 1, 0}, along[3] = {0, 0, -1};
    std::copy_n(place, 3, cover.centre), std::copy_n(normal, 3, cover.normal);
    std::copy_n(across, 3, cover.across), std::copy_n(along, 3, cover.along);
    std::vector<float> positions;
    for (float x : {-10.f, 10.f})
      for (float y : {-10.f, 10.f})
        for (float z : {0.f, 20.f})
          positions.insert(positions.end(), {x, y, z});
    // The front (x = 10; vertices 4 to 7) and the back (0 to 3), both outwards, from index 100 on.
    const std::vector<uint32_t> triangles = {104, 106, 107, 104, 107, 105, 100, 103, 102, 100, 101, 103};
    const auto patch = patchFor(cover, positions, triangles, 100, 1);
    require(patch.indices.size() == 6 && patch.low == 104 && patch.count == 4, "A cover takes more than the front of its body");
    auto low = cover;
    low.splashes = {{.95f, .5f, .02f}};
    require(patchFor(low, positions, triangles, 100, 1).indices.empty(), "A cover reaches where no blood can");
    low.splashes.push_back({.5f, .5f, .1f});
    require(patchFor(low, positions, triangles, 100, 1).indices.size() == 6, "A cover leaves out what lies under its blood");
    // Vertex 105: y -10, z 20: a quarter in across, and a quarter down.
    require(std::fabs(patch.uv[2] - .25f) < 1e-5f && std::fabs(patch.uv[3] - .25f) < 1e-5f, "A cover's coordinates are off");
    require(patchFor(cover, positions, triangles, 100, -1).indices.size() != 6 ||
                patchFor(cover, positions, triangles, 100, -1).low == 100,
            "A cover takes faces from within");
  }
  {
    // Blood on a body: known by its triangles' coordinates wherever they are.
    BodyBlood body;
    const auto square = [](float x, float shift, bool lying) {
      std::vector<BodyBlood::Piece> pieces(2);
      const float corner[4][2] = {{0, 0}, {1, 0}, {1, 1}, {0, 1}};
      const int of[2][3] = {{0, 1, 2}, {0, 2, 3}};
      for (int t = 0; t < 2; ++t)
        for (int c = 0; c < 3; ++c) {
          const float *q = corner[of[t][c]];
          pieces[t].uv[c][0] = q[0] + shift, pieces[t].uv[c][1] = q[1];
          pieces[t].position[c][0] = x + q[0] * 20;                       // 20 units wide; its rows go down
          pieces[t].position[c][lying ? 1 : 2] = 100 - q[1] * 20;
        }
      return pieces;
    };
    const auto first = body.sort(square(0, 0, false));
    require(first[0] == first[1] && body.size() == 1, "One stain is not one canvas");
    const auto *canvas = body.find(first[0]);
    require(std::fabs(canvas->radius - 10) < .01f && std::fabs(canvas->down[1] - 1) < .01f &&
                std::fabs(canvas->down[0]) < .01f,
            "A stain's size, or which way it runs, is wrong");
    require(body.sort(square(300, 0, true))[0] == first[0], "A stain was lost as its body moved");
    require(std::fabs(canvas->down[0]) + std::fabs(canvas->down[1]) < .01f, "Blood runs on a body lying level");
    auto both = square(0, 0, false);
    for (const auto &p : square(0, .01f, false))
      both.push_back(p);
    const auto two = body.sort(both);
    require(two[0] == first[0] && two[2] != first[0] && two[2] == two[3], "A second stain is not its own");
    body.find(first[0])->handle = 7;
    for (int i = 0; i < 100; ++i) {
      const auto gone = body.update(1);
      require(gone.empty() || (gone.size() == 1 && gone[0] == 7), "Another's canvas went");
    }
    require(body.size() == 0, "Stains long unseen were kept");
  }
  {
    // Blood: decal pieces in the page's rectangle are one stain, a bullet hole's none.
    require(bloodDecalMaterial("decals/blood3_subrect") && !bloodDecalMaterial("decals/concrete/shot1") &&
                bloodSpriteMaterial("effects/blood_core"),
            "Blood's materials told wrongly");
    bool yellow = false;
    require(bloodDecalMaterial("decals/YBlood2", &yellow) && yellow, "An alien's blood was not told");
    const std::vector<BloodPicture> pictures = {{{.25f, 0}, {.5f, .25f}, false}};
    // On the floor, 32 units across around (100, 50), split into two triangles.
    const auto paint = [&](BloodTracker &t, float x, bool hole) {
      const auto corner = [&](int c, float(&p)[3], float(&uv)[2]) {
        const float a = c == 1 || c == 2 ? 1.f : 0.f, b = c >= 2 ? 1.f : 0.f;
        p[0] = x - 16 + 32 * a, p[1] = 34 + 32 * b, p[2] = 0;
        uv[0] = (hole ? .75f : .25f) + .25f * a, uv[1] = .25f * b;
      };
      bool taken = true;
      for (const auto &tri : {std::array{0, 1, 2}, std::array{0, 2, 3}}) {
        float p[3][3], uv[3][2];
        for (int c = 0; c < 3; ++c)
          corner(tri[c], p[c], uv[c]);
        taken &= t.note(p, uv, pictures);
      }
      return taken;
    };
    const float eye[3] = {0, 0, 64}, forward[3] = {1, 0, 0}, turned[3] = {0, 1, 0};
    bool cleared = false;
    BloodTracker t;
    require(!paint(t, 100, true) && t.size() == 0, "A bullet hole was taken for blood");
    // A hit with its wound's sprites: thrown from there, once.
    t.noteSprites({{{100, 0, 50}, 4, 1}});
    require(paint(t, 100, false) && t.size() == 1, "A stain's pieces were not one stain");
    const auto hits = t.update(.016, eye, forward, cleared);
    require(hits.size() == 1 && !hits[0].settled && hits[0].origin[2] == 50 && hits[0].normal[2] > .99f &&
                std::fabs(hits[0].position[0] - 100) < .01f && std::fabs(hits[0].position[1] - 50) < .01f &&
                std::fabs(hits[0].radius - 16) < .01f,
            "A hit was not where its stain is");
    for (int i = 0; i < 50; ++i)
      require(paint(t, 100, false) && t.update(.016, eye, forward, cleared).empty() && !cleared, "A stain was thrown again");
    // One without a wound was there before it was seen.
    size_t settled = 0;
    for (int i = 0; i < 20; ++i) {
      paint(t, 100, false), paint(t, 300, false);
      for (const auto &h : t.update(.016, eye, forward, cleared))
        settled += h.settled;
    }
    require(settled == 1, "An old stain was not told as one");
    // The map's own blood, and old blood far away, stay the engine's.
    BloodTracker of;
    of.setMapStains({{100, 50, 4}});
    require(!paint(of, 100, false), "A map's own stain was taken from it");
    for (int i = 0; i < 20; ++i) {
      paint(of, 100, false);
      const bool far_ = paint(of, 3000, false);
      require(of.update(.016, eye, forward, cleared).empty() && (i < 8 || !far_), "Blood of the map's, or far away, was thrown");
    }
    t.refuse(hits[0].key);
    require(!paint(t, 100, false) && paint(t, 300, false), "A stain the runtime refused stayed hidden");
    t.update(.016, eye, forward, cleared);
    // Out of view: kept. In plain view and none drawn: cleared, though the view moves.
    const float at[3] = {180, 50, 300}, down[3] = {0, 0, -1}, up[3] = {0, 0, 1};
    paint(t, 100, false), paint(t, 300, false);
    t.update(.016, at, down, cleared);
    for (int i = 0; i < 30; ++i)
      t.update(.016, at, up, cleared), require(!cleared, "Turning away cleared the blood");
    require(t.size() == 2, "Turning away lost stains");
    // The oldest going alone (the engine makes room) clears nothing.
    BloodTracker room;
    paint(room, 100, false);
    room.update(.016, at, down, cleared);
    for (int i = 0; i < 30; ++i) {
      paint(room, 100, false), paint(room, 300, false);
      room.update(.016, at, down, cleared);
    }
    for (int i = 0; i < 30; ++i)
      paint(room, 100, false), room.update(.016, at, down, cleared), require(!cleared, "One stain less cleared all");
    int clearings = 0;
    size_t again = 0;
    for (int i = 0; i < 30; ++i) {
      const float moved[3] = {180 + float(i), 50, 300};
      paint(t, 200, false); // made since
      const auto out = t.update(.016, moved, down, cleared);
      clearings += cleared;
      if (clearings)
        again += out.size();
    }
    require(clearings == 1 && t.size() == 1 && again == 1, "Cleared decals left their blood, or took newer blood along");
  }
  {
    // Steam that hangs about becomes the runtime's after a moment, goes with
    // its sprites, and goes on out of view. A puff of dust is a shot.
    require(steamMaterial("particle/particle_smokegrenade") && steamMaterial("materials\\sprites\\steam1") &&
                !steamMaterial("effects/spark"), "Steam's materials");
    const auto jet = [](float shade) {
      std::vector<SpriteSource> sprites;
      for (int i = 0; i < 120; ++i) {
        SpriteSource p;
        p.position[0] = 100, p.position[1] = float(i % 5), p.position[2] = float(i);
        p.radius = 10 + i * .1f, p.density = .2f, p.shade = shade;
        sprites.push_back(p);
      }
      return sprites;
    };
    SteamTracker t;
    Camera camera;
    camera.forward[0] = 1, camera.cosHalfAngle = .7f;
    bool replaced = false;
    size_t sources = 0;
    for (int i = 0; i < 60; ++i) {
      replaced = t.note(jet(1));
      const auto out = t.update(.02, camera);
      sources = out.size();
      require(i > 12 || !replaced, "Steam's sprites went before it could show");
      for (const auto &o : out)
        require(o.shade == 1 && o.radius >= 10 && (o.group != 0) == (i * .02 >= .8 - 1e-6), "A source of steam was wrong");
    }
    require(replaced && sources > 4 && sources <= 40, "Steam was not taken over");
    for (int i = 0; i < 30; ++i)
      sources = t.update(.02, camera).size();
    require(sources == 0 && t.status().empty(), "Steam outlived its sprites");
    for (int i = 0; i < 120; ++i)
      t.note(jet(.3f)), t.update(.02, camera);
    camera.forward[0] = -1;
    for (int i = 0; i < 100; ++i)
      sources = t.update(.02, camera).size();
    require(sources > 4 && t.status().size() == 1 && t.status()[0].held && t.status()[0].shade < .4f, "Smoke out of view went");
    ShotTracker hits;
    std::vector<Shot> shots;
    camera.forward[0] = 1;
    SpriteSource dust;
    dust.position[0] = 500, dust.radius = 1.5f, dust.density = .1f;
    hits.noteDust({dust});
    shots = hits.update(.02, camera);
    require(shots.size() == 1 && shots[0].to[0] == 500 && shots[0].from[0] == 0, "A hit ahead was no shot from the eye");
    hits.noteDust({dust});
    shots = hits.update(.02, camera);
    require(shots.empty(), "One hit was two shots");
    // Another on the same place as the last one's puff goes: as many, but smaller.
    dust.radius = 3;
    hits.noteDust({dust});
    require(hits.update(.05, camera).empty(), "A puff that grew was a shot");
    dust.radius = 1.5f;
    hits.noteDust({dust});
    require(hits.update(.05, camera).size() == 1, "A second hit on one place was missed");
    dust.position[1] = 400;
    hits.noteDust({dust});
    shots = hits.update(.02, camera);
    require(shots.empty(), "A hit aside, with no muzzle, was a shot");
    SpriteSource muzzle;
    muzzle.position[1] = 300;
    hits.noteMuzzle({muzzle});
    dust.position[1] = 800;
    hits.noteDust({dust});
    shots = hits.update(.02, camera);
    require(shots.size() == 1 && shots[0].from[1] == 300, "A shot did not begin at its muzzle");
  }
  std::puts("physics effects ok");
}
