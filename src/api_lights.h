#pragma once
// Lights a script makes through the wrapper (Garry's Mod: the `sourcept` Lua
// table, gmod_lua.cpp): Remix lights of every kind the runtime has, kept until
// the script removes them. Positions and sizes are in Source units and
// radiance in the runtime's, as for the wrapper's own lights.
//
// set/remove/clear: any thread (the main thread's Lua). submit: the thread
// that presents.
#include <remix/remix_c.h>

#include <cstdint>
#include <cstdio>
#include <string>

namespace proxy::api_lights {

enum Type : int32_t { kSphere = 1, kRect, kDisk, kCylinder, kDistant, kDome, kTypes };

struct Light {
  int32_t type = kSphere;
  float position[3] = {};
  float radiance[3] = {};
  // direction: where a rect, a disk and a distant light point, and the axis
  // of the shaping. xAxis: a rect's and a disk's first axis, a cylinder's
  // length. yAxis: a rect's and a disk's second. Made unit and orthogonal
  // here; where one is missing, another is chosen.
  float direction[3] = {0, 0, -1}, xAxis[3] = {}, yAxis[3] = {};
  float radius = 4;         // sphere, cylinder
  float width = 16, height = 16; // rect: its sizes; disk: its two diameters
  float length = 32;        // cylinder
  float angle = .53f;       // distant: angular diameter, degrees
  // Shaping (sphere, rect, disk): a cone of coneAngle degrees from the
  // direction (180: none), softened over coneSoftness (0..1) of it, and a
  // focus exponent.
  bool shaped = false;
  float coneAngle = 180, coneSoftness = 0, focus = 0;
  float volumetric = 1; // volumetric radiance scale
  // Dome: turned by yaw degrees about the vertical; texture: a lat-long
  // image's file (empty: the radiance alone).
  float yaw = 0;
  std::string texture;
  // An IES LM-63 profile's text (not for distant and dome lights).
  std::string ies;
};

// False when the light cannot be made (an unknown type, a value that is no
// number or is negative, no size). The light then stays as it was.
bool set(uint64_t id, const Light &light);
void remove(uint64_t id);
void clear();
uint32_t count();

// Creates what changed, draws every light and destroys the removed ones.
// Returns whether a dome is among them (the wrapper's own sky dome then
// stays out: a scene has one).
bool submit(remixapi_Interface &api);

void dumpStatistics(FILE *out);

} // namespace proxy::api_lights
