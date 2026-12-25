#include "physics_effects.h"
#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <cstdlib>

namespace proxy::physics_effects {
namespace {
const char *const kDefaultPrefixes = "sprites/zerogxplode,sprites/fexplo,effects/fire_cloud,effects/explosion";
const char *const kDefaultSmoke = "particle/smokesprites,particle/particle_smokegrenade,particle/particle_noisesphere";
const char *const kDefaultEmbers = "effects/fire_embers";

float distanceSquared(const float a[3], const float b[3]) {
  const float d[3] = {a[0] - b[0], a[1] - b[1], a[2] - b[2]};
  return d[0] * d[0] + d[1] * d[1] + d[2] * d[2];
}
char fold(char c) { return c == '\\' ? '/' : char(std::tolower(static_cast<unsigned char>(c))); }
} // namespace

bool matchesPrefixes(const char *name, const std::string &prefixes) {
  if (!name || !*name)
    return false;
  // "materials/" and a leading slash are not part of a material's name.
  std::string n;
  for (const char *p = name; *p; ++p)
    n += fold(*p);
  if (n.rfind("materials/", 0) == 0)
    n.erase(0, 10);
  while (!n.empty() && n[0] == '/')
    n.erase(0, 1);
  for (size_t begin = 0; begin <= prefixes.size();) {
    const size_t end = std::min(prefixes.find(',', begin), prefixes.size());
    std::string prefix;
    for (size_t i = begin; i < end; ++i)
      if (!std::isspace(static_cast<unsigned char>(prefixes[i])))
        prefix += fold(prefixes[i]);
    if (!prefix.empty() && n.rfind(prefix, 0) == 0)
      return true;
    begin = end + 1;
  }
  return false;
}

bool explosionMaterial(const char *name) {
  static const std::string prefixes = [] {
    const char *v = std::getenv("OPENREMIX_PROXY_FLOW_MATERIALS");
    return std::string(v && *v ? v : kDefaultPrefixes);
  }();
  return matchesPrefixes(name, prefixes);
}

bool emberMaterial(const char *name) {
  static const std::string prefixes = [] {
    const char *v = std::getenv("OPENREMIX_PROXY_FLOW_EMBERS");
    return std::string(v && *v ? v : kDefaultEmbers);
  }();
  return matchesPrefixes(name, prefixes);
}

bool smokeMaterial(const char *name) {
  static const std::string prefixes = [] {
    const char *v = std::getenv("OPENREMIX_PROXY_FLOW_SMOKE");
    return std::string(v && *v ? v : kDefaultSmoke);
  }();
  return matchesPrefixes(name, prefixes);
}

std::vector<SpriteSource> spriteSources(const particles::Vertex *vertices, uint32_t count,
                                        const float (*toWorld)[4], float gain, bool fire, bool useAlpha) {
  std::vector<SpriteSource> out;
  if (!vertices || !count)
    return out;
  const uint32_t per = count % 4 == 0 ? 4 : count;
  for (uint32_t first = 0; first + per <= count; first += per) {
    float low[3] = {1e30f, 1e30f, 1e30f}, high[3] = {-1e30f, -1e30f, -1e30f};
    float brightness = 0, alpha = 0;
    bool valid = true;
    for (uint32_t i = first; i < first + per; ++i) {
      const auto &v = vertices[i];
      float p[3];
      for (int r = 0; r < 3; ++r)
        p[r] = toWorld ? toWorld[r][0] * v.position[0] + toWorld[r][1] * v.position[1] + toWorld[r][2] * v.position[2] +
                             toWorld[r][3]
                       : v.position[r];
      for (int r = 0; r < 3; ++r) {
        valid &= std::isfinite(p[r]);
        low[r] = std::min(low[r], p[r]), high[r] = std::max(high[r], p[r]);
      }
      // D3DCOLOR: B, G, R, A in memory; sRGB-encoded rgb. Rec. 709 luminance.
      const float red = std::pow(float((v.color >> 16) & 255) / 255, 2.2f);
      const float green = std::pow(float((v.color >> 8) & 255) / 255, 2.2f);
      const float blue = std::pow(float(v.color & 255) / 255, 2.2f);
      brightness += (.2126f * red + .7152f * green + .0722f * blue) / float(per);
      alpha += float(v.color >> 24) / 255 / float(per);
    }
    if (!valid)
      continue;
    SpriteSource source;
    float extent = 0;
    for (int r = 0; r < 3; ++r) {
      source.position[r] = (low[r] + high[r]) * .5f;
      extent = std::max(extent, (high[r] - low[r]) * .5f);
    }
    // A camera-facing square's widest axis spans its side (or its diagonal,
    // turned): half its size is about the half extent.
    source.radius = extent;
    source.density = fire ? brightness * std::max(gain, 1.f) * (useAlpha ? alpha : 1.f) : alpha;
    source.density = std::min(source.density, 4.f);
    if (source.radius > 0 && source.density > 1e-3f)
      out.push_back(source);
  }
  return out;
}

uint64_t ExplosionTracker::groupAt(const float position[3]) const {
  std::lock_guard<std::mutex> lock(m_mutex);
  for (auto it = m_recent.rbegin(); it != m_recent.rend(); ++it)
    if (it->groupUntil > m_time && distanceSquared(it->position, position) < 4 * it->radius * it->radius)
      return it->group;
  return 0;
}

bool ExplosionTracker::active() const {
  std::lock_guard<std::mutex> lock(m_mutex);
  for (const auto &r : m_recent)
    if (r.groupUntil > m_time)
      return true;
  return false;
}

void ExplosionTracker::noteMaterial(const float position[3], float extent) {
  if (!std::isfinite(position[0]) || !std::isfinite(position[1]) || !std::isfinite(position[2]))
    return;
  std::lock_guard<std::mutex> lock(m_mutex);
  if (m_notes.size() < 256)
    m_notes.push_back({{position[0], position[1], position[2]}, std::isfinite(extent) ? extent : 0.f});
}

bool ExplosionTracker::cooling(const float position[3]) const {
  for (const auto &r : m_recent)
    if (r.until > m_time && distanceSquared(r.position, position) < m_settings.cooldownDistance * m_settings.cooldownDistance)
      return true;
  return false;
}

void ExplosionTracker::log(uint64_t frame, std::string what) {
  m_decisions.push_back({frame, std::move(what)});
  if (m_decisions.size() > 64)
    m_decisions.erase(m_decisions.begin());
}

std::vector<Explosion> ExplosionTracker::update(uint64_t frame, double seconds, const std::vector<DLightSample> &dlights) {
  std::lock_guard<std::mutex> lock(m_mutex);
  m_time += std::max(seconds, 0.0);
  std::vector<Explosion> out;
  const auto &s = m_settings;
  char line[256];
  auto confirm = [&](const float position[3], float radius, uint64_t light, const char *why) {
    Explosion e;
    std::copy(position, position + 3, e.position);
    e.radius = radius;
    // A grenade's dlight is about 300 units wide, its fireball about 150.
    e.energy = std::clamp(radius / s.defaultRadius, .3f, 4.f);
    e.light = light;
    e.group = m_nextGroup++;
    out.push_back(e);
    m_recent.push_back({{position[0], position[1], position[2]}, radius, m_time + s.cooldownSeconds,
                        m_time + std::max(s.groupSeconds, s.cooldownSeconds), e.group});
    ++m_confirmed;
    std::snprintf(line, sizeof(line), "explosion at (%.0f %.0f %.0f) radius %.0f energy %.2f: %s", position[0],
                  position[1], position[2], radius, e.energy, why);
    log(frame, line);
  };
  m_recent.erase(std::remove_if(m_recent.begin(), m_recent.end(), [&](const Recent &r) { return r.groupUntil <= m_time; }),
                 m_recent.end());

  // New warm, wide dlights.
  std::vector<uint64_t> present;
  present.reserve(dlights.size());
  for (const auto &d : dlights) {
    present.push_back(d.hash);
    if (std::find(m_previous.begin(), m_previous.end(), d.hash) != m_previous.end())
      continue;
    const float red = d.color[0];
    if (!(d.radius >= s.candidateRadius) || !(red > 0) || d.color[1] > red * 1.05f || d.color[2] > red * s.warmth)
      continue;
    m_candidates.push_back({d, 0});
  }
  // The runtime lights what lights an explosion: the dlights within a recent
  // one's reach, while they last.
  m_replaced.clear();

  // Candidates confirmed by a material within their radius.
  for (auto it = m_candidates.begin(); it != m_candidates.end();) {
    bool matched = false;
    for (const auto &n : m_notes)
      if (distanceSquared(n.position, it->light.position) < it->light.radius * it->light.radius) {
        matched = true;
        break;
      }
    if (matched) {
      if (!cooling(it->light.position))
        confirm(it->light.position, std::clamp(it->light.radius * .5f, 64.f, 600.f), it->light.hash, "dlight and material");
      // Its materials belong to it.
      const float reach = std::max(it->light.radius, s.materialReach);
      m_notes.erase(std::remove_if(m_notes.begin(), m_notes.end(),
                                   [&](const Note &n) { return distanceSquared(n.position, it->light.position) < reach * reach; }),
                    m_notes.end());
      it = m_candidates.erase(it);
      continue;
    }
    if (++it->frames >= s.confirmFrames) {
      std::snprintf(line, sizeof(line), "dlight at (%.0f %.0f %.0f) radius %.0f: no explosion material (a muzzle flash?)",
                    it->light.position[0], it->light.position[1], it->light.position[2], it->light.radius);
      log(frame, line);
      it = m_candidates.erase(it);
      continue;
    }
    ++it;
  }

  // Materials alone: clusters seen confirmFrames frames in a row.
  for (auto &c : m_clusters)
    c.seenThisFrame = false;
  for (const auto &n : m_notes) {
    if (cooling(n.position))
      continue; // a recent explosion's own sprites
    Cluster *near = nullptr;
    for (auto &c : m_clusters) {
      const float centre[3] = {c.centre(0), c.centre(1), c.centre(2)};
      if (distanceSquared(centre, n.position) < s.materialReach * s.materialReach) {
        near = &c;
        break;
      }
    }
    if (!near) {
      m_clusters.emplace_back();
      near = &m_clusters.back();
    }
    for (int a = 0; a < 3; ++a)
      near->sum[a] += n.position[a];
    near->extent = std::max(near->extent, n.extent);
    ++near->draws;
    near->seenThisFrame = true;
  }
  for (auto it = m_clusters.begin(); it != m_clusters.end();) {
    if (!it->seenThisFrame) {
      it = m_clusters.erase(it);
      continue;
    }
    if (++it->frames >= s.confirmFrames) {
      const float centre[3] = {it->centre(0), it->centre(1), it->centre(2)};
      if (!cooling(centre))
        confirm(centre, std::clamp(it->extent > 0 ? it->extent : s.defaultRadius, 64.f, 600.f), 0, "material alone");
      it = m_clusters.erase(it);
      continue;
    }
    ++it;
  }
  m_notes.clear();

  for (const auto &d : dlights)
    for (const auto &r : m_recent)
      if (distanceSquared(d.position, r.position) < std::max(r.radius * 2, s.cooldownDistance) *
                                                        std::max(r.radius * 2, s.cooldownDistance) &&
          d.color[0] > 0 && d.color[2] <= d.color[0] * s.warmth) {
        m_replaced.push_back(d.hash);
        break;
      }
  m_previous.swap(present);
  return out;
}

bool ExplosionTracker::replacedLight(uint64_t hash) const {
  std::lock_guard<std::mutex> lock(m_mutex);
  return std::find(m_replaced.begin(), m_replaced.end(), hash) != m_replaced.end();
}

std::vector<Decision> ExplosionTracker::decisions() const {
  std::lock_guard<std::mutex> lock(m_mutex);
  return m_decisions;
}

bool splashMaterial(const char *name) {
  static const std::string prefixes = [] {
    const char *v = std::getenv("OPENREMIX_PROXY_SPLASH_MATERIALS");
    return std::string(v && *v ? v : "effects/splash1,effects/splash2,effects/splash3,effects/splash4,effects/slime1");
  }();
  // The rings on the surface stay the game's, whatever the prefixes.
  if (matchesPrefixes(name, "effects/splashwake,effects/splashring"))
    return false;
  return matchesPrefixes(name, prefixes);
}

void SplashTracker::noteSprite(const float position[3], float extent, float surface) {
  std::lock_guard<std::mutex> lock(m_mutex);
  if (m_notes.size() >= 512)
    return;
  Note note;
  std::copy(position, position + 3, note.position);
  note.extent = extent;
  note.surface = surface;
  m_notes.push_back(note);
}

bool SplashTracker::cooling(const float position[3]) const {
  for (const auto &r : m_recent) {
    const float reach = std::max(r.reach, m_settings.cooldownDistance);
    if (distanceSquared(r.position, position) <= reach * reach)
      return true;
  }
  return false;
}

void SplashTracker::noteSpawned(const Splash &splash) {
  std::lock_guard<std::mutex> lock(m_mutex);
  Recent r;
  std::copy(splash.position, splash.position + 3, r.position);
  r.reach = splash.radius * 4;
  m_recent.push_back(r);
}

std::vector<Splash> SplashTracker::update(double seconds) {
  std::lock_guard<std::mutex> lock(m_mutex);
  for (auto &r : m_recent)
    r.age += std::max(seconds, 0.0);
  m_recent.erase(std::remove_if(m_recent.begin(), m_recent.end(),
                                [&](const Recent &r) { return r.age > m_settings.cooldownSeconds; }),
                 m_recent.end());
  // The frame's sprites in clusters (a splash draws several: a big one's spread wide, so a
  // sprite joins within the reach plus its own size), each one splash unless one went off
  // there recently (within its size).
  struct Cluster {
    float sum[3] = {}, low[3] = {1e30f, 1e30f, 1e30f}, high[3] = {-1e30f, -1e30f, -1e30f};
    float surface = 0;
    uint32_t count = 0;
  };
  std::vector<Cluster> clusters;
  for (const auto &n : m_notes) {
    Cluster *found = nullptr;
    const float reach = m_settings.clusterReach + n.extent;
    for (auto &c : clusters) {
      const float centre[3] = {c.sum[0] / float(c.count), c.sum[1] / float(c.count), c.sum[2] / float(c.count)};
      if (distanceSquared(centre, n.position) <= reach * reach) {
        found = &c;
        break;
      }
    }
    if (!found) {
      clusters.emplace_back();
      found = &clusters.back();
      found->surface = n.surface;
    }
    for (int k = 0; k < 3; ++k) {
      found->sum[k] += n.position[k];
      found->low[k] = std::min(found->low[k], n.position[k] - n.extent);
      found->high[k] = std::max(found->high[k], n.position[k] + n.extent);
    }
    ++found->count;
  }
  m_notes.clear();
  std::vector<Splash> out;
  for (const auto &c : clusters) {
    Splash s;
    s.position[0] = c.sum[0] / float(c.count);
    s.position[1] = c.sum[1] / float(c.count);
    s.position[2] = c.surface;
    if (cooling(s.position))
      continue;
    // Its reach: across the sprites, and how high they rise above the water.
    const float across = std::max(c.high[0] - c.low[0], c.high[1] - c.low[1]) * .5f;
    const float rise = std::max(c.high[2] - c.surface, 0.f);
    const float size = std::max(across, rise * .5f);
    s.energy = std::clamp(size / std::max(m_settings.unitsPerEnergy, 1.f), .2f, 6.f);
    s.radius = std::clamp(size * .2f, 2.f, 32.f);
    s.kind = 0; // REMIXAPI_SPLASH_IMPACT_EXT
    Recent r;
    std::copy(s.position, s.position + 3, r.position);
    r.reach = size * 1.5f;
    m_recent.push_back(r);
    ++m_spawned;
    out.push_back(s);
  }
  return out;
}

uint32_t SplashTracker::spawned() const {
  std::lock_guard<std::mutex> lock(m_mutex);
  return m_spawned;
}

} // namespace proxy::physics_effects
