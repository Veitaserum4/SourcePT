#include "sky_mesh_clip.h"
#include "cubemap_overrides.h"
#include "cubemap_receivers.h"
#include "source_lights.h"
#include "bsp_world.h"
#include "bake_charts.h"
#include "bake_materials.h"
#include "refract_native.h"

#include "engine_lights.h"
#include "game.h"
#include "lzma_source.h"
#include "source_fs.h"
#include "texture_categories.h"
#include "texture_formats.h"
#include "sky_texture.h"

#define XXH_INLINE_ALL
#include "xxhash.h"

#include <windows.h>

#include <remix/remix_native_ext.h>
#include <remix/remix_bake_ext.h>

#include <algorithm>
#include <atomic>
#include <memory>
#include <mutex>
#include <array>
#include <cfloat>
#include <cmath>
#include <cstring>
#include <map>
#include <sstream>
#include <unordered_map>
#include <deque>
#include <functional>
#include <unordered_set>
#include <vector>

namespace proxy::bsp {
namespace {

// --- BSP (version 21, Left 4 Dead 2 lump order) -----------------------------
// Portal 2's maps are L4D2's format (v21, sprp v9 placements of 72 bytes, the
// same lump versions, HDR lighting only) with the standard lump_t order.
// INFRA's are Portal 2's under the number 22 (every lump and game lump of its
// maps has the v21 version and record size).
enum Lump {
  kEntities = 0,
  kPlanes = 1,
  kTexData = 2,
  kVertexes = 3,
  kVisibility = 4,
  kNodes = 5,
  kTexInfo = 6,
  kFaces = 7,
  kVertNormals = 30,
  kVertNormalIndices = 31,
  kLeafs = 10,
  kLeafFaces = 16,
  kEdges = 12,
  kSurfEdges = 13,
  kModels = 14,
  kDispInfo = 26,
  kDispVerts = 33,
  kGameLump = 35,
  kLeafWaterData = 36,
  kPakfile = 40,
  kCubemaps = 42,
  kTexDataStringData = 43,
  kTexDataStringTable = 44,
  kOverlays = 45,
  kWorldLights = 15,
  kWorldLightsHdr = 54,
};
// texinfo_t::flags
constexpr int32_t kSurfSky2D = 0x2, kSurfSky = 0x4, kSurfTrans = 0x10, kSurfNoDraw = 0x80, kSurfHint = 0x100,
                  kSurfSkip = 0x200;

#pragma pack(push, 1)
struct Plane {
  float normal[3], dist;
  int32_t type;
};
struct Face {
  uint16_t plane;
  uint8_t side, onNode;
  int32_t firstEdge;
  int16_t numEdges, texInfo, dispInfo, fogVolume;
  uint8_t styles[4];
  int32_t lightOffset;
  float area;
  int32_t lightmapMins[2], lightmapSize[2], origFace;
  uint16_t numPrims, firstPrim;
  uint32_t smoothingGroups;
};
struct TexInfo {
  float textureVecs[2][4], lightmapVecs[2][4];
  int32_t flags, texData;
};
struct TexData {
  float reflectivity[3];
  int32_t nameId, width, height, viewWidth, viewHeight;
};
struct Node {
  int32_t plane, children[2];
  int16_t mins[3], maxs[3];
  uint16_t firstFace, numFaces;
  int16_t area, padding;
};
struct Leaf {
  int32_t contents;
  int16_t cluster, areaFlags;
  int16_t mins[3], maxs[3];
  uint16_t firstLeafFace, numLeafFaces, firstLeafBrush, numLeafBrushes;
  int16_t waterData, padding;
};
struct LeafWater {
  float surfaceZ, minZ;
  int16_t surfaceTexInfo, padding;
};
struct Model {
  float mins[3], maxs[3], origin[3];
  int32_t headNode, firstFace, numFaces;
};
struct DispInfo {
  float start[3];
  int32_t firstVert, firstTri, power, minTess;
  float smoothingAngle;
  int32_t contents;
  uint16_t face;
  uint8_t rest[176 - 38];
};
struct DispVert {
  float vector[3], dist, alpha;
};
struct Overlay {
  int32_t id;
  int16_t texInfo;
  uint16_t faceCountAndRenderOrder;
  int32_t faces[64];
  float u[2], v[2];
  float uvPoints[4][3]; // corners in the (U, V) basis; z holds U's components
  float origin[3], normal[3];
};
#pragma pack(pop)
static_assert(sizeof(Face) == 56 && sizeof(TexInfo) == 72 && sizeof(TexData) == 32 && sizeof(Node) == 32 &&
                  sizeof(Leaf) == 32 && sizeof(Model) == 48 && sizeof(DispInfo) == 176 && sizeof(DispVert) == 20 && sizeof(Overlay) == 352,
              "BSP layouts");

// The map file, its lumps read as they are asked for: most of it is the
// pakfile and baked lighting, which nothing here wants in memory. (All of a
// 150 MiB map in one block, and its pakfile copied out of it, ran a 32-bit
// game out of address space at a map change.)
class Bsp {
public:
  std::shared_ptr<const fs::File> file;
  bool open(std::shared_ptr<const fs::File> map) {
    file = std::move(map);
    if (!file) {
      error = "cannot open the map file";
      return false;
    }
    if (file->size() < sizeof(header) || !file->read(0, header, sizeof(header)) ||
        std::memcmp(header, "VBSP", 4) != 0) {
      error = "not a VBSP file";
      return false;
    }
    int32_t version = 0;
    std::memcpy(&version, header + 4, 4);
    if (version < 19 || version > 22) {
      error = "BSP version not 19 to 22";
      return false;
    }
    // lump_t is {fileofs, filelen, version, fourCC} up to v20 (GMod maps).
    // Left 4 Dead 2's v21 puts the version first; other v21 maps (TF2, CS:GO
    // era, Portal 2's) keep the standard order. As NikNaks: a first field of
    // at most 8 in lump 0 (planes) is a version, not a file offset.
    int32_t first;
    std::memcpy(&first, header + 8, 4);
    versionFirst = version == 21 && first >= 0 && first <= 8;
    return true;
  }
  bool versionFirst = false;
  const char *error = "not read"; // why open failed
  // A lump's place in the file (as stored: compressed or not).
  bool span(int index, size_t &offset, size_t &length) const {
    int32_t fields[4];
    std::memcpy(fields, header + 8 + index * 16, 16);
    const int32_t ofs = versionFirst ? fields[1] : fields[0], len = versionFirst ? fields[2] : fields[1];
    offset = size_t(ofs);
    length = size_t(len);
    return ofs >= 0 && len >= 0 && uint64_t(offset) + length <= file->size();
  }
  // Kept from its first use on (the pointers stay good as long as the map
  // does). Compressed lumps ("LZMA": TF2's and other newer maps) are decoded;
  // one that does not decode, or cannot be read, is missing.
  template <typename T> std::pair<const T *, size_t> lump(int index) const {
    auto &kept = lumps[size_t(index)];
    if (!kept.read) {
      kept.read = true;
      size_t offset, length;
      kept.present = span(index, offset, length) && file->read(offset, length, kept.data);
      if (kept.present && length >= 4 && std::memcmp(kept.data.data(), "LZMA", 4) == 0) {
        std::vector<uint8_t> decoded;
        kept.present = lzma::decodeSource(kept.data.data(), length, decoded) && !decoded.empty();
        kept.data = std::move(decoded);
      }
    }
    if (!kept.present || kept.data.size() % sizeof(T))
      return {nullptr, 0};
    // An empty lump is there all the same.
    static const T none{};
    return {kept.data.empty() ? &none : reinterpret_cast<const T *>(kept.data.data()), kept.data.size() / sizeof(T)};
  }
  // A game lump's bytes, which its directory places in the file: `size` of
  // them, or an LZMA blob (its own header has its length) that decodes to them.
  bool gameLump(size_t offset, size_t size, bool compressed, std::vector<uint8_t> &out) const {
    if (!compressed)
      return file->read(offset, size, out);
    uint32_t blob[3]; // "LZMA", decoded size, stored size; then 5 bytes of properties
    std::vector<uint8_t> stored;
    return file->read(offset, blob, sizeof(blob)) &&
           file->read(offset, size_t(std::min<uint64_t>(uint64_t(blob[2]) + 17, file->size() - offset)), stored) &&
           lzma::decodeSource(stored.data(), stored.size(), out);
  }
  int32_t lumpVersion(int index) const {
    int32_t v;
    std::memcpy(&v, header + 8 + index * 16 + (versionFirst ? 0 : 8), 4);
    return v;
  }

private:
  struct Kept {
    bool read = false, present = false;
    std::vector<uint8_t> data;
  };
  uint8_t header[1036] = {};
  mutable std::array<Kept, 64> lumps;
};

// --- Materials (VMT) and texture hashes (VTF) --------------------------------
struct KeyValues {
  std::string shader;
  std::string shaderAsWritten; // lowercase, before stockShaderName ("sdk_lightmappedgeneric")
  std::map<std::string, std::string> values;                 // top level, lowercase keys
  std::map<std::string, std::map<std::string, std::string>> blocks; // top-level sub-blocks (patch insert/replace)
};

std::string lower(std::string s) {
  for (auto &c : s)
    c = c == '\\' ? '/' : char(std::tolower(static_cast<unsigned char>(c)));
  return s;
}

// A material's texture file. Source drops an extension the VMT spells out
// ("$basetexture" "models/props_mvm/sack_flat.vtf"), whichever it is: Portal 2's fractured glass names its
// tint "models\props_destruction\glass_192x128_B_frosted_002b.vmt" and is drawn with the .vtf of that name.
std::string vtfPath(const std::string &name) {
  std::string path = lower(name);
  for (const char *extension : {".vtf", ".vmt", ".tga"})
    if (path.size() > 4 && path.compare(path.size() - 4, 4, extension) == 0) {
      path.resize(path.size() - 4);
      break;
    }
  return "materials/" + path + ".vtf";

}

bool parseKeyValues(const std::string &text, KeyValues &out) {
  std::vector<std::string> tokens;
  for (size_t i = 0; i < text.size();) {
    const char c = text[i];
    if (std::isspace(static_cast<unsigned char>(c))) {
      ++i;
    } else if (c == '/' && i + 1 < text.size() && text[i + 1] == '/') {
      while (i < text.size() && text[i] != '\n')
        ++i;
    } else if (c == '{' || c == '}') {
      tokens.emplace_back(1, c);
      ++i;
    } else if (c == '"') {
      const size_t end = text.find('"', i + 1);
      tokens.push_back(text.substr(i + 1, (end == std::string::npos ? text.size() : end) - i - 1));
      tokens.back().insert(0, 1, '\x01'); // quoted: never a brace
      i = end == std::string::npos ? text.size() : end + 1;
    } else {
      size_t end = i;
      while (end < text.size() && !std::isspace(static_cast<unsigned char>(text[end])) && text[end] != '{' &&
             text[end] != '}' && text[end] != '"')
        ++end;
      tokens.push_back(text.substr(i, end - i));
      i = end;
    }
  }
  auto plain = [](std::string t) { return !t.empty() && t[0] == '\x01' ? t.substr(1) : t; };
  if (tokens.size() < 2 || tokens[1] != "{")
    return false;
  // Mapbase's game shaders ("SDK_LightmappedGeneric") as the stock ones.
  out.shader = lower(game::stockShaderName(plain(tokens[0]).c_str()));
  out.shaderAsWritten = lower(plain(tokens[0]));
  size_t i = 2;
  // Skips a block whose '{' was consumed.
  auto skip = [&]() {
    for (int depth = 1; i < tokens.size() && depth > 0; ++i)
      depth += tokens[i] == "{" ? 1 : tokens[i] == "}" ? -1 : 0;
  };
  while (i < tokens.size() && tokens[i] != "}") {
    const std::string key = lower(plain(tokens[i++]));
    if (i >= tokens.size())
      break;
    if (tokens[i] == "{") {
      ++i;
      auto &block = out.blocks[key];
      while (i < tokens.size() && tokens[i] != "}") {
        const std::string k = lower(plain(tokens[i++]));
        if (i >= tokens.size())
          break;
        if (tokens[i] == "{") {
          // A nested block: its name, and its values as "name.key" ("proxies"
          // { "animatedtexture" { "animatedtextureframerate" "30" } }).
          ++i;
          block.emplace(k, std::string());
          while (i < tokens.size() && tokens[i] != "}") {
            const std::string kk = lower(plain(tokens[i++]));
            if (i >= tokens.size())
              break;
            if (tokens[i] == "{") {
              ++i;
              skip();
            } else {
              block[k + "." + kk] = plain(tokens[i++]);
            }
          }
          ++i;
        } else {
          block[k] = plain(tokens[i++]);
        }
      }
      ++i;
    } else {
      out.values[key] = plain(tokens[i++]);
    }
  }
  return true;
}

// A material's top-level values, with patch materials (cubemap and water
// variants the compiler writes into the pakfile) applied onto their include.
bool loadMaterial(const std::string &name, KeyValues &out, int depth = 0) {
  std::vector<uint8_t> bytes;
  std::string path = lower(name);
  if (path.rfind("materials/", 0) != 0)
    path = "materials/" + path;
  if (path.size() < 4 || path.compare(path.size() - 4, 4, ".vmt") != 0)
    path += ".vmt";
  if (depth > 4 || !fs::read(path, bytes))
    return false;
  KeyValues kv;
  if (!parseKeyValues(std::string(bytes.begin(), bytes.end()), kv))
    return false;
  // Hardware conditionals (">=dx90_20b" { ... }): every "at least" level holds
  // here, as on any DX9 hardware; "<" blocks are for older hardware.
  for (auto &[condition, block] : kv.blocks)
    if (condition.size() > 3 && condition[0] == '>' && condition.find("dx") != std::string::npos)
      for (auto &[k, v] : block)
        kv.values[k] = v;
#if defined(PROXY_GAME_SDK2013SP_X32)
  // The shader's DX9 fallback block, as the material system merges it
  // ("SDK_LightmappedGeneric_HDR_DX9", else "..._DX9"; HDR is on): Half-Life
  // 2's materials keep their normal map and reflection mask there (metal/
  // citadel_metalwall077a), without which a strong reflection over a dark
  // base read as polished metal across Entropy : Zero 2's Combine walls.
  for (const char *suffix : {"_hdr_dx9", "_dx9"})
    if (const auto block = kv.blocks.find(kv.shaderAsWritten + suffix); block != kv.blocks.end()) {
      for (auto &[k, v] : block->second)
        kv.values[k] = v;
      break;
    }
#endif
  if (kv.shader != "patch") {
    out = std::move(kv);
    return true;
  }
  if (!loadMaterial(kv.values["include"], out, depth + 1))
    return false;
  for (const char *section : {"insert", "replace"})
    for (auto &[k, v] : kv.blocks[section])
      out.values[k] = v;
  return true;
}

// dxvk hashes of a texture's three largest mips as D3D would receive them
// (packed rows; the engine may skip top mips by quality settings). Formats the
// proxy does not upload yield none.
std::vector<uint64_t> textureHashes(const std::string &path, bool engine, bool legacy = false, uint32_t frame = 0) {

  const auto read = [engine](const std::string &file, std::vector<uint8_t> &out, uint64_t offset, uint64_t length) {
    return engine ? fs::engineReadFile(file, out, offset, length) : fs::read(file, out, offset, length);
  };
  std::vector<uint8_t> header;
  uint64_t total = 0;
  if (!(engine ? fs::engineSize(path, total) : fs::size(path, total)) || !read(path, header, 0, 80) || header.size() < 64 ||
      std::memcmp(header.data(), "VTF", 4) != 0)
    return {};
  uint16_t width, height, frames;
  uint32_t flags;
  int32_t format;
  std::memcpy(&width, header.data() + 16, 2);
  std::memcpy(&height, header.data() + 18, 2);
  std::memcpy(&flags, header.data() + 20, 4);
  std::memcpy(&frames, header.data() + 24, 2);
  std::memcpy(&format, header.data() + 52, 4);
  const uint8_t mips = header[56];
  uint32_t blockBytes = 0, pixelBytes = 0;
  // D3D9 has no 24-bit or RGBA-order formats: Source widens/swizzles these
  // to B8G8R8A8 or B8G8R8X8 before the upload the proxy hashes. X is filled
  // with 0xff or 0 depending on the conversion path: both are candidates.
  int convert = 0; // 0 none, 2 RGB888, 3 BGR888, 1 RGBA8888, 4 ABGR8888
  switch (format) {
  case 0: // RGBA8888
    pixelBytes = 4;
    convert = 1;
    break;
  case 1: // ABGR8888
    pixelBytes = 4;
    convert = 4;
    break;
  case 2: // RGB888
  case 3: // BGR888
    pixelBytes = 3;
    convert = format;
    break;
  case 13: // DXT1
  case 20: // DXT1_ONEBITALPHA
    blockBytes = 8;
    break;
  case 14: // DXT3
  case 15: // DXT5
    blockBytes = 16;
    break;
  case 12: // BGRA8888
  case 16: // BGRX8888
    pixelBytes = 4;
    break;
  default:
    return {};
  }
  const uint32_t faces = (flags & 0x4000) ? 6 : 1; // environment maps
  // High-resolution mips are stored smallest first and end the file.
  std::vector<uint64_t> hashes;
  uint64_t end = total;
  for (uint32_t mip = 0; mip < std::min<uint32_t>(3, mips); ++mip) {
    const uint32_t w = std::max(1u, uint32_t(width) >> mip), h = std::max(1u, uint32_t(height) >> mip);
    const uint64_t bytes = blockBytes ? uint64_t((w + 3) / 4) * ((h + 3) / 4) * blockBytes : uint64_t(w) * h * pixelBytes;
    const uint64_t block = bytes * std::max<uint16_t>(frames, 1) * faces;
    if (block > end)
      break;
    // Within a level the frames follow one another (each with its faces);
    // Source uploads each frame of an animated texture as its own texture.
    std::vector<uint8_t> level;
    const uint64_t at = end - block + uint64_t(frame % std::max<uint16_t>(frames, 1)) * faces * bytes;
    if (!read(path, level, at, bytes) || level.size() != bytes)
      break;
    if (!convert) {
      hashes.push_back(legacy ? XXH64(level.data(), level.size(), 0) : XXH3_64bits(level.data(), level.size()));
    } else {
      const size_t pixels = size_t(w) * h;
      std::vector<uint8_t> bgra(pixels * 4);
      for (int fill : {0xff, 0x00}) {
        for (size_t i = 0; i < pixels; ++i) {
          const uint8_t *s = level.data() + i * pixelBytes;
          uint8_t *d = bgra.data() + i * 4;
          if (convert == 4) {
            d[0] = s[1]; d[1] = s[2]; d[2] = s[3]; d[3] = s[0];
            continue;
          }
          const bool rgbOrder = convert != 3;
          d[0] = rgbOrder ? s[2] : s[0];
          d[1] = s[1];
          d[2] = rgbOrder ? s[0] : s[2];
          d[3] = convert == 1 ? s[3] : uint8_t(fill);
        }
        hashes.push_back(legacy ? XXH64(bgra.data(), bgra.size(), 0) : XXH3_64bits(bgra.data(), bgra.size()));
        if (convert == 1 || convert == 4)
          break;
      }
    }
    end -= block;
  }
  return hashes;
}

// Of the index's copy and, when the engine has a different one (a workshop
// addon replacing a stock texture), of that as well.
std::vector<uint64_t> textureHashes(const std::string &name, uint32_t frame = 0) {
  const std::string path = vtfPath(name);
  std::vector<uint64_t> hashes = textureHashes(path, false, false, frame);
  for (uint64_t hash : textureHashes(path, true, false, frame))

    if (std::find(hashes.begin(), hashes.end(), hash) == hashes.end())
      hashes.push_back(hash);
  return hashes;
}

// Dev aid (OPENREMIX_PROXY_DUMP_KEYS=1): a static prop part's mesh key, once,
// to bin/replacement_keys.txt as remix_output's draws' keys ('P').
void noteBspKey(uint64_t key) {
  static const bool dump = [] {
    char v[8] = {};
    return GetEnvironmentVariableA("OPENREMIX_PROXY_DUMP_KEYS", v, sizeof(v)) && v[0] == '1';
  }();
  if (!dump || !key)
    return;
  static std::mutex lock;
  static std::unordered_set<uint64_t> seen;
  std::lock_guard<std::mutex> guard(lock);
  if (!seen.insert(key).second)
    return;
  wchar_t path[MAX_PATH] = {};
  HMODULE self = nullptr;
  GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                     reinterpret_cast<LPCWSTR>(&noteBspKey), &self);
  GetModuleFileNameW(self, path, MAX_PATH);
  std::wstring file(path);
  file = file.substr(0, file.find_last_of(L"\\/") + 1) + L"replacement_keys.txt";
  if (FILE *f = _wfopen(file.c_str(), L"a")) {
    fprintf(f, "P %016llX\n", static_cast<unsigned long long>(key));
    fclose(f);
  }
}

// rtx.conf's categories of a material's base texture, by its hashes
// (candidates). Half-Life 2 RTX's rtx.conf lists the textures' XXH64 hashes
// (remix_output's meshKeyTextureHash): those are looked up as well.
uint32_t textureCategories(const std::string &baseTexture, const std::vector<uint64_t> &candidates) {
  uint32_t found = 0;
  for (uint64_t h : candidates)
    found |= categories::lookup(h);
  if (hl2rtxHashes() && !baseTexture.empty())
    for (const bool engine : {false, true})
      for (uint64_t h : textureHashes(vtfPath(baseTexture), engine, true))
        found |= categories::lookup(h);
  return found;
}

// Whether the runtime has a folder of USD mods to look in (its
// OPENREMIX_MODS_DIRECTORY, or rtx-remix/mods under the working directory):
// without one no prop needs its alternate replacement key read.
bool modsDirectoryExists() {
  static const bool exists = [] {
    wchar_t configured[32768] = {};
    const DWORD count = GetEnvironmentVariableW(L"OPENREMIX_MODS_DIRECTORY", configured, 32768);
    std::error_code error;
    return std::filesystem::is_directory(count && count < 32768 ? std::filesystem::path(configured)
                                                                : std::filesystem::current_path(error) / L"rtx-remix/mods",
                                         error);
  }();
  return exists;
}

// Source water has no stable base texture. Generated packs key it by its
// normal map; older fixed-function packs used dev/dev_monitor for every body.
// Preserve both identities without tying SDK resource IDs to replacement IDs.
std::vector<uint64_t> waterReplacementKeys(const KeyValues &material) {
  char override[32] = {};
  if (GetEnvironmentVariableA("OPENREMIX_PROXY_WATER_KEY", override, sizeof(override))) {
    const auto key = uint64_t(std::strtoull(override, nullptr, 16));
    return key ? std::vector<uint64_t>{key} : std::vector<uint64_t>{};
  }
  std::vector<uint64_t> keys;
  auto append = [&](const std::string &name) {
    const auto path = vtfPath(name);
    for (const bool engine : {false, true})
      for (const bool legacy : {true, false})
        for (const auto key : textureHashes(path, engine, legacy))
          if (key && keys.size() < 32 && std::find(keys.begin(), keys.end(), key) == keys.end())
            keys.push_back(key);
  };
  if (const auto normal = material.values.find("$normalmap"); normal != material.values.end())
    append(normal->second);
  append("dev/dev_monitor");
  return keys;
}

// Whether a texture has an alpha channel as the engine sees it
// (ITexture::IsTranslucent: TEXTUREFLAGS_ONEBITALPHA | EIGHTBITALPHA).
bool textureHasAlpha(const std::string &name) {
  std::vector<uint8_t> header;
  uint32_t flags = 0;
  if (!fs::read(vtfPath(name), header, 0, 64) || header.size() < 24 ||

      std::memcmp(header.data(), "VTF", 4) != 0)
    return false;
  std::memcpy(&flags, header.data() + 20, 4);
  return (flags & 0x3000) != 0;
}

// A texture's size, as its file has it. False: no such file.
bool textureSize(const std::string &name, float size[2]) {
  const std::string path = vtfPath(name);
  std::vector<uint8_t> header;
  if ((!fs::read(path, header, 0, 64) || header.size() < 24) &&
      (!fs::engineReadFile(path, header, 0, 64) || header.size() < 24))
    return false;
  uint16_t dimensions[2];
  std::memcpy(dimensions, header.data() + 16, 4);
  if (std::memcmp(header.data(), "VTF", 4) != 0 || !dimensions[0] || !dimensions[1])
    return false;
  size[0] = dimensions[0], size[1] = dimensions[1];
  return true;
}

// Whether a texture specifies point sampling (TEXTUREFLAGS_POINTSAMPLE = 0x1).
bool texturePointSample(const std::string &name) {
  const std::string path = vtfPath(name);
  std::vector<uint8_t> header;
  if ((!fs::read(path, header, 0, 64) || header.size() < 24) &&
      (!fs::engineReadFile(path, header, 0, 64) || header.size() < 24))
    return false;
  if (std::memcmp(header.data(), "VTF", 4) != 0)
    return false;
  uint32_t flags = 0;
  std::memcpy(&flags, header.data() + 20, 4);
  return (flags & 0x1) != 0;
}

// A texture's mean colour, as stored (0..1, no gamma): its smallest mip, or
// the whole image of one without mips. False for a missing file or a format
// not read here.
bool textureMean(const std::string &name, float rgba[4]) {
  const std::string path = vtfPath(name);

  std::vector<uint8_t> header;
  uint64_t total = 0;
  if (!fs::size(path, total) || !fs::read(path, header, 0, 80) || header.size() < 64 ||
      std::memcmp(header.data(), "VTF", 4) != 0)
    return false;
  uint16_t width, height, frames;
  uint32_t flags;
  int32_t format;
  std::memcpy(&width, header.data() + 16, 2);
  std::memcpy(&height, header.data() + 18, 2);
  std::memcpy(&flags, header.data() + 20, 4);
  std::memcpy(&frames, header.data() + 24, 2);
  std::memcpy(&format, header.data() + 52, 4);
  const uint32_t mips = std::max<uint32_t>(header[56], 1);
  uint32_t blockBytes = 0, pixelBytes = 0;
  int order[4] = {0, 1, 2, 3}; // where r, g, b, a are in a pixel (-1: none)
  switch (format) {
  case 0: pixelBytes = 4; break;                                             // RGBA8888
  case 1: pixelBytes = 4; order[0] = 3; order[1] = 2; order[2] = 1; order[3] = 0; break; // ABGR8888
  case 2: pixelBytes = 3; order[3] = -1; break;                              // RGB888
  case 3: pixelBytes = 3; order[0] = 2; order[2] = 0; order[3] = -1; break;  // BGR888
  case 12: pixelBytes = 4; order[0] = 2; order[2] = 0; break;                // BGRA8888
  case 16: pixelBytes = 4; order[0] = 2; order[2] = 0; order[3] = -1; break; // BGRX8888
  case 13: case 20: blockBytes = 8; break;                                   // DXT1
  case 14: case 15: blockBytes = 16; break;                                   // DXT3, DXT5
  default: return false;
  }
  if (!width || !height || mips > 16)
    return false;
  const uint32_t faces = (flags & 0x4000) ? 6 : 1;
  auto bytesOf = [&](uint32_t mip) {
    const uint32_t w = std::max(1u, uint32_t(width) >> mip), h = std::max(1u, uint32_t(height) >> mip);
    return blockBytes ? uint64_t((w + 3) / 4) * ((h + 3) / 4) * blockBytes : uint64_t(w) * h * pixelBytes;
  };
  // The mips end the file, smallest first.
  uint64_t all = 0;
  for (uint32_t mip = 0; mip < mips; ++mip)
    all += bytesOf(mip) * std::max<uint16_t>(frames, 1) * faces;
  const uint32_t last = mips - 1;
  const uint32_t w = std::max(1u, uint32_t(width) >> last), h = std::max(1u, uint32_t(height) >> last);
  std::vector<uint8_t> level;
  if (all > total || bytesOf(last) > (64u << 20) || !fs::read(path, level, total - all, bytesOf(last)) ||
      level.size() != bytesOf(last))
    return false;
  if (blockBytes) {
    level = blockBytes == 8 ? formats::decodeBC1(level.data(), w, h)
            : format == 14  ? formats::decodeBC2(level.data(), w, h)
                            : formats::decodeBC3(level.data(), w, h);
    pixelBytes = 4;
  }
  double sum[4] = {};
  const size_t pixels = size_t(w) * h;
  for (size_t i = 0; i < pixels; ++i)
    for (int c = 0; c < 4; ++c)
      sum[c] += order[c] < 0 ? 255.0 : double(level[i * pixelBytes + size_t(order[c])]);
  for (int c = 0; c < 4; ++c)
    rgba[c] = float(sum[c] / (255.0 * double(pixels)));
  return true;
}

// "[r g b]" (floats) or "{r g b}" (0..255), or one number for all three.
bool parseColor(const std::string &text, float out[3]) {
  const size_t digits = text.find_first_of("-.0123456789");
  if (digits == std::string::npos)
    return false;
  float v[3];
  const int n = std::sscanf(text.c_str() + digits, "%f %f %f", &v[0], &v[1], &v[2]);
  if (n < 1)
    return false;
  const float scale = text.find('{') != std::string::npos ? 1.0f / 255 : 1.0f;
  for (int c = 0; c < 3; ++c)
    out[c] = (n >= 3 ? v[c] : v[0]) * scale;
  return true;
}

// What a VMT's material does with its base texture besides being lit: the
// engine's rules (engine_materials reads the same from live materials), with
// the VMT's static values; material proxies do not run for the BSP world.
// maskCandidates: the mask texture's hashes.
// Refract with $localrefract (Portal 2's glass/glasswindow_refract01, the
// lamp behind glass of its test chambers): the shader refracts nothing. It
// shows $basetexture, a picture of what is behind the glass (the lamp's
// tubes), shifted by the normal map and times $refracttint, without
// lighting: a light panel, not a sheet of glass. Left unresolved as a Refract
// material that cannot be imported, it was drawn without a material, a white
// sheet shaded by the room.
// The picture's alpha is where the lamp is (its tubes, soft-edged; a tenth
// around them): what glows is the picture by that alpha, and the dark
// surround is lit by the room, as in the game, where it stays as dark as the
// walls. Emitted whole, the surround was a light grey slab in a dark room.
// The glass over it is a sheet of its own, the path-traced one a Refract
// material gets, with the material's ribs ($normalmap): the lamp's model
// parts are set back by kLampRecess behind it (loadPropModel), and the ribs bend
// the picture as the view moves, which the shader fakes by shifting the
// picture along the normal map. Without a normal map, or a sheet the runtime
// did not make, the lamp stays at its faces, smooth.
constexpr float kLampRecess = 4;
bool localRefract(KeyValues &kv) {
  return kv.shader == "refract" && kv.values.count("$localrefract") && std::atoi(kv.values["$localrefract"].c_str()) != 0 &&
         kv.values.count("$basetexture") && !kv.values["$basetexture"].empty();
}

engine_materials::Shading materialShading(KeyValues &kv, std::vector<uint64_t> &maskCandidates) {
  using engine_materials::Shading;
  Shading out;
  auto number = [&](const char *k) { return kv.values.count(k) ? float(std::atof(kv.values[k].c_str())) : 0.0f; };
  if (localRefract(kv)) {
    out.mode = Shading::SelfIllumBaseAlpha;
    // $refracttint, a gamma value the shader linearizes.
    float tint[3] = {1, 1, 1};
    if (kv.values.count("$refracttint"))
      parseColor(kv.values["$refracttint"], tint);
    for (int c = 0; c < 3; ++c)
      out.tint[c] = std::pow(std::max(tint[c], 0.0f), 2.2f);
    return out;
  }
  const Shading::Mode kind = engine_materials::shaderMode(kv.shader.c_str());
  if (kind == Shading::Unlit) {
    out.mode = Shading::Unlit;
    out.luminous = number("$selfillum") != 0;
    float color[3] = {1, 1, 1}, color2[3] = {1, 1, 1};
    if (kv.values.count("$color"))
      parseColor(kv.values["$color"], color);
    if (kv.values.count("$color2"))
      parseColor(kv.values["$color2"], color2);
    for (int c = 0; c < 3; ++c)
      out.tint[c] = std::pow(std::max(color[c] * color2[c], 0.0f), 2.2f);
    return out;
  }
  if (kind != Shading::SelfIllumBaseAlpha || !kv.values.count("$basetexture"))
    return out;
  const bool vertexLit = kv.shader.rfind("vertexlitgeneric", 0) == 0;
  if (kv.values.count("$selfillumtint"))
    parseColor(kv.values["$selfillumtint"], out.tint);
  for (float &c : out.tint)
    c = std::max(c, 0.0f);
  if (number("$selfillum") != 0) {
    const bool fresnel = vertexLit && number("$selfillumfresnel") != 0;
    if (vertexLit && kv.values.count("$selfillummask")) {
      out.mode = Shading::SelfIllumMask;
      out.mask = lower(kv.values["$selfillummask"]);
      if (const float scale = number("$selfillummaskscale"); scale > 0)
        out.maskScale = scale;
    } else if (textureHasAlpha(kv.values["$basetexture"]) || fresnel) {
      // Without an alpha channel the shaders drop $selfillum.
      out.mode = Shading::SelfIllumBaseAlpha;
    }
    if (out.mode != Shading::Lit && fresnel) {
      float range[3] = {0, 1, 1};
      if (kv.values.count("$selfillumfresnelminmaxexp"))
        parseColor(kv.values["$selfillumfresnelminmaxexp"], range);
      out.maskScale *= engine_materials::fresnelShare(range[0], range[1], range[2]);
      if (!(out.maskScale > 0))
        out.mode = Shading::Lit;
    }
  } else if (vertexLit && number("$selfillum_envmapmask_alpha") != 0 && kv.values.count("$envmapmask")) {
    out.mode = Shading::SelfIllumMaskAlpha;
    out.mask = lower(kv.values["$envmapmask"]);
    out.maskScale = 8;
  }
  if (out.mode == Shading::SelfIllumMask && ambientSelfIllumination(out.mask, out.tint, out.maskScale)) {
    out.mode = Shading::Lit;
    out.mask.clear();
  }
  if (!out.mask.empty())
    maskCandidates = textureHashes(out.mask);
  return out;
}

// A VMT's PBR conversion (pbr_rules), from its static values.
pbr::Material materialPbr(KeyValues &kv) {
  auto text = [&](const char *k) {
    const auto it = kv.values.find(k);
    return it == kv.values.end() ? std::string() : lower(it->second);
  };
  auto number = [&](const char *k) {
    const auto it = kv.values.find(k);
    return it == kv.values.end() ? 0.0f : float(std::atof(it->second.c_str()));
  };
  pbr::Inputs in;
  in.shader = kv.shader;
  const auto &proxies = kv.blocks["proxies"];
  in.isExoPbr = (pbr::isScreenspacePbr(in.shader) && (kv.values.count("$texture1") || kv.values.count("$texture2"))) ||
                proxies.count("exopbr") != 0;

  in.base = text("$basetexture");
  in.bump = text("$bumpmap");

  if (in.isExoPbr) {
    in.arm = text("$texture1");
    if (in.bump.empty())
      in.bump = text("$texture2");
  }

  in.envmapMask = text("$envmapmask");
  in.phongExponentTexture = text("$phongexponenttexture");
  in.ssbump = number("$ssbump") != 0;
  in.phong = number("$phong") != 0;
  in.envmap = !text("$envmap").empty();
  in.baseAlphaPhongMask = number("$basemapalphaphongmask") != 0;
  in.baseAlphaEnvmapMask = number("$basealphaenvmapmask") != 0;
  in.normalAlphaEnvmapMask = number("$normalmapalphaenvmapmask") != 0;
  in.envmapSphere = number("$envmapsphere") != 0;
  in.envmapMode = number("$envmapmode") != 0;
  in.phongExponent = number("$phongexponent");
  if (kv.values.count("$envmaptint"))
    in.hasEnvmapTint = parseColor(kv.values["$envmaptint"], in.envmapTint);
  in.phongAlbedoTint = number("$phongalbedotint") != 0;
  in.blendTintByBaseAlpha = number("$blendtintbybasealpha") != 0;
  if (kv.values.count("$color2"))
    in.hasColor2 = parseColor(kv.values["$color2"], in.color2);
  in.mwb = pbr::mwbBase(in.base) || proxies.count("mwenvmaptint") || proxies.count("arc9envmaptint");
  if (kv.values.count("$phongboost"))
    in.phongBoost = number("$phongboost");
  in.surfaceProp = text("$surfaceprop");
  in.luminance = textureLuminance;
  return pbr::convert(in);
}

// --- World geometry -----------------------------------------------------------
struct Material {
  std::string name, baseTexture;
  std::optional<cubemaps::CaptureOrigin> captureReference;
  std::vector<uint64_t> candidates; // texture hashes, largest mip first
  // Unlit or self-illuminated (materialShading), and its mask's hashes.
  engine_materials::Shading shading;
  std::vector<uint64_t> maskCandidates;
  bool maskDropped = false; // the mask was never uploaded: lit instead
  // Shown without a map the engine has not uploaded yet (maskDropped,
  // blendDropped), and still asked for whole (submit); completed: the times
  // it was exchanged for the whole material (a mesh with it is rebuilt).
  bool provisional = false;
  uint32_t completed = 0;
  uint32_t categories = 0;
  bool alphaTest = false, modulate = false, blended = false;
  bool additive = false; // an overlay's $additive (a glow painted on a wall)
  float opacity = 1;
  bool noCull = false; // $nocull: Source draws both sides
  // A $localrefract lamp's glass (localRefract): the material of the sheet
  // where its model parts are, which are themselves set back by kLampRecess
  // (-1: none).
  int glassOver = -1;
  bool owned = false; // ref.handle created here (water)
  bool requiresOwned = false; // optical imports cannot fall back to opaque texture lookup
  std::string importFailure;
  // Water: a translucent body of this colour (linear) and measurement
  // distance (remixapi_CameraMediumEXT when the camera is in it).
  bool waterBody = false;
  bool renderTarget = false; // shows one of the engine's targets (_rt_Camera: a func_monitor's screen)
  float waterColor[3] = {}, waterDistance = 0;
  float waterFogEnd = 0; // fades as Source's water fog over this (0: absorbs)
  // Water whose normal map moves along a $flowmap (0: none): the normal map's
  // texture coordinates per world unit, the flow map's per mesh UV. Its faces
  // get materials of their own (flowMapping).
  float flowNormalScale = 0, flowWorldScale = 0;
  uint8_t alphaRef = 179;
  MaterialRef ref;
  bool resolved = false;
  bool pointSample = false;
  // A second layer whose coverage its $blendmodulatetexture shapes per texel
  // (SecondLayer::perTexel): the mask's hashes (none: not modulated) and its
  // transform (blendMask.candidates is set when looked up).
  std::vector<uint64_t> blendMaskCandidates;
  BlendMask blendMask;
  bool blendDropped = false; // the mask was never uploaded: blended by vertex alpha alone
};

struct Geometry {
  std::vector<remixapi_HardcodedVertex> vertices;
  std::vector<uint32_t> indices;
  std::vector<lightmaps::Chart> lightmaps;
};

// Faces sharing a spatial cell and draw state: one mesh (a surface per
// material) and one instance.
struct Group {
  bool sky = false, alphaTest = false;
  // skybox: 3D skybox geometry baked into world space (outside the map's
  // visibility partition). noCull: $nocull materials, seen from both sides.
  bool skybox = false, noCull = false;
  // remixapi_InstanceInfoBackdropEXT role of its own (g_world.backdrop): 2
  // the 3D skybox's pieces inside the map's space, 3 the map's sky faces
  // (portals). 0: none of its own (3D skybox geometry is role 1).
  uint8_t backdrop = 0;
  uint8_t alphaRef = 0;
  uint32_t categories = 0;
  uint64_t id = 0;
  std::map<uint32_t, Geometry> surfaces; // by material index
  remixapi_MeshHandle mesh = nullptr;
  uint32_t builtResolved = ~0u; // resolved materials when last built
};

// One strip of a studio model (LOD 0): the unit the engine draws, so its
// dxvk mesh hash (with the base texture's) keys mod mesh replacements.
struct PropPart {
  // (Its triangles wind clockwise seen from the front, like the map's faces:
  // CullStatistics::propAlong / propAgainst.)
  remixapi_MeshHandle mesh = nullptr;
  int material = -1;
  // In a prop of the path-traced 3D skybox: the material lit by the path
  // tracer (litMaterial). Skybox scenery is UnlitGeneric (tree cards, far
  // buildings), a skybox being drawn without lighting: emitted, it glowed
  // white at night.
  mutable int skyMaterial = -1;
  uint64_t replacementHash = 0;
  uint64_t alternateHash = 0; // with the texture's XXH64 hash (0: none): see loadPropModel
  std::vector<remixapi_HardcodedVertex> loadVertices; // temporary, released after sky placement clipping
  std::vector<float> positions; // model space, for occluders()
  std::vector<uint32_t> indices;
  std::vector<remixapi_HardcodedVertex> vertices; // model space, for clipSkyProp
};
struct PropModel {
  std::vector<PropPart> parts;
  bool engineParts = false; // translucent or ignored meshes the engine still draws
  bool missingBakeOccluders = false;
  uint32_t additiveEngineParts = 0; // camera-only layers do not hide the destination
  std::vector<std::string> engineMaterials;
};
struct Prop {
  float transform[3][4];
  const PropModel *model = nullptr;
  uint64_t id = 0;
  // Seen by the engine's 3D skybox view: drawn by the engine, not here.
  bool skybox = false;
  // A 3D skybox prop baked into world space (path-traced skybox).
  bool skyTraced = false;
  // A detail model (loadDetail), not a static prop: matched against the
  // engine's draws by World::detailModelCells, not propCells.
  bool detail = false;
};

// What loadDetail made of the map's detail props (game lump "dprp").
struct DetailStatistics {
  const char *state = "no detail lump";
  uint32_t version = 0, objects = 0;
  // By type: sprites (by orientation: fixed, screen-aligned made two crossed
  // quads), SHAPE_CROSS, SHAPE_TRI, models.
  uint32_t sprites = 0, screenAligned = 0, crosses = 0, tris = 0, models = 0;
  // Left out: in the 3D skybox, of an unknown type, with an index past the
  // dictionaries or no size, models that did not load.
  uint32_t skippedSky = 0, skippedType = 0, skippedInvalid = 0, skippedModels = 0;
  uint32_t triangles = 0;
  int material = -1; // g_world.materials index of the sprite material
  float textureRatio = 1; // texture width / height (Source stretches V by it)
  // Engine draws dropped (render thread): sprite draws, detail model draws.
  uint64_t droppedSprites = 0, droppedModels = 0;
  // The distance cut (detailCut): cl_detaildist and cl_detailfade as used,
  // whether an env_detail_controller lowered them, and the cut they give.
  float dist = 1200, fade = 400, cut = 0;
  bool controller = false;
  // Units shown at the last frame; visibility changes and the frames with any
  // (since the last dump), and change calls the runtime refused.
  uint32_t shown = 0;
  uint64_t changes = 0, changeFrames = 0, refused = 0;
};

// One detail sprite cell or detail model: what the distance cut shows or
// hides as a whole (submit). Its scene instances while the map's are kept.
struct DetailUnit {
  float center[3] = {};
  bool group = false;
  std::array<int32_t, 3> key{}; // detailGroups key (group)
  uint32_t prop = 0;            // props index (a model)
  bool shown = true;
  std::vector<uint64_t> scene;
};

// info_overlay decals, clipped onto their faces; merged per cell and blend.
struct OverlayGroup {
  bool modulate = false; // DecalModulate: multiplies the surface (DESTCOLOR, SRCCOLOR)
  // $additive: adds to the surface (SRCALPHA, ONE), as a lamp's glow on its
  // wall does (decals/offseclight, de_nuke): a picture on black with no
  // alpha, which blended over the wall was a black square around the lamp.
  // Rasterized over the image like the proxy's other additive draws.
  bool additive = false;
  bool sky = false;
  bool skybox = false, noCull = false; // as Group
  uint64_t id = 0;
  std::map<uint32_t, Geometry> surfaces; // by material index
  remixapi_MeshHandle mesh = nullptr;
  uint32_t builtResolved = ~0u;
};

// The second texture of a two-layer world material (WorldVertexTransition, or
// LightmappedGeneric with $basetexture2), which a displacement's per-vertex
// alpha blends over the first: result = lerp(base, base2, blend). See build().
struct SecondLayer {
  bool present = false;  // the material has a $basetexture2
  bool prepared = false; // material and blend modulation looked up
  int material = -1;    // g_world.materials index of the layer (-1: its texture has no hash)
  // $blendmodulatetexture: blend = smoothstep(g - r, g + r, alpha) per pixel
  // in the game, here per vertex with the texture's mean g (centre) and r
  // (half width). $maskedblending: the texture's g alone.
  bool modulate = false, masked = false;
  float centre = 0.5f, halfWidth = 0.5f;
  // The modulation per texel, as Source has it (the runtime's
  // remixapi_MaterialBlendModulationEXT on the layer's material): the blend
  // stays the vertex alpha. OPENREMIX_PROXY_BLEND_MODULATION=0: per vertex, by
  // the mask's mean (as before).
  bool perTexel = false;
  // $basetexturetransform2: the second texture's coordinates from the first's.
  float uv[2][3] = {{1, 0, 0}, {0, 1, 0}};
  bool uvTransformed = false;
};

// A VMT texture transform ("center .5 .5 scale 1 1 rotate 0 translate 0 0")
// as Source builds it (CMaterialVar matrices: translate by -center, scale,
// rotate about Z by degrees, translate by center + translate), the rows that
// take (u, v, 1) to the coordinates sampled. False: not parsed.
bool parseTextureTransform(const std::string &text, float out[2][3]) {
  float center[2] = {.5f, .5f}, scale[2] = {1, 1}, translate[2] = {0, 0}, rotate = 0;
  std::istringstream in(lower(text));
  std::string word;
  bool any = false;
  while (in >> word) {
    if (word == "center")
      in >> center[0] >> center[1];
    else if (word == "scale")
      in >> scale[0] >> scale[1];
    else if (word == "rotate")
      in >> rotate;
    else if (word == "translate")
      in >> translate[0] >> translate[1];
    else
      return false;
    if (in.fail())
      return false;
    any = true;
  }
  if (!any)
    return false;
  const float r = rotate * 3.14159265f / 180, c = std::cos(r), s = std::sin(r);
  // R S about the centre, then the translation.
  const float m[2][2] = {{c * scale[0], -s * scale[1]}, {s * scale[0], c * scale[1]}};
  for (int row = 0; row < 2; ++row) {
    out[row][0] = m[row][0];
    out[row][1] = m[row][1];
    out[row][2] = center[row] + translate[row] - m[row][0] * center[0] - m[row][1] * center[1];
  }
  return true;
}

// a after b: the rows of (u, v, 1) -> a(b(u, v)).
void composeTransforms(const float a[2][3], const float b[2][3], float out[2][3]) {
  float r[2][3];
  for (int row = 0; row < 2; ++row) {
    r[row][0] = a[row][0] * b[0][0] + a[row][1] * b[1][0];
    r[row][1] = a[row][0] * b[0][1] + a[row][1] * b[1][1];
    r[row][2] = a[row][0] * b[0][2] + a[row][1] * b[1][2] + a[row][2];
  }
  std::memcpy(out, r, sizeof(r));
}

// The inverse of an affine transform's rows (false: singular).
bool invertTransform(const float in[2][3], float out[2][3]) {
  const float det = in[0][0] * in[1][1] - in[0][1] * in[1][0];
  if (std::fabs(det) < 1e-12f)
    return false;
  const float a = in[1][1] / det, b = -in[0][1] / det, c = -in[1][0] / det, d = in[0][0] / det;
  out[0][0] = a;
  out[0][1] = b;
  out[1][0] = c;
  out[1][1] = d;
  out[0][2] = -(a * in[0][2] + b * in[1][2]);
  out[1][2] = -(c * in[0][2] + d * in[1][2]);
  return true;
}
struct LayerStatistics {
  uint32_t materials = 0, noHash = 0, fourWay = 0, modulated = 0, modulateUnread = 0, perTexel = 0;
  uint32_t displacements = 0, layered = 0, flat = 0, withoutTexture = 0;
  uint32_t converted = 0; // second layers with a PBR conversion
  uint32_t baseTriangles = 0, secondTriangles = 0, blendedTriangles = 0;
  uint32_t brushFaces = 0; // two-layer materials on faces without a displacement (no alpha: the first texture)
  float alphaMin = 255, alphaMax = 0;
  std::string names;
};

// What the camera does not see of the map (remixapi_InstanceInfoCameraCullingEXT;
// submit()): orientation of what was built, and the instances marked.
struct CullStatistics {
  // Faces whose dface_t::side is set: their plane already faces the way they
  // do (the normal is not flipped). Fan triangles wound against their face
  // (slivers at collinear vertices), kept. Faces and displacement triangles
  // by which way they wind seen from the face's front.
  uint32_t sideFaces = 0, slivers = 0, clockwise = 0, counterClockwise = 0, degenerate = 0;
  uint32_t dispClockwise = 0, dispCounterClockwise = 0;
  // Overlay polygons: wound like their face as built, re-wound, and with a
  // normal pointing to the back of their face.
  uint32_t overlayKept = 0, overlayRewound = 0, overlayBehind = 0;
  // Static prop triangles: cross(b - a, c - a) along / against their vertex
  // normals (against: clockwise seen from the normals' side).
  uint32_t propAlong = 0, propAgainst = 0, propPartsAlong = 0;
  // Last submit(): instances with back faces hidden, with unseen clusters
  // hidden, two-sided ($nocull), and of the 3D skybox (always seen).
  uint32_t backFaces = 0, visibility = 0, twoSided = 0, skybox = 0, instances = 0;
};

// A water or Refract material's $normalmap, uploaded from its file (the engine's
// own upload is of the frame its proxy shows now): every frame of its largest
// mip, played through one dynamic texture at its AnimatedTexture rate.
struct SurfaceNormal {
  std::string name;
  float requestedFps = 0; // cache identity, including failed/static loads
  uint32_t width = 0, height = 0;
  std::vector<std::vector<uint8_t>> frames; // RGBA8 (kept only when animated)
  float fps = 0;
  uint64_t hash = 0;
  remixapi_TextureHandle texture = nullptr;
  int shown = 0;
};

// A Refract sheet's tint whose frames are played (loadRefract): a dynamic
// texture, its frames as the bytes it is updated with.
struct AnimatedTint {
  remixapi_TextureHandle texture = nullptr;
  uint32_t width = 0, height = 0;
  std::vector<std::vector<uint8_t>> frames; // RGBA8, sRGB-encoded transmittance
  float fps = 0;
  int shown = -1;
};

// A brush entity's model (a submodel of the map, "*N"): its opaque faces in
// model space, a group (one mesh) per draw state: {noCull, alphaRef + 1 or
// 0 without alpha test, categories}.
struct BrushModel {
  int32_t firstFace = 0, numFaces = 0;
  std::map<std::array<int32_t, 3>, Group> groups;
  // Points just off its faces, both sides (model space): where an entity
  // drawing it stands in the map's visibility (brushEntityUnseen).
  std::vector<std::array<float, 3>> probes;
};
// An entity drawing a brush model: a scene instance per group mesh, moved
// and shown or hidden as the engine draws the entity (placeBrushEntities).
struct BrushInstance {
  int32_t model = -1;
  std::vector<uint64_t> scene;
  std::vector<remixapi_MeshHandle> meshes; // what `scene` was added with
  float transform[3][4] = {};
  bool visible = false;
  uint64_t seen = 0; // the view generation it was last drawn at
};
struct World {
  const remixapi_Interface *api = nullptr;
  std::vector<std::unique_ptr<SurfaceNormal>> surfaceNormals; // shared by source name and playback rate
  std::vector<remixapi_TextureHandle> opticalTints;
  std::vector<AnimatedTint> animatedTints; // their textures are in opticalTints
  std::unordered_set<std::string> liveMaterials; // leftToEngine(): lower case, forward slashes
  std::string map;
  std::vector<Material> materials;
  std::vector<uint32_t> bakeMaterials;
  uint64_t bakeMaterialVersion = ~0ull;
  size_t bakeMaterialCount = 0;
  std::unordered_map<std::string, int> materialIndex;
  std::map<std::pair<std::string, int>, PropModel> propModels; // by model path and skin
  std::vector<std::unique_ptr<PropModel>> clippedSkyModels; // stable per-placement ownership
  std::vector<Prop> props;
  // Detail props (loadDetail): sprites by 1024-unit cell, two-faced, one
  // mesh each; the detail models are props, their placements' cells here.
  std::map<std::array<int32_t, 3>, Group> detailGroups;
  std::unordered_map<uint64_t, std::vector<uint32_t>> detailModelCells;
  DetailStatistics detail;
  uint32_t detailMeshes = 0; // detail sprite meshes built (submit)
  std::vector<DetailUnit> detailUnits;
  // Point location at runtime (the camera of a view): BSP tree and leaf areas.
  std::vector<Node> nodes;
  std::vector<Plane> planes;
  std::vector<int16_t> leafAreas;
  std::vector<int> leafWater; // the water material a leaf is in (-1: none)
  std::vector<uint8_t> leafPlayable; // empty, in a cluster, outside the 3D skybox
  int skyArea = -1;
  std::map<std::array<int32_t, 5>, OverlayGroup> overlayGroups;
  // Blended second layers of displacements: decal sheets with per-vertex alpha.
  std::map<std::array<int32_t, 5>, OverlayGroup> layerGroups;
  std::unordered_map<int, SecondLayer> secondLayers; // by base material index
  uint32_t lampFaces = 0; // model parts of lamps behind glass (localRefract): a sheet, the lamp set back
  LayerStatistics layers;
  std::string pbrNames; // statistics: each world material's PBR conversion
  CullStatistics cull;
  std::unordered_map<std::string, int> overlayMaterialIndex;
  uint32_t mirrorMaterials = 0, mirrorDraws = 0; // BSP faces', engine draws' (mirrorMaterial)
  uint32_t overlays = 0, overlayTriangles = 0, waterMaterials = 0, surfaceNormalCount = 0, surfaceNormalAnimated = 0,
           waterDownFaces = 0;
  uint32_t smoothNormals = 0; // corners with authored VRAD normals
  std::string surfaceNormalFailure; // last surface normal map load failure
  // Prop placements by 64-unit cell of their origin, for matching engine draws.
  std::unordered_map<uint64_t, std::vector<uint32_t>> propCells;
  std::map<std::array<int32_t, 6>, Group> groups;
  LoadOptions options;
  bool hasPlayerStart = false;
  SkyboxImages skyboxImages;
  float playerOrigin[3] = {}, playerAngles[3] = {};
  bool skyCamera = false;
  float skyOrigin[3] = {};
  float skyScale = 16;
  // Path-traced 3D skybox (OPENREMIX_PROXY_SKY_TRACE, default on): its faces
  // and props baked into world space, p_world = (p_sky - skyOrigin) * scale,
  // minus what lands inside the playable map (low-detail stand-ins of it).
  bool skyTraced = false;
  float playableMins[3] = {}, playableMaxs[3] = {};
  float skyReach = 0; // farthest traced sky point from the playable bounds' centre
  uint32_t skyPiecesBehind = 0;
  // The 3D skybox as a backdrop (remixapi_InstanceInfoBackdropEXT, where the
  // runtime has it; OPENREMIX_PROXY_SKY_BACKDROP=0 keeps it off): the map's
  // sky faces are portals onto it, and its pieces inside the map's space are
  // kept, seen past a portal only, where they were cut away.
  bool backdrop = false;
  uint32_t skyPortalFaces = 0, skyBehindPieces = 0;
  uint32_t skyTracedTriangles = 0, skyStandInTriangles = 0, skyClippedTriangles = 0, skyTracedProps = 0,
           skyStandInProps = 0, skyCoplanarPieces = 0;
  uint64_t frames = 0;
  // Statistics.
  uint32_t resizedMappings = 0; // materials whose texture is not of the size the map records
  uint32_t faces = 0, displacements = 0, skyFaces = 0, skippedTranslucent = 0, skippedIgnored = 0, keptIgnored = 0, triangles = 0;
  uint32_t propModelsFailed = 0, propParts = 0, skyProps = 0;
  uint32_t skyPropsByLeaf = 0; // of skyProps: told by their leaves (origin in solid)
  // The 3D skybox's props where the engine draws them (in the skybox, at its
  // scale), while the skybox is path traced: those draws repeat the props.
  // whole: the model has no part left to the engine (a palm's translucent
  // fronds are: those draws stay).
  struct SkyPropRows {
    std::array<float, 12> rows;
    bool whole;
  };
  std::vector<SkyPropRows> skyPropRows;
  std::vector<std::string> failedModels;
  std::vector<Light> lights;
  std::vector<std::array<float, 3>> reflectionSeeds;
  Occluders occluders;
  bool occludersBuilt = false;
  // Bumped whenever the instances submit() draws change (meshes built,
  // materials resolved, props found in the 3D skybox); a bridge batch
  // recorded at one version is replayed while it lasts.
  uint64_t submitVersion = 0, batchVersion = ~0ull, stableVersion = ~0ull, stableSince = 0;
  uint64_t receiverRevision = 0; // diagnostic binding generation; not geometry/bake membership
  uint64_t receiverDocumentRevision = ~0ull;
  size_t receiverMaterialCount = 0;
  bool batchValid = false;
  // The same instances as the runtime's scene instances (remix_native_ext.h):
  // added once per version and drawn by one call a frame.
  std::vector<uint64_t> sceneInstances;
  std::vector<uint64_t> bakeInstances; // world-space transport; excludes sky-camera polygons
  std::vector<remixapi_BakeSurfaceChartEXT> bakeCharts;
  uint64_t sceneVersion = ~0ull;
  bool sceneValid = false;
  uint64_t bakeVersion = ~0ull, bakeLights = 0;
  int bakeStatus = -1; // -1 waiting/unsupported runtime; otherwise native API result
  const char *bakeReason = "waiting for retained map inputs";
  uint64_t replayedFrames = 0;
  uint32_t recordings = 0;
  uint32_t styledLights = 0, skyboxLights = 0, otherLights = 0, surfaceLights = 0;
  uint32_t hl2rtxLightKeys = 0; // lights keyed as Half-Life 2 RTX's mod has them (hl2rtxLightKey)
  uint32_t unsealedLights = 0, sealedLights = 0; // unsealLights
  std::string unsealExamples;
  uint32_t styleDrivenLights = 0; // of lights: scaled by their lightstyle
  // func_lod brushes, baked like world faces (lodModels): the server stops
  // sending one outside the player's PVS, and the engine no longer draws it
  // although the camera (or a reflection) still sees it. The positions of
  // their baked faces' corners identify the engine's draws of them.
  std::unordered_set<uint64_t> lodCorners;
  uint32_t lodEntities = 0, lodFaces = 0, lodLeft = 0;
  // Brush entities' models (loadBrushModels), by model index, and the
  // entities placing them (placeBrushEntities), by entity and model.
  std::map<int32_t, BrushModel> brushModels;
  std::unordered_map<uint64_t, BrushInstance> brushInstances;
  uint32_t brushFaces = 0, brushTriangles = 0, brushTranslucentFaces = 0;
  // Models left to the engine: in the 3D skybox, with displacements or water.
  uint32_t brushLeftSky = 0, brushLeftOther = 0, brushLeftScreen = 0;
  uint32_t brushNothing = 0; // no opaque face: triggers, clips, translucent ones
  // Since the last dump: instances added, moved or shown, hidden, removed;
  // runtime calls refused. Shown at the last frame.
  uint64_t brushAdded = 0, brushChanged = 0, brushHidden = 0, brushRemoved = 0, brushRefused = 0;
  // Brush entities kept as they were while the camera cannot see where they
  // stand (last placement), and the map's visibility they are told by: each
  // leaf's cluster and the clusters' potentially visible sets (sendPartition).
  uint32_t brushKeptUnseen = 0;
  std::vector<int32_t> leafClusters;
  std::vector<uint8_t> clusterRows;
  uint32_t clusterCount = 0, clusterRowBytes = 0;
  uint32_t brushShown = 0;
  uint64_t sceneDrawnFrame = ~0ull; // the frame DrawSceneInstancesEXT last ran
} g_world;
bool g_active = false;
// Why the BSP world is inactive, for the statistics (a literal).
std::atomic<const char *> g_inactiveReason{"no map loaded yet"};

// The static props' placements for providesProp(), which other threads call
// (l4d2-rtx's model hook on the game thread while the render thread may be
// loading a map): immutable once published.
struct PropIndex {
  std::unordered_map<uint64_t, std::vector<uint32_t>> cells;
  std::vector<std::array<float, 12>> transforms;
};
std::shared_ptr<const PropIndex> g_propIndex;
std::mutex g_propIndexLock;

// Brush entities, shared with the thread that renders views
// (takeBrushEntity), all under g_brushLock: the map's brush models by first
// face (model index and face count; ready once every group has its mesh),
// and the entities drawn, by entity and model, with the view generations
// they were last drawn at and where: a few, the render thread being behind
// (brushViewReached).
struct BrushIndex {
  struct Entry {
    int32_t model = 0, numFaces = 0;
    bool ready = false;
  };
  std::unordered_map<int32_t, Entry> byFirstFace;
};
struct BrushPlace {
  uint64_t generation = 0; // 0: none
  float transform[3][4] = {};
};
struct BrushSeen {
  int32_t model = 0;
  BrushPlace places[16]; // by generation, modulo
  uint64_t generation = 0; // the last
  // The last place of a view up to `reached`; null when there is none.
  const BrushPlace *at(uint64_t reached) const {
    const BrushPlace *best = nullptr;
    for (const BrushPlace &p : places)
      if (p.generation && p.generation <= reached && (!best || p.generation > best->generation))
        best = &p;
    return best;
  }
};
struct BrushDrawn {
  int32_t model = 0;
  float transform[3][4] = {};
};
std::mutex g_brushLock;
std::unique_ptr<BrushIndex> g_brushIndex;
std::unordered_map<uint64_t, BrushSeen> g_brushSeen;
std::atomic<uint64_t> g_brushGeneration{0};
std::atomic<uint64_t> g_brushReached{0}; // brushViewReached
uint32_t g_brushAhead = 0;               // views the drawing thread was ahead at the last placement (statistics)
// When the render thread last placed brush entities (GetTickCount64): none
// is taken from the engine unless they are being placed.
std::atomic<uint64_t> g_brushPlacedTick{0};
std::atomic<uint64_t> g_brushTaken{0}; // draws taken, since the last dump

void publishPropIndex(std::shared_ptr<const PropIndex> index) {
  std::lock_guard<std::mutex> lock(g_propIndexLock);
  g_propIndex = std::move(index);
}

float dot(const float *a, const float *b) { return a[0] * b[0] + a[1] * b[1] + a[2] * b[2]; }

// The PVS of a cluster (one bit per cluster), empty without visibility data.
std::vector<uint8_t> pvs(const Bsp &bsp, int cluster) {
  const auto [vis, bytes] = bsp.lump<uint8_t>(kVisibility);
  if (!vis || bytes < 4 || cluster < 0)
    return {};
  int32_t clusters;
  std::memcpy(&clusters, vis, 4);
  if (cluster >= clusters || size_t(8 + clusters * 8) > bytes)
    return {};
  int32_t offset;
  std::memcpy(&offset, vis + 4 + cluster * 8, 4);
  std::vector<uint8_t> out(size_t(clusters + 7) / 8, 0);
  size_t at = size_t(offset), c = 0;
  while (c < out.size() && at < bytes) {
    if (vis[at]) {
      out[c++] = vis[at++];
    } else if (at + 1 < bytes) {
      c += vis[at + 1];
      at += 2;
    } else {
      break;
    }
  }
  return out;
}

int leafAt(const Bsp &bsp, const float p[3]) {
  const auto [nodes, nodeCount] = bsp.lump<Node>(kNodes);
  const auto [planes, planeCount] = bsp.lump<Plane>(kPlanes);
  int index = 0;
  for (int guard = 0; index >= 0 && guard < 4096; ++guard) {
    if (size_t(index) >= nodeCount || size_t(nodes[index].plane) >= planeCount)
      return -1;
    const auto &plane = planes[nodes[index].plane];
    index = nodes[index].children[dot(plane.normal, p) - plane.dist >= 0 ? 0 : 1];
  }
  return index < 0 ? -1 - index : -1;
}

std::string materialPath(std::string name);
std::vector<MapDecal> g_mapDecals;

void parseMapCameras(const Bsp &bsp) {
  g_mapDecals.clear();
  const auto [text, length] = bsp.lump<char>(kEntities);
  if (!text)
    return;
  const std::string entities(text, length);
  for (size_t open = entities.find('{'); open != std::string::npos; open = entities.find('{', open + 1)) {
    const size_t close = entities.find('}', open);
    if (close == std::string::npos)
      break;
    KeyValues kv;
    if (!parseKeyValues("entity " + entities.substr(open, close - open + 1), kv))
      continue;
    const auto classname = lower(kv.values["classname"]);
    if (classname == "worldspawn")
      g_world.skyboxImages.name = kv.values["skyname"];
    if (!g_world.hasPlayerStart && (classname == "info_player_start" || classname == "info_player_deathmatch" ||
                                    classname == "gmod_player_start")) {
      g_world.hasPlayerStart = std::sscanf(kv.values["origin"].c_str(), "%f %f %f", &g_world.playerOrigin[0],
                                         &g_world.playerOrigin[1], &g_world.playerOrigin[2]) == 3;
      std::sscanf(kv.values["angles"].c_str(), "%f %f %f", &g_world.playerAngles[0],
                  &g_world.playerAngles[1], &g_world.playerAngles[2]);
    }
    if (classname == "infodecal") {
      MapDecal decal;
      decal.material = materialPath(kv.values["texture"]);
      if (std::sscanf(kv.values["origin"].c_str(), "%f %f %f", &decal.origin[0], &decal.origin[1], &decal.origin[2]) == 3)
        g_mapDecals.push_back(decal);
    }
    if (classname != "sky_camera" || g_world.skyCamera)
      continue;
    if (std::sscanf(kv.values["origin"].c_str(), "%f %f %f", &g_world.skyOrigin[0], &g_world.skyOrigin[1],
                    &g_world.skyOrigin[2]) == 3) {
      g_world.skyCamera = true;
      if (kv.values.count("scale"))
        g_world.skyScale = float(std::atof(kv.values["scale"].c_str()));
      if (!(g_world.skyScale > 0))
        g_world.skyScale = 16;
    }
  }
}

// The detail sprite material (isDetailSpriteMaterial): the engine's default
// until a map names another.
constexpr char kDefaultDetailMaterial[] = "detail/detailsprites";
std::string g_detailMaterial = kDefaultDetailMaterial;

// A material path as the material system names it: lower case, forward
// slashes, without "materials/" and ".vmt".
std::string materialPath(std::string name) {
  name = lower(name);
  std::replace(name.begin(), name.end(), '\\', '/');
  if (name.rfind("materials/", 0) == 0)
    name.erase(0, 10);
  if (name.size() > 4 && name.compare(name.size() - 4, 4, ".vmt") == 0)
    name.resize(name.size() - 4);
  return name;
}

// worldspawn (the entity lump's first entity) "detailmaterial".
void parseDetailMaterial(const Bsp &bsp) {
  g_detailMaterial = kDefaultDetailMaterial;
  const auto [text, length] = bsp.lump<char>(kEntities);
  if (!text)
    return;
  const std::string entities(text, length);
  const size_t open = entities.find('{'), close = open == std::string::npos ? open : entities.find('}', open);
  KeyValues kv;
  if (close == std::string::npos || !parseKeyValues("entity " + entities.substr(open, close - open + 1), kv) ||
      lower(kv.values["classname"]) != "worldspawn")
    return;
  const std::string named = materialPath(kv.values["detailmaterial"]);
  if (!named.empty())
    g_detailMaterial = named;
}

// func_lod brush models (indices into the models lump). One with an origin
// or angles (a brush model placed away from where it was compiled) is left
// to the engine.
std::vector<int32_t> lodModels(const Bsp &bsp, size_t modelCount) {
  std::vector<int32_t> out;
  const auto [text, length] = bsp.lump<char>(kEntities);
  if (!text)
    return out;
  const std::string entities(text, length);
  for (size_t open = entities.find('{'); open != std::string::npos; open = entities.find('{', open + 1)) {
    const size_t close = entities.find('}', open);
    if (close == std::string::npos)
      break;
    KeyValues kv;
    if (!parseKeyValues("entity " + entities.substr(open, close - open + 1), kv) ||
        lower(kv.values["classname"]) != "func_lod")
      continue;
    const std::string &model = kv.values["model"];
    const int index = model.size() > 1 && model[0] == '*' ? std::atoi(model.c_str() + 1) : 0;
    float origin[3] = {}, angles[3] = {};
    std::sscanf(kv.values["origin"].c_str(), "%f %f %f", &origin[0], &origin[1], &origin[2]);
    std::sscanf(kv.values["angles"].c_str(), "%f %f %f", &angles[0], &angles[1], &angles[2]);
    bool placed = false;
    for (int k = 0; k < 3; ++k)
      placed |= origin[k] != 0 || angles[k] != 0;
    if (index <= 0 || size_t(index) >= modelCount || placed) {
      ++g_world.lodLeft;
      continue;
    }
    out.push_back(index);
  }
  return out;
}

// Brush entities' models (indices into the models lump; not the func_lod
// models baked into the world) with their entity's origin, where the model
// stands in the map (its faces are in model space).
std::map<int32_t, std::array<float, 3>> brushEntityModels(const Bsp &bsp, size_t modelCount,
                                                          const std::vector<int32_t> &baked) {
  std::map<int32_t, std::array<float, 3>> out;
  const auto [text, length] = bsp.lump<char>(kEntities);
  if (!text)
    return out;
  const std::string entities(text, length);
  for (size_t open = entities.find('{'); open != std::string::npos; open = entities.find('{', open + 1)) {
    const size_t close = entities.find('}', open);
    if (close == std::string::npos)
      break;
    KeyValues kv;
    if (!parseKeyValues("entity " + entities.substr(open, close - open + 1), kv))
      continue;
    const std::string &model = kv.values["model"];
    const int index = model.size() > 1 && model[0] == '*' ? std::atoi(model.c_str() + 1) : 0;
    if (index <= 0 || size_t(index) >= modelCount || out.count(index) ||
        std::find(baked.begin(), baked.end(), index) != baked.end())
      continue;
    std::array<float, 3> origin = {};
    std::sscanf(kv.values["origin"].c_str(), "%f %f %f", &origin[0], &origin[1], &origin[2]);
    out[index] = origin;
  }
  return out;
}

// A corner position, to the eighth of a unit.
uint64_t cornerKey(const float p[3]) {
  const int32_t q[3] = {int32_t(std::lround(p[0] * 8)), int32_t(std::lround(p[1] * 8)), int32_t(std::lround(p[2] * 8))};
  return XXH3_64bits(q, sizeof(q));
}

// Bounds-checked reads from a file image.
template <typename T> bool get(const std::vector<uint8_t> &b, size_t at, T &out) {
  if (at > b.size() || b.size() - at < sizeof(T))
    return false;
  std::memcpy(&out, b.data() + at, sizeof(T));
  return true;
}
int32_t i32(const std::vector<uint8_t> &b, size_t at) {
  int32_t v = 0;
  get(b, at, v);
  return v;
}
std::string cstring(const std::vector<uint8_t> &b, size_t at) {
  if (at >= b.size())
    return {};
  const auto *p = reinterpret_cast<const char *>(b.data() + at);
  return std::string(p, strnlen(p, b.size() - at));
}

int materialByName(const std::string &name, bool brush = false, const float (*flow)[3] = nullptr);
int litMaterial(int material);
} // namespace
int areaAt(const float p[3]);
namespace {

// A model's VTX. Half-Life 2 RTX's engine draws models from .sw.vtx (the
// software strips, ordered otherwise than .dx90.vtx's): its mod's keys are
// those draws', so with its keys (game.h hl2rtxHashes) that file is read
// where there is one.
bool readModelStrips(const std::string &base, std::vector<uint8_t> &vtx) {
  return (hl2rtxHashes() && fs::read(base + ".sw.vtx", vtx)) || fs::read(base + ".dx90.vtx", vtx);
}

// A static prop's model: body 0 of every body part at LOD 0, a part per VTX
// strip (vertices in strip-group order from the VVD, indices rebased), each
// with the dxvk mesh hash of the engine's draw of it. lit: the model is a
// detail prop (loadDetail), whose unlit materials are lit by the path tracer.
bool loadPropModel(const std::string &path, int skin, PropModel &out, bool lit = false) {
  std::vector<uint8_t> mdl, vvd, vtx;
  const std::string base = path.substr(0, path.size() - 4);
  if (!fs::read(path, mdl) || !fs::read(base + ".vvd", vvd) || !readModelStrips(base, vtx) ||
      mdl.size() < 240 || vvd.size() < 64 || vtx.size() < 36)
    return false;
  // studiohdr_t
  const int32_t numTextures = i32(mdl, 204), textureIndex = i32(mdl, 208), numCd = i32(mdl, 212),
                cdIndex = i32(mdl, 216), numSkinRef = i32(mdl, 220), numFamilies = i32(mdl, 224),
                skinIndex = i32(mdl, 228), numBodyParts = i32(mdl, 232), bodyPartIndex = i32(mdl, 236);
  std::vector<std::string> textures, cdPaths;
  for (int t = 0; t < numTextures; ++t) {
    const size_t at = size_t(textureIndex) + size_t(t) * 64; // mstudiotexture_t
    textures.push_back(cstring(mdl, at + i32(mdl, at)));
  }
  for (int c = 0; c < numCd; ++c)
    cdPaths.push_back(lower(cstring(mdl, size_t(i32(mdl, size_t(cdIndex) + c * 4)))));
  const int family = skin >= 0 && skin < numFamilies ? skin : 0;
  auto textureOf = [&](int material) -> int {
    int16_t ref = int16_t(material);
    if (material < numSkinRef)
      get(mdl, size_t(skinIndex) + (size_t(family) * numSkinRef + material) * 2, ref);
    return ref;
  };
  // VVD: LOD 0 vertices through the fixup table.
  const int32_t numFixups = i32(vvd, 48), fixupStart = i32(vvd, 52), vertexStart = i32(vvd, 56);
  std::vector<uint32_t> vertexMap;
  if (numFixups > 0) {
    for (int f = 0; f < numFixups; ++f) {
      const size_t at = size_t(fixupStart) + size_t(f) * 12;
      const int32_t lod = i32(vvd, at), source = i32(vvd, at + 4), count = i32(vvd, at + 8);
      if (lod >= 0 && source >= 0 && count >= 0)
        for (int32_t v = 0; v < count; ++v)
          vertexMap.push_back(uint32_t(source + v));
    }
  } else {
    for (int32_t v = 0; v < i32(vvd, 16); ++v)
      vertexMap.push_back(uint32_t(v));
  }
  // mstudiovertex_t (48 bytes): bone weights 16, position 12, normal 12, texcoord 8.
  auto vvdVertex = [&](uint32_t index, remixapi_HardcodedVertex &v, const uint8_t *&position) {
    if (index >= vertexMap.size())
      return false;
    const size_t at = size_t(vertexStart) + size_t(vertexMap[index]) * 48;
    if (at + 48 > vvd.size())
      return false;
    position = vvd.data() + at + 16;
    std::memcpy(v.position, position, 12);
    std::memcpy(v.normal, vvd.data() + at + 28, 12);
    std::memcpy(v.texcoord, vvd.data() + at + 40, 8);
    v.color = 0xffffffff;
    return true;
  };
  // VTX (OptimizedModel, packed): FileHeader 36, BodyPart 8, Model 8, ModelLOD 12,
  // Mesh 9, StripGroup 25, Strip 27, Vertex 9.
  const int32_t vtxBodyParts = i32(vtx, 28), vtxBodyPartOffset = i32(vtx, 32);
  bool complete = vtxBodyParts >= numBodyParts;
  for (int b = 0; b < numBodyParts && b < vtxBodyParts; ++b) {
    const size_t bodyPart = size_t(bodyPartIndex) + size_t(b) * 16; // mstudiobodyparts_t
    if (i32(mdl, bodyPart + 4) < 1)
      continue;
    const size_t model = bodyPart + i32(mdl, bodyPart + 12); // body 0: first model
    const int32_t numMeshes = i32(mdl, model + 72);
    const size_t meshIndex = model + i32(mdl, model + 76);
    const int32_t modelVertex = i32(mdl, model + 84) / 48;
    const size_t vtxBody = size_t(vtxBodyPartOffset) + size_t(b) * 8;
    const size_t vtxModel = vtxBody + i32(vtx, vtxBody + 4);
    const size_t vtxLod = vtxModel + i32(vtx, vtxModel + 4);
    const int32_t vtxMeshes = i32(vtx, vtxLod);
    const size_t vtxMeshOffset = vtxLod + i32(vtx, vtxLod + 4);
    if (vtxMeshes < numMeshes)
      complete = false;
    for (int m = 0; m < numMeshes && m < vtxMeshes; ++m) {
      const size_t mesh = meshIndex + size_t(m) * 116; // mstudiomesh_t
      const int32_t materialRef = i32(mdl, mesh), meshVertex = i32(mdl, mesh + 12);
      const int texture = textureOf(materialRef);
      if (texture < 0 || size_t(texture) >= textures.size()) {
        complete = false;
        continue;
      }
      int material = -1;
      std::string sourceMaterial;
      bool found = false;
      for (const auto &cd : cdPaths) {
        std::string name = cd + lower(textures[texture]);
        uint64_t bytes;
        if (fs::size("materials/" + name + ".vmt", bytes)) {
          material = materialByName(name);
          if (lit)
            material = litMaterial(material);
          sourceMaterial = name;
          found = true;
          break;
        }
      }
      // No such material: the engine draws the part with its error material,
      // and the rest of the model is built here. (The whole model was left to
      // the engine for it: Portal 2's hanging_stair_exit, whose two slivers
      // of a greygrid the game does not ship.)
      if (!found) {
        out.engineParts = true;
        out.engineMaterials.push_back(lower(textures[texture]) + " (no such material)");
        out.missingBakeOccluders = true;
        g_world.liveMaterials.insert("___error");
        continue;
      }
      // UnlitTwoTexture (a lab monitor's screen in Portal's maps: text times
      // scan lines, each moved by a texture transform its material's proxies
      // drive): the engine's draw of the part stays, where the two are put
      // together each frame (remix_output's twoTextureFor). Built here, from
      // the VMT, the screen was its base texture: a still picture.
      // OPENREMIX_PROXY_TWO_TEXTURE=0: built here.
      static const bool twoTextures = [] {
        char v[8] = {};
        return !(GetEnvironmentVariableA("OPENREMIX_PROXY_TWO_TEXTURE", v, sizeof(v)) && v[0] == '0');
      }();
      // Likewise $selfillum with a tint a material proxy drives (the logo of
      // Portal's speaker_system01 pulses between red and white: Sine proxies
      // on $selfillumtint), which the engine's draw carries each frame and
      // the VMT read here does not. OPENREMIX_PROXY_LIVE_SELFILLUM=0: built.
      static const bool liveSelfIllum = [] {
        char v[8] = {};
        return !(GetEnvironmentVariableA("OPENREMIX_PROXY_LIVE_SELFILLUM", v, sizeof(v)) && v[0] == '0');
      }();
      if (KeyValues live; material >= 0 && loadMaterial(sourceMaterial, live)) {
        bool left = twoTextures && live.shader == "unlittwotexture" && live.values.count("$texture2");
        if (liveSelfIllum && !left && std::atoi(live.values["$selfillum"].c_str()) != 0)
          for (const auto &[key, value] : live.blocks["proxies"])
            left |= key.size() >= 9 && key.compare(key.size() - 9, 9, "resultvar") == 0 &&
                    lower(value).rfind("$selfillumtint", 0) == 0;
        if (left) {
          out.engineParts = true;
          out.engineMaterials.push_back(sourceMaterial);
          out.missingBakeOccluders = true;
          g_world.liveMaterials.insert(lower(sourceMaterial));
          continue;
        }
      }
      // Translucent (blended, so still drawn by the engine) or ignored.
      if (material < 0) {
        out.engineParts = true;
        out.engineMaterials.push_back(sourceMaterial);
        KeyValues deferred;
        const bool additive = loadMaterial(sourceMaterial, deferred) &&
                              std::atoi(deferred.values["$additive"].c_str()) != 0;
        // Source additive draws remain in the live compatibility pass. Their
        // destination factor is one, so they do not remove visibility behind
        // them and need no frozen occluder. Unknown/ignored opaque parts still
        // block readiness: camera ownership alone says nothing about transport.
        out.additiveEngineParts += additive;
        out.missingBakeOccluders |= !additive;
        continue;
      }
      // Without a texture hash (format the proxy does not upload) the part
      // still draws, with the default material.
      const auto &candidates = g_world.materials[material].candidates;
      // Half-Life 2 RTX's mesh keys hold the texture's XXH64 hash
      // (remix_output's meshKeyTextureHash), read once a material.
      static std::unordered_map<uint64_t, uint64_t> legacyKeys;
      uint64_t textureHash = candidates.empty() ? 0 : candidates[0];
      if (hl2rtxHashes() && !candidates.empty()) {
        auto [it, added] = legacyKeys.try_emplace(candidates[0], 0);
        if (added)
          it->second = textureReplacementHash(g_world.materials[material].baseTexture, candidates[0]);
        textureHash = it->second ? it->second : candidates[0];
      }
      // The other games' mods may hold either hash (Garry's Mod: the
      // compatibility mod's captures and Half-Life 2 RTX's mounted mod use
      // XXH64): the XXH64 one makes the part's alternate key
      // (remixapi_InstanceReplacementKeysEXT).
      uint64_t alternateTextureHash = 0;
      if (!hl2rtxHashes() && !candidates.empty() && modsDirectoryExists()) {
        auto [it, added] = legacyKeys.try_emplace(candidates[0], 0);
        if (added)
          it->second = textureReplacementHash(g_world.materials[material].baseTexture, candidates[0]);
        alternateTextureHash = it->second;
      }
      const size_t vtxMesh = vtxMeshOffset + size_t(m) * 9;
      const int32_t numGroups = i32(vtx, vtxMesh);
      const size_t groupOffset = vtxMesh + i32(vtx, vtxMesh + 4);
      for (int g = 0; g < numGroups; ++g) {
        const size_t group = groupOffset + size_t(g) * 25;
        const int32_t numVerts = i32(vtx, group), vertOffset = i32(vtx, group + 4), numIndices = i32(vtx, group + 8),
                      indexOffset = i32(vtx, group + 12), numStrips = i32(vtx, group + 16),
                      stripOffset = i32(vtx, group + 20);
        if (numVerts <= 0 || numIndices <= 0)
          continue;
        std::vector<remixapi_HardcodedVertex> vertices(static_cast<size_t>(numVerts));
        std::vector<const uint8_t *> positions(static_cast<size_t>(numVerts));
        bool ok = true;
        for (int v = 0; v < numVerts && ok; ++v) {
          uint16_t original = 0;
          ok = get(vtx, group + vertOffset + size_t(v) * 9 + 4, original) &&
               vvdVertex(uint32_t(modelVertex + meshVertex + original), vertices[v], positions[v]);
        }
        std::vector<uint16_t> indices(static_cast<size_t>(numIndices));
        for (int i = 0; i < numIndices && ok; ++i)
          ok = get(vtx, group + indexOffset + size_t(i) * 2, indices[i]) && indices[i] < numVerts;
        if (!ok) {
          complete = false;
          continue;
        }
        for (int st = 0; st < numStrips; ++st) {
          const size_t strip = group + stripOffset + size_t(st) * 27;
          const int32_t count = i32(vtx, strip), first = i32(vtx, strip + 4);
          uint8_t flags = 0;
          get(vtx, strip + 18, flags); // StripHeader_t::flags: 1 tri list, 2 tri strip
          if (count < 3 || first < 0 || first + count > numIndices || (flags & 2)) {
            complete = false;
            continue;
          }
          const auto begin = indices.begin() + first, end = begin + count;
          const auto [lo, hi] = std::minmax_element(begin, end);
          const uint16_t low = *lo, high = *hi;
          if (low == high)
            continue;
          // dxvk::geometryHash of the draw (dxvk_hash.cpp).
          std::vector<uint16_t> rebased(begin, end);
          for (auto &i : rebased)
            i = uint16_t(i - low);
          const uint64_t indexHash = XXH3_64bits(rebased.data(), rebased.size() * 2);
          std::vector<uint16_t> referenced(begin, end);
          std::sort(referenced.begin(), referenced.end());
          referenced.erase(std::unique(referenced.begin(), referenced.end()), referenced.end());
          uint64_t positionHash = 0;
          for (uint16_t i : referenced)
            positionHash = XXH3_64bits_withSeed(positions[i], 12, positionHash);
          const uint32_t descriptor[4] = {uint32_t(count), uint32_t(high - low + 1), 3, 0};
          uint64_t descriptorHash = 0;
          for (uint32_t field : descriptor)
            descriptorHash = XXH3_64bits_withSeed(&field, 4, descriptorHash);
          const uint64_t geometry = XXH64(&descriptorHash, 8, XXH64(&indexHash, 8, positionHash));

          std::vector<remixapi_HardcodedVertex> partVertices(vertices.begin() + low, vertices.begin() + high + 1);
          std::vector<uint32_t> partIndices(rebased.begin(), rebased.end());
          {
            // Which way the strip winds against its vertex normals.
            uint32_t along = 0, against = 0;
            for (size_t i = 0; i + 2 < partIndices.size(); i += 3) {
              const auto &a = partVertices[partIndices[i]], &b = partVertices[partIndices[i + 1]],
                         &c = partVertices[partIndices[i + 2]];
              const float e1[3] = {b.position[0] - a.position[0], b.position[1] - a.position[1], b.position[2] - a.position[2]};
              const float e2[3] = {c.position[0] - a.position[0], c.position[1] - a.position[1], c.position[2] - a.position[2]};
              const float n[3] = {e1[1] * e2[2] - e1[2] * e2[1], e1[2] * e2[0] - e1[0] * e2[2], e1[0] * e2[1] - e1[1] * e2[0]};
              float d = 0;
              for (int k = 0; k < 3; ++k)
                d += n[k] * (a.normal[k] + b.normal[k] + c.normal[k]);
              ++(d > 0 ? along : against);
            }
            g_world.cull.propAlong += along;
            g_world.cull.propAgainst += against;
            g_world.cull.propPartsAlong += along > against;
          }
          // A lamp behind glass (localRefract): the sheet where the part is,
          // the lamp set back behind it along its normals.
          if (const int glassOver = g_world.materials[material].glassOver; glassOver >= 0) {
            remixapi_MeshInfoSurfaceTriangles pane = {};
            pane.vertices_values = partVertices.data();
            pane.vertices_count = partVertices.size();
            pane.indices_values = partIndices.data();
            pane.indices_count = partIndices.size();
            remixapi_MeshInfo paneInfo = {};
            paneInfo.sType = REMIXAPI_STRUCT_TYPE_MESH_INFO;
            paneInfo.hash = (geometry ^ textureHash) ^ 0x6c616d70676c617373ull ^ (lit ? 0x6c6974ull : 0);
            paneInfo.surfaces_values = &pane;
            paneInfo.surfaces_count = 1;
            PropPart sheet;
            sheet.material = glassOver;
            sheet.replacementHash = paneInfo.hash;
            if (g_world.api->CreateMesh(&paneInfo, &sheet.mesh) == REMIXAPI_ERROR_CODE_SUCCESS) {
              for (const auto &v : partVertices)
                sheet.positions.insert(sheet.positions.end(), {v.position[0], v.position[1], v.position[2]});
              if (g_world.skyTraced) sheet.loadVertices = partVertices;
              sheet.indices = partIndices;
              out.parts.push_back(std::move(sheet));
              ++g_world.propParts;
              ++g_world.lampFaces;
              for (auto &v : partVertices)
                for (int c = 0; c < 3; ++c)
                  v.position[c] -= v.normal[c] * kLampRecess;
            }
          }
          remixapi_MeshInfoSurfaceTriangles surface = {};
          surface.vertices_values = partVertices.data();
          surface.vertices_count = partVertices.size();
          surface.indices_values = partIndices.data();
          surface.indices_count = partIndices.size();
          remixapi_MeshInfo info = {};
          info.sType = REMIXAPI_STRUCT_TYPE_MESH_INFO;
          // A lit copy is another mesh than the static prop's of the same model.
          info.hash = (geometry ^ textureHash) ^ (lit ? 0x6c6974ull : 0);
          info.surfaces_values = &surface;
          info.surfaces_count = 1;
          PropPart part;
          part.material = material;
          part.replacementHash = geometry ^ textureHash;
          noteBspKey(part.replacementHash);
          part.alternateHash =
              alternateTextureHash && alternateTextureHash != textureHash ? geometry ^ alternateTextureHash : 0;
          if (g_world.api->CreateMesh(&info, &part.mesh) != REMIXAPI_ERROR_CODE_SUCCESS) {
            complete = false;
            continue;
          }
          for (const auto &v : partVertices)
            part.positions.insert(part.positions.end(), {v.position[0], v.position[1], v.position[2]});
          if (g_world.skyTraced) part.loadVertices = std::move(partVertices);
          part.indices = std::move(partIndices);
          out.parts.push_back(std::move(part));
          ++g_world.propParts;
        }
      }
    }
  }
  // A partial model would replace the engine's whole prop (its draws are
  // dropped by placement): leave such models to the engine.
  if (!complete) {
    for (auto &part : out.parts)
      if (part.mesh)
        g_world.api->DestroyMesh(part.mesh);
    g_world.propParts -= uint32_t(out.parts.size());
    out.parts.clear();
  }
  // Fully decoded additive-only models stay with the engine and do not occlude the bake.
  // Nothing built, but every part left to the engine on purpose (a material
  // animated by its proxies, a translucent one): not a failure. What a map
  // bake lacks by that is told by missingBakeOccluders.
  return complete && (!out.parts.empty() || out.engineParts);
}

uint64_t propCell(const float origin[3]) {
  const int32_t c[3] = {int32_t(std::floor(origin[0] / 64)), int32_t(std::floor(origin[1] / 64)),
                        int32_t(std::floor(origin[2] / 64))};
  return (uint64_t(uint32_t(c[0]) & 0x1fffff) << 42) | (uint64_t(uint32_t(c[1]) & 0x1fffff) << 21) |
         uint64_t(uint32_t(c[2]) & 0x1fffff);
}

// Source AngleMatrix: rows of the model-to-world 3x4 (columns forward, left, up).
void angleMatrix(const float angles[3], const float origin[3], float m[3][4]) {
  constexpr float kRad = 3.14159265358979f / 180;
  const float sp = std::sin(angles[0] * kRad), cp = std::cos(angles[0] * kRad), sy = std::sin(angles[1] * kRad),
              cy = std::cos(angles[1] * kRad), sr = std::sin(angles[2] * kRad), cr = std::cos(angles[2] * kRad);
  m[0][0] = cp * cy;
  m[1][0] = cp * sy;
  m[2][0] = -sp;
  m[0][1] = sr * sp * cy - cr * sy;
  m[1][1] = sr * sp * sy + cr * cy;
  m[2][1] = sr * cp;
  m[0][2] = cr * sp * cy + sr * sy;
  m[1][2] = cr * sp * sy - sr * cy;
  m[2][2] = cr * cp;
  for (int r = 0; r < 3; ++r)
    m[r][3] = origin[r];
}

// OPENREMIX_PROXY_EMISSIVE=0: every material lit, as before.
bool emissiveEnabled() {
  static const bool enabled = [] {
    char v[8] = {};
    return !(GetEnvironmentVariableA("OPENREMIX_PROXY_EMISSIVE", v, sizeof(v)) && v[0] == '0');
  }();
  return enabled;
}

// OPENREMIX_PROXY_WATER_NORMALS=0: water without its normal map (a flat surface).
bool waterNormalsEnabled() {
  static const bool on = [] {
    char v[8] = {};
    return !(GetEnvironmentVariableA("OPENREMIX_PROXY_WATER_NORMALS", v, sizeof(v)) && v[0] == '0');
  }();
  return on;
}

// OPENREMIX_PROXY_MIRRORS=0: reflective glass as the engine draws it (from its
// reflection render target) instead of a path-traced mirror.
bool mirrorsEnabled() {
  static const bool on = [] {
    char v[8] = {};
    return !(GetEnvironmentVariableA("OPENREMIX_PROXY_MIRRORS", v, sizeof(v)) && v[0] == '0');
  }();
  return on;
}

// Every frame of a VTF's largest mip as RGBA8 (R in the lowest byte), at
// most 64 MB of them. Else why not: a missing file, a format not read here.
const char *vtfFrames(const std::string &name, uint32_t &width, uint32_t &height,
                      std::vector<std::vector<uint8_t>> &out) {
  const std::string path = vtfPath(name);

  std::vector<uint8_t> header;
  uint64_t total = 0;
  if (!fs::size(path, total))
    return "no file";
  if (!fs::read(path, header, 0, 80) || header.size() < 64 || std::memcmp(header.data(), "VTF", 4) != 0)
    return "not read, or not a VTF";
  uint16_t w, h, frames;
  uint32_t flags;
  int32_t format;
  std::memcpy(&w, header.data() + 16, 2);
  std::memcpy(&h, header.data() + 18, 2);
  std::memcpy(&flags, header.data() + 20, 4);
  std::memcpy(&frames, header.data() + 24, 2);
  std::memcpy(&format, header.data() + 52, 4);
  frames = std::max<uint16_t>(frames, 1);
  uint32_t blockBytes = 0, pixelBytes = 0;
  int order[4] = {0, 1, 2, 3}; // where r, g, b, a are in a pixel (-1: none)
  switch (format) {
  case 0: pixelBytes = 4; break;                                             // RGBA8888
  case 1: pixelBytes = 4; order[0] = 3; order[1] = 2; order[2] = 1; order[3] = 0; break; // ABGR8888
  case 2: pixelBytes = 3; order[3] = -1; break;                              // RGB888
  case 3: pixelBytes = 3; order[0] = 2; order[2] = 0; order[3] = -1; break;  // BGR888
  case 12: pixelBytes = 4; order[0] = 2; order[2] = 0; break;                // BGRA8888
  case 16: pixelBytes = 4; order[0] = 2; order[2] = 0; order[3] = -1; break; // BGRX8888
  case 13: case 20: blockBytes = 8; break;                                   // DXT1
  case 14: case 15: blockBytes = 16; break;                                   // DXT3, DXT5
  default: return "a format not read here";
  }
  const uint64_t level = blockBytes ? uint64_t((w + 3) / 4) * ((h + 3) / 4) * blockBytes : uint64_t(w) * h * pixelBytes;
  const uint32_t faces = (flags & 0x4000) ? 6 : 1;
  // The largest mip ends the file: every frame (and face) of it.
  const uint64_t bytes = level * frames * faces;
  if (!w || !h || uint64_t(w) * h * 4 * frames > (64u << 20) || bytes > total)
    return "too large, or shorter than its header says";
  std::vector<uint8_t> data;
  if (!fs::read(path, data, total - bytes, bytes) || data.size() != bytes)
    return "its image not read";
  out.clear();
  for (uint32_t f = 0; f < frames; ++f) {
    const uint8_t *src = data.data() + level * f * faces;
    if (blockBytes) {
      out.push_back(blockBytes == 8 ? formats::decodeBC1(src, w, h)
                    : format == 14  ? formats::decodeBC2(src, w, h)
                                    : formats::decodeBC3(src, w, h));
      continue;
    }
    std::vector<uint8_t> rgba(size_t(w) * h * 4);
    for (size_t p = 0; p < size_t(w) * h; ++p)
      for (int c = 0; c < 4; ++c)
        rgba[p * 4 + c] = order[c] < 0 ? 255 : src[p * pixelBytes + size_t(order[c])];
    out.push_back(std::move(rgba));
  }
  width = w;
  height = h;
  return nullptr;
}

// The texture of a water or Refract material's $normalmap (nullptr: none), made once per
// name and playback rate. fps: its AnimatedTexture rate (0: the first frame only, as Source
// shows a $bumpframe nothing animates).
SurfaceNormal *surfaceNormal(const std::string &name, float fps) {
  // Nonpositive/invalid rates retain the existing nonanimated policy. Distinct
  // positive rates need distinct runtime textures: uploads mutate the texture.
  const float rate = !g_world.options.freezeAnimation && std::isfinite(fps) && fps > 0 ? fps : 0;
  for (auto &known : g_world.surfaceNormals)
    if (known->name == name && known->requestedFps == rate)
      return known->texture ? known.get() : nullptr;
  auto normal = std::make_unique<SurfaceNormal>();
  normal->name = name;
  normal->requestedFps = rate;
  SurfaceNormal *made = normal.get();
  g_world.surfaceNormals.push_back(std::move(normal));
  std::vector<std::vector<uint8_t>> frames;
  const char *failure = g_world.api ? vtfFrames(name, made->width, made->height, frames) : "no runtime";
  if (failure || frames.empty()) {
    g_world.surfaceNormalFailure = name + ": " + (failure ? failure : "no frames");
    return nullptr;
  }
  const bool animated = frames.size() > 1 && rate > 0;
  made->hash = XXH3_64bits_withSeed(name.data(), name.size(), 0x77617465726e726dull) | 1;
  if (rate > 0)
    made->hash = XXH3_64bits_withSeed(&rate, sizeof(rate), made->hash) | 1;
  remixapi_TextureInfoDynamicEXT dynamic = {};
  dynamic.sType = REMIXAPI_STRUCT_TYPE_TEXTURE_DYNAMIC_EXT;
  dynamic.dynamic = 1;
  remixapi_TextureInfoGenerateMipsEXT mips = {};
  mips.sType = REMIXAPI_STRUCT_TYPE_TEXTURE_GENERATE_MIPS_EXT;
  mips.generate = 1;
  mips.pNext = animated ? &dynamic : nullptr;
  remixapi_TextureInfo info = {};
  info.sType = REMIXAPI_STRUCT_TYPE_TEXTURE_INFO;
  info.pNext = &mips;
  info.hash = made->hash;
  info.width = made->width;
  info.height = made->height;
  info.depth = info.mipLevels = 1;
  info.format = REMIXAPI_FORMAT_R8G8B8A8_UNORM;
  info.data = frames[0].data();
  info.dataSize = frames[0].size();
  if (g_world.api->CreateTexture(&info, &made->texture) != REMIXAPI_ERROR_CODE_SUCCESS) {
    made->texture = nullptr;
    g_world.surfaceNormalFailure = name + ": the runtime refused its texture";
    return nullptr;
  }
  ++g_world.surfaceNormalCount;
  if (animated) {
    made->fps = rate;
    made->frames = std::move(frames);
    ++g_world.surfaceNormalAnimated;
  }
  return made;
}

uint32_t g_tintUpdates = 0; // animated Refract tints' frames shown since the last dump

// Animated surface normals show the frame of the time (submit, every frame).
void animateSurfaceNormals() {
  static const auto update = reinterpret_cast<PFN_remixapi_UpdateTextureEXT>(
      reinterpret_cast<void *>(GetProcAddress(game::runtimeModule(), "remixapi_UpdateTextureEXT")));
  static const ULONGLONG start = GetTickCount64();
  const double seconds = double(GetTickCount64() - start) / 1000;
  for (auto &normal : g_world.surfaceNormals) {
    if (!update || !normal->texture || normal->frames.size() < 2)
      continue;
    const int frame = int(uint64_t(seconds * normal->fps) % normal->frames.size());
    if (frame == normal->shown)
      continue;
    const auto &pixels = normal->frames[size_t(frame)];
    if (update(normal->texture, 0, 0, normal->width, normal->height, REMIXAPI_FORMAT_R8G8B8A8_UNORM, pixels.data(),
               normal->width * 4) == REMIXAPI_ERROR_CODE_SUCCESS)
      normal->shown = frame;
  }
  // Refract sheets' animated tints, likewise.
  for (auto &tint : g_world.animatedTints) {
    if (!update || !tint.texture || tint.frames.size() < 2)
      continue;
    const int frame = int(uint64_t(seconds * tint.fps) % tint.frames.size());
    if (frame == tint.shown)
      continue;
    const auto &pixels = tint.frames[size_t(frame)];
    if (update(tint.texture, 0, 0, tint.width, tint.height, REMIXAPI_FORMAT_R8G8B8A8_UNORM, pixels.data(),
               tint.width * 4) == REMIXAPI_ERROR_CODE_SUCCESS) {
      tint.shown = frame;
      ++g_tintUpdates;
    }
  }
}

// Reflective glass (LightmappedReflective: func_reflective_glass,
// gm_construct's mirror room). Source draws it from render targets, the view
// mirrored through it ($reflecttexture) over the one behind it
// ($refracttexture), by a reflectivity from $minreflectivity to
// $maxreflectivity ($fresnelpower 0: the maximum everywhere); it has no base
// texture. Here a smooth metal of its $reflecttint at that reflectivity, the
// rest see-through: the path tracer reflects the scene itself. Null: the
// runtime refused it.
remixapi_MaterialHandle createMirror(KeyValues &kv, const std::string &key) {
  auto number = [&](const char *k, float fallback) {
    return kv.values.count(k) ? float(std::atof(kv.values[k].c_str())) : fallback;
  };
  float tint[3] = {1, 1, 1};
  if (kv.values.count("$reflecttint"))
    parseColor(kv.values["$reflecttint"], tint);
  const float minimum = std::clamp(number("$minreflectivity", 0), 0.0f, 1.0f);
  const float maximum = std::clamp(number("$maxreflectivity", 1), minimum, 1.0f);
  // Head-on (Source's Fresnel term is 0 facing the surface unless its power is 0).
  const float reflectivity = number("$fresnelpower", 5) <= 0 ? maximum : std::max(minimum, 0.04f);
  remixapi_MaterialInfoOpaqueEXT opaque = {};
  opaque.sType = REMIXAPI_STRUCT_TYPE_MATERIAL_INFO_OPAQUE_EXT;
  opaque.albedoConstant = {std::clamp(tint[0], 0.0f, 1.0f), std::clamp(tint[1], 0.0f, 1.0f),
                           std::clamp(tint[2], 0.0f, 1.0f)};
  opaque.metallicConstant = 1;
  opaque.roughnessConstant = 0;
  opaque.opacityConstant = reflectivity < 0.99f ? reflectivity : 1.0f;
  opaque.alphaTestType = 7; // always passes (a compare op)
  remixapi_MaterialInfo info = {};
  info.sType = REMIXAPI_STRUCT_TYPE_MATERIAL_INFO;
  info.pNext = &opaque;
  info.hash = XXH3_64bits(key.data(), key.size()) | 1;
  info.filterMode = 1;
  info.wrapModeU = info.wrapModeV = 1;
  remixapi_MaterialHandle handle = nullptr;
  if (!g_world.api || g_world.api->CreateMaterial(&info, &handle) != REMIXAPI_ERROR_CODE_SUCCESS)
    return nullptr;
  return handle;
}

// Index into g_world.materials, or -1 for materials left to the engine
// (translucent: its blended draws are kept) or ignored by rtx.conf. brush:
// for the map's own faces, which rtx.conf does not remove (its ignore list
// was made for dxvk-remix and holds world textures; the faces would leave
// holes in the map).
// preset: the sheet's description, for a material that is no Refract one
// (additiveGlass).
void loadRefract(const KeyValues &kv, const std::string &identity, Material &material,
                 const refract::Description *preset = nullptr) {
  material.requiresOwned = true;
  refract::Description description;
  const auto proxies = kv.blocks.find("proxies");
  if (preset) {
    description = *preset;
  } else if (!refract::describe(kv.values, proxies == kv.blocks.end() ? refract::Values{} : proxies->second,
                                description, material.importFailure)) {
    // Fallback for Refract glass materials (e.g. Portal 1's observation room
    // glass with $bumptransform / $masked / $dudvmap / extra proxies) so they
    // still resolve as a translucent glass sheet instead of vanishing.
    const auto getVal = [&](const char *k) -> std::string {
      const auto it = kv.values.find(k);
      return it == kv.values.end() ? std::string() : lower(it->second);
    };
    description = {};
    description.normalTexture = getVal("$normalmap");
    if (description.normalTexture.empty())
      description.normalTexture = getVal("$bumpmap");
    description.tintTexture = getVal("$refracttinttexture");
    if (const auto it = kv.values.find("$refracttint"); it != kv.values.end()) {
      float t[3] = {1, 1, 1};
      if (parseColor(it->second, t))
        description.tint = {t[0], t[1], t[2]};
    }
    if (const auto it = kv.values.find("$nocull"); it != kv.values.end())
      description.noCull = std::atoi(it->second.c_str()) != 0;
    material.importFailure.clear();
  }
  material.noCull = description.noCull;
  if (!g_world.api) {
    material.importFailure = "Refract runtime unavailable";
    return;
  }
  auto frameCount = [&](const std::string &name, uint32_t &count) {
    if (name.empty())
      return true;
    std::vector<uint8_t> header;
    if (!fs::read(vtfPath(name), header, 0, 64) || header.size() < 64 ||
        std::memcmp(header.data(), "VTF", 4)) {
      material.importFailure = "Refract texture header unavailable: " + name;
      return false;
    }
    uint16_t frames = 0;
    uint32_t flags = 0;
    std::memcpy(&frames, header.data() + 24, sizeof(frames));
    std::memcpy(&flags, header.data() + 20, sizeof(flags));
    if (flags & 0x4000) {
      material.importFailure = "Refract requires a 2D texture: " + name;
      return false;
    }
    count = std::max<uint32_t>(frames, 1);
    return true;
  };
  refract::Resources resources;
  resources.hash = XXH3_64bits_withSeed(identity.data(), identity.size(), 0x7265667261637431ull) | 1;
  if (!frameCount(description.normalTexture, resources.normalFrames)) {
    description.normalTexture.clear();
    resources.normalFrames = 1;
    material.importFailure.clear();
  }
  if (!frameCount(description.animatedTexture, resources.proxyFrames)) {
    description.animatedTexture.clear();
    resources.proxyFrames = 1;
    material.importFailure.clear();
  }
  if (!frameCount(description.tintTexture, resources.tintFrames)) {
    description.tintTexture.clear();
    resources.tintFrames = 1;
    material.importFailure.clear();
  }
  if (!description.animatedTexture.empty() && resources.normalFrames != resources.proxyFrames) {
    description.animatedTexture.clear();
    resources.proxyFrames = 1;
  }
  wchar_t normalPath[32]{}, tintPath[32]{};
  if (!description.normalTexture.empty()) {
    auto *normal = surfaceNormal(description.normalTexture, description.framesPerSecond);
    if (normal) {
      swprintf(normalPath, 32, L"0x%llX", static_cast<unsigned long long>(normal->hash));
      resources.normal = normalPath;
    }
  }
  remixapi_TextureHandle tint = nullptr;
  AnimatedTint animatedTint; // registered once the material is made
  if (!description.tintTexture.empty()) {
    uint32_t width = 0, height = 0;
    std::vector<std::vector<uint8_t>> frames;
    const char *failure = vtfFrames(description.tintTexture, width, height, frames);
    // An animated tint (a shield's noise, played by an AnimatedTexture
    // proxy): its frames are played in a dynamic texture (animatedTint,
    // below) that starts as their average, which is also all a tint gets
    // whose frames are not played (animation frozen, no rate).
    std::vector<std::vector<uint8_t>> played;
    // The proxy's rate; the normal's where two AnimatedTexture blocks left
    // only the last one's keys (shader4: both 29).
    const float tintRate = g_world.options.freezeAnimation ? 0
                           : description.tintFramesPerSecond > 0 ? description.tintFramesPerSecond
                           : description.framesPerSecond > 0 ? description.framesPerSecond
                           : description.tintAnimated ? 30.f : 0;
    if (!failure && frames.size() > 1 && tintRate > 0)
      played = frames;
    if (!failure && frames.size() > 1) {
      std::vector<uint32_t> sum(frames[0].size());
      bool same = true;
      for (const auto &frame : frames) {
        same = same && frame.size() == sum.size();
        for (size_t i = 0; same && i < sum.size(); ++i)
          sum[i] += frame[i];
      }
      if (same) {
        const uint32_t count = uint32_t(frames.size());
        for (size_t i = 0; i < sum.size(); ++i)
          frames[0][i] = uint8_t((sum[i] + count / 2) / count);
        frames.resize(1);
        resources.tintFrames = 1;
      }
    }
    std::vector<float> pixels;
    if (failure || frames.size() != 1 || !refract::passiveTint(frames[0], description.tint, pixels)) {
      material.importFailure = "Refract tint conversion failed: " + description.tintTexture;
      return;
    }
    // The transmittance (linear) as the bytes of an sRGB texture: what a
    // dynamic texture is made of and updated with.
    auto encode = [](const std::vector<float> &linear) {
      std::vector<uint8_t> bytes(linear.size());
      for (size_t i = 0; i < linear.size(); ++i) {
        const float v = std::clamp(linear[i], 0.f, 1.f);
        const float e = i % 4 == 3 ? v : v <= 0.0031308f ? 12.92f * v : 1.055f * std::pow(v, 1 / 2.4f) - 0.055f;
        bytes[i] = uint8_t(e * 255 + 0.5f);
      }
      return bytes;
    };
    std::vector<uint8_t> first;
    if (resources.tintFrames == 1 && played.size() > 1) {
      first = encode(pixels);
      for (auto &frame : played) {
        std::vector<float> linear;
        if (frame.size() != frames[0].size() || !refract::passiveTint(frame, description.tint, linear)) {
          played.clear();
          break;
        }
        frame = encode(linear);
      }
    } else {
      played.clear();
    }
    remixapi_TextureInfoDynamicEXT dynamic{};
    dynamic.sType = REMIXAPI_STRUCT_TYPE_TEXTURE_DYNAMIC_EXT;
    dynamic.dynamic = 1;
    remixapi_TextureInfo info{};
    info.sType = REMIXAPI_STRUCT_TYPE_TEXTURE_INFO;
    info.hash = XXH3_64bits_withSeed(pixels.data(), pixels.size() * sizeof(float), resources.hash) | 1;
    info.width = width;
    info.height = height;
    info.depth = info.mipLevels = 1;
    info.format = REMIXAPI_FORMAT_R32G32B32A32_SFLOAT_EXT;
    info.data = pixels.data();
    info.dataSize = pixels.size() * sizeof(float);
    if (!played.empty()) {
      info.pNext = &dynamic;
      info.hash = XXH3_64bits_withSeed(&tintRate, sizeof(tintRate), info.hash) | 1;
      info.format = REMIXAPI_FORMAT_R8G8B8A8_SRGB;
      info.data = first.data();
      info.dataSize = first.size();
      animatedTint.width = width;
      animatedTint.height = height;
      animatedTint.fps = tintRate;
      animatedTint.frames = std::move(played);
    }
    if (g_world.api->CreateTexture(&info, &tint) != REMIXAPI_ERROR_CODE_SUCCESS) {
      material.importFailure = "Runtime rejected Refract tint texture";
      return;
    }
    swprintf(tintPath, 32, L"0x%llX", static_cast<unsigned long long>(info.hash));
    resources.tint = tintPath;
  }
  std::vector<uint64_t> keys;
  for (const auto &name : {description.normalTexture, description.tintTexture}) {
    if (name.empty())
      continue;
    for (const bool engine : {false, true})
      for (const bool legacy : {false, true})
        for (auto key : textureHashes(vtfPath(name), engine, legacy))
          if (key && keys.size() < 32 && std::find(keys.begin(), keys.end(), key) == keys.end())
            keys.push_back(key);
  }
  remixapi_MaterialInfoReplacementHashEXT primary{};
  primary.sType = REMIXAPI_STRUCT_TYPE_MATERIAL_INFO_REPLACEMENT_HASH_EXT;
  primary.materialHash = keys.empty() ? 0 : keys.front();
  remixapi_MaterialReplacementKeysEXT alternates{};
  alternates.sType = REMIXAPI_STRUCT_TYPE_MATERIAL_REPLACEMENT_KEYS_EXT;
  alternates.pNext = &primary;
  alternates.count = uint32_t(keys.size());
  alternates.keys = keys.data();
  resources.replacementChain = keys.empty() ? nullptr : &alternates;
  const auto status = refract::create(g_world.api->CreateMaterial, description, resources,
                                     material.ref.handle, material.importFailure);
  if (status == REMIXAPI_ERROR_CODE_SUCCESS) {
    material.resolved = material.owned = true;
    if (tint)
      g_world.opticalTints.push_back(tint);
    if (tint && animatedTint.frames.size() > 1) {
      animatedTint.texture = tint;
      g_world.animatedTints.push_back(std::move(animatedTint));
    }
  } else if (tint) {
    g_world.api->DestroyTexture(tint);
  }
}

// Clear glass on a model, as Source fakes it: VertexLitGeneric, $additive and
// $translucent, with an $envmap and a base texture without alpha (Portal's
// models/props_bts/clear_tubes_glass, the tubes its cubes travel in). The
// game adds the lit texture and the reflection over what is behind: a faint
// sheen. Nothing says how much of the glass is there, so it can be neither
// blended by alpha (opaque) nor added unlit (the proxy's additive draws: a
// white tube in a dark room). It is the path-traced sheet a Refract material
// gets, without a normal map, barely tinted, towards its $envmaptint.
// Likewise a brush entity's pane, LightmappedGeneric with the same three
// (glass/glasswindow_frosted_break001a on Portal's func_breakable_surf: a
// white haze over the room behind it), whatever its texture's alpha: the game
// shows it all but clear.
// OPENREMIX_PROXY_ADDITIVE_GLASS=0: an additive draw.
bool additiveGlass(const std::string &materialName, const KeyValues &kv, refract::Description &glass) {
  static const bool enabled = [] {
    char v[8] = {};
    return !(GetEnvironmentVariableA("OPENREMIX_PROXY_ADDITIVE_GLASS", v, sizeof(v)) && v[0] == '0');
  }();
  auto flag = [&](const char *name) {
    const auto it = kv.values.find(name);
    return it != kv.values.end() && std::atoi(it->second.c_str()) != 0;
  };
  const auto base = kv.values.find("$basetexture");
  const bool lightmapped = kv.shader == "lightmappedgeneric";
  const bool namedGlass =
      materialName.find("glass") != std::string::npos || materialName.find("window") != std::string::npos;
  const bool validShader =
      kv.shader == "vertexlitgeneric" || lightmapped || (namedGlass && kv.shader == "unlitgeneric");
  if (!enabled || !validShader || !flag("$additive") || flag("$selfillum") || flag("$decal") ||
      base == kv.values.end())
    return false;
  if (!namedGlass && (!flag("$translucent") || !kv.values.count("$envmap")))
    return false;
  std::vector<uint8_t> header;
  uint32_t flags = 0;
  if (!fs::read(vtfPath(lower(base->second)), header, 0, 64) || header.size() < 64 || std::memcmp(header.data(), "VTF", 4))
    return false;
  std::memcpy(&flags, header.data() + 20, sizeof(flags));
  if (!lightmapped && !namedGlass && (flags & 0x3000)) // one-bit or eight-bit alpha: the texture says where the glass is
    return false;
  float tint[3] = {1, 1, 1};
  if (const auto it = kv.values.find("$envmaptint"); it != kv.values.end()) {
    float e[3] = {1, 1, 1};
    if (std::sscanf(it->second.c_str(), " [ %f %f %f", &e[0], &e[1], &e[2]) == 3 ||
        std::sscanf(it->second.c_str(), " { %f %f %f", &e[0], &e[1], &e[2]) == 3) {
      const float top = std::max({e[0], e[1], e[2], 1e-6f});
      for (int c = 0; c < 3; ++c)
        tint[c] = 0.8f + 0.2f * std::clamp(e[c] / top, 0.f, 1.f);
    }
  }
  glass.tint = {0.92f * tint[0], 0.92f * tint[1], 0.92f * tint[2]};
  glass.noCull = flag("$nocull");
  return true;
}

// Source's Black shader (Portal 2's far walls, models/props_hub/
// glados_chamber_dest01): black whatever lights it, only the fog over it. It
// has no texture: as a surface without one it was the runtime's default white.
bool blackShader(const std::string &shader) { return shader == "black" || shader.rfind("black_", 0) == 0; }
remixapi_MaterialHandle createBlack(const std::string &key) {
  remixapi_MaterialInfoOpaqueEXT opaque = {};
  opaque.sType = REMIXAPI_STRUCT_TYPE_MATERIAL_INFO_OPAQUE_EXT;
  opaque.albedoConstant = {0, 0, 0};
  opaque.opacityConstant = 1;
  opaque.roughnessConstant = 1;
  opaque.alphaTestType = 7;
  remixapi_MaterialInfo info = {};
  info.sType = REMIXAPI_STRUCT_TYPE_MATERIAL_INFO;
  info.pNext = &opaque;
  info.hash = XXH3_64bits(key.data(), key.size()) | 1;
  info.filterMode = 1;
  info.wrapModeU = info.wrapModeV = 1;
  remixapi_MaterialHandle handle = nullptr;
  if (!g_world.api || g_world.api->CreateMaterial(&info, &handle) != REMIXAPI_ERROR_CODE_SUCCESS)
    return nullptr;
  return handle;
}

// The texture coordinates of a $flowmap water's face: Source's Water shader
// samples the normal map by the world's x and y, the flow map by the face's
// own coordinates. The mesh carries the first (the tangents and the waves'
// directions follow them), and `flow` takes them to the second: the texture
// vectors solved on the face's plane. (An upright face, a fall, has its own
// width and height in place of x and y, which do not vary along it.)
struct FlowMapping {
  float axes[2][3];
  float flow[2][3];
};
bool flowMapping(const Material &m, const float normal[3], const float point[3], const TexInfo &ti, float width,
                 float height, FlowMapping &out) {
  if (!(m.flowNormalScale > 0))
    return false;
  float u[3] = {1, 0, 0}, v[3] = {0, -1, 0};
  if (std::fabs(normal[2]) < 0.5f) {
    const float length = std::hypot(normal[0], normal[1]);
    u[0] = -normal[1] / length;
    u[1] = normal[0] / length;
    v[1] = 0;
    v[2] = -1;
  }
  for (int k = 0; k < 3; ++k) {
    out.axes[0][k] = u[k] * m.flowNormalScale;
    out.axes[1][k] = v[k] * m.flowNormalScale;
  }
  auto cross = [](const float a[3], const float b[3], float c[3]) {
    c[0] = a[1] * b[2] - a[2] * b[1];
    c[1] = a[2] * b[0] - a[0] * b[2];
    c[2] = a[0] * b[1] - a[1] * b[0];
  };
  float byU[3], byV[3], byN[3];
  cross(out.axes[1], normal, byU);
  cross(normal, out.axes[0], byV);
  cross(out.axes[0], out.axes[1], byN);
  const float det = dot(out.axes[0], byU);
  if (!(std::fabs(det) > 1e-12f))
    return false;
  const float size[2] = {width, height};
  for (int r = 0; r < 2; ++r) {
    const float scale = m.flowWorldScale / size[r];
    out.flow[r][0] = dot(ti.textureVecs[r], byU) / det * scale;
    out.flow[r][1] = dot(ti.textureVecs[r], byV) / det * scale;
    // (The flow map repeats: its whole turns are left out.)
    const float offset = (ti.textureVecs[r][3] + dot(ti.textureVecs[r], byN) / det * dot(normal, point)) * scale;
    out.flow[r][2] = offset - std::floor(offset);
    // One material for the faces of one texture alignment (its bytes are the
    // key: no negative zeros).
    for (int k = 0; k < 3; ++k) {
      const float steps = k < 2 ? 65536.f : 4096.f;
      out.flow[r][k] = std::round(out.flow[r][k] * steps) / steps + 0.f;
    }
  }
  return true;
}

// flow: a $flowmap water's material for faces of this mapping (flowMapping).
int materialByName(const std::string &name, bool brush, const float (*flow)[3]) {
  const std::string key = lower(name);
  std::string cacheKey = brush ? "\x01" + key : key;
  if (flow)
    cacheKey.append("\x03").append(reinterpret_cast<const char *>(flow), 6 * sizeof(float));
  if (auto it = g_world.materialIndex.find(cacheKey); it != g_world.materialIndex.end())
    return it->second;
  int &slot = g_world.materialIndex[cacheKey];
  slot = -1;
  Material m;
  m.name = name;
  KeyValues kv;
  const bool loaded = loadMaterial(m.name, kv);
  if (loaded) {
    const auto capture = kv.values.find("$envmap");
    if (capture != kv.values.end()) m.captureReference = cubemaps::captureOrigin(capture->second, g_world.map);
  }
  if (loaded && localRefract(kv) && kv.values.count("$normalmap") && !kv.values["$normalmap"].empty()) {
    Material sheet;
    sheet.name = name + " (glass)";
    refract::Description ribs;
    ribs.normalTexture = lower(kv.values["$normalmap"]);
    loadRefract(kv, cacheKey + "\x02glass", sheet, &ribs);
    if (sheet.resolved) {
      m.glassOver = int(g_world.materials.size());
      g_world.materials.push_back(std::move(sheet));
    }
  }
  refract::Description glass;
  const bool isGlass = loaded && !brush && additiveGlass(key, kv, glass);
  if (loaded && ((kv.shader == "refract" && !localRefract(kv)) || isGlass)) {
    loadRefract(kv, cacheKey, m, isGlass ? &glass : nullptr);
    slot = int(g_world.materials.size());
    g_world.materials.push_back(std::move(m));
    return slot;
  }
  if (kv.shader == "water") {
    // Water: Source draws it from render targets (refraction, reflection),
    // which have no counterpart here. A translucent body (the runtime's thick
    // translucent material): Fresnel reflection, and below the surface the
    // bottom fading into the fog colour with depth, nearly gone at $fogend as
    // Source's water fog has it. OPENREMIX_PROXY_WATER_TRANSLUCENT=0: a smooth
    // sheet of its fog colour (linear) blended by an opacity from $fogend
    // (murky water, a short $fogend, nearly opaque).
    float fog[3] = {100, 110, 120};
    const std::string &color = kv.values["$fogcolor"];
    const size_t digits = color.find_first_of("0123456789");
    if (digits != std::string::npos)
      std::sscanf(color.c_str() + digits, "%f %f %f", &fog[0], &fog[1], &fog[2]);
    const float fogEnd = kv.values.count("$fogend") ? float(std::atof(kv.values["$fogend"].c_str())) : 128;
    // Seen from above, Source fogs the water in its refraction view with
    // height fog: the length of the view ray under the surface over
    // $fogend - $fogstart ($fogstart is no offset there; water_ps2x_helper.h,
    // CalcWaterFogAlpha). gm_bigcity_improved's canals (-100 to 100) fog over
    // 200 units, not 100.
    const float fogStart = kv.values.count("$fogstart") ? float(std::atof(kv.values["$fogstart"].c_str())) : 0;
    const float fogRange = std::max(fogStart < fogEnd ? fogEnd - fogStart : fogEnd, 1.0f);
    remixapi_MaterialInfoOpaqueEXT opaque = {};
    opaque.sType = REMIXAPI_STRUCT_TYPE_MATERIAL_INFO_OPAQUE_EXT;
    opaque.albedoConstant = {std::pow(std::clamp(fog[0], 0.0f, 255.0f) / 255, 2.2f),
                             std::pow(std::clamp(fog[1], 0.0f, 255.0f) / 255, 2.2f),
                             std::pow(std::clamp(fog[2], 0.0f, 255.0f) / 255, 2.2f)};
    opaque.opacityConstant = std::clamp(0.35f + 40.0f / fogRange, 0.35f, 0.9f);
    opaque.roughnessConstant = 0.05f;
    opaque.alphaTestType = 7;
    const auto waterKeys = waterReplacementKeys(kv);
    remixapi_MaterialInfoReplacementHashEXT replacement = {};
    replacement.sType = REMIXAPI_STRUCT_TYPE_MATERIAL_INFO_REPLACEMENT_HASH_EXT;
    replacement.materialHash = waterKeys.empty() ? 0 : waterKeys.front();
    remixapi_MaterialReplacementKeysEXT alternates{};
    alternates.sType = REMIXAPI_STRUCT_TYPE_MATERIAL_REPLACEMENT_KEYS_EXT;
    alternates.pNext = &replacement;
    alternates.count = uint32_t(waterKeys.size());
    alternates.keys = waterKeys.data();
    opaque.pNext = waterKeys.empty() ? nullptr : &alternates;
    // Its $normalmap, sampled as the Water shader samples it: animated by an
    // AnimatedTexture proxy, moved by a TextureScroll proxy on $bumptransform,
    // and with $scroll1 set ("multi-texture") averaged with two more scrolling
    // samples ($scroll1, $scroll2; not with a $flowmap, which Source prefers:
    // `flowing` below).
    const auto &proxies = kv.blocks["proxies"];
    auto proxy = [&](const char *key) {
      const auto it = proxies.find(key);
      return it == proxies.end() ? std::string() : lower(it->second);
    };
    const float fps = proxy("animatedtexture.animatedtexturevar") == "$normalmap"
                          ? (proxies.count("animatedtexture.animatedtextureframerate")
                                 ? float(std::atof(proxy("animatedtexture.animatedtextureframerate").c_str()))
                                 : 15.0f)
                          : 0.0f;
    SurfaceNormal *normal = waterNormalsEnabled() && kv.values.count("$normalmap")
                              ? surfaceNormal(lower(kv.values["$normalmap"]), fps)
                              : nullptr;
    remixapi_MaterialNormalEncodingEXT encoding = {};
    encoding.sType = REMIXAPI_STRUCT_TYPE_MATERIAL_NORMAL_ENCODING_EXT;
    encoding.encoding = 5;
    encoding.pNext = opaque.pNext;
    remixapi_MaterialNormalScrollEXT scroll = {};
    scroll.sType = REMIXAPI_STRUCT_TYPE_MATERIAL_NORMAL_SCROLL_EXT;
    scroll.pNext = &encoding;
    scroll.layers = 1;
    remixapi_MaterialNormalFlowEXT flowing = {};
    flowing.sType = REMIXAPI_STRUCT_TYPE_MATERIAL_NORMAL_FLOW_EXT;
    wchar_t normalPath[32], flowPath[32], noisePath[32];
    if (normal) {
      if (proxy("texturescroll.texturescrollvar") == "$bumptransform") {
        const float rate = float(std::atof(proxy("texturescroll.texturescrollrate").c_str()));
        const float angle = float(std::atof(proxy("texturescroll.texturescrollangle").c_str())) * 3.14159265f / 180;
        scroll.base[0] = rate * std::cos(angle);
        scroll.base[1] = rate * std::sin(angle);
      }
      float scroll1[3] = {}, scroll2[3] = {};
      if (kv.values.count("$scroll1"))
        parseColor(kv.values["$scroll1"], scroll1);
      if (kv.values.count("$scroll2"))
        parseColor(kv.values["$scroll2"], scroll2);
      if (std::fabs(scroll1[0]) > 0 && !kv.values.count("$flowmap")) {
        scroll.layers = 3;
        std::copy_n(scroll1, 2, scroll.layer1);
        std::copy_n(scroll2, 2, scroll.layer2);
      }
      if (g_world.options.freezeAnimation) {
        // Retain the frame-zero multi-layer normal mix without UV motion.
        std::fill_n(scroll.base, 2, 0.f);
        std::fill_n(scroll.layer1, 2, 0.f);
        std::fill_n(scroll.layer2, 2, 0.f);
      }
      opaque.pNext = &scroll;
      swprintf(normalPath, 32, L"0x%llX", static_cast<unsigned long long>(normal->hash));
      // A $flowmap: two samples of the normal map moving along it in turns
      // (remixapi_MaterialNormalFlowEXT), with the shader's own constants. The
      // parameters without a known default are in every such material.
      auto number = [&](const char *key, float otherwise) {
        const auto it = kv.values.find(key);
        return it == kv.values.end() ? otherwise : float(std::atof(it->second.c_str()));
      };
      const float normalSize = number("$flow_normaluvscale", 0), worldSize = number("$flow_worlduvscale", 0),
                  interval = number("$flow_timeintervalinseconds", 0);
      SurfaceNormal *flowMap = nullptr, *noise = nullptr;
      if (kv.values.count("$flowmap") && kv.values.count("$flow_noise_texture") && normalSize > 0 && worldSize > 0 &&
          interval > 0) {
        flowMap = surfaceNormal(lower(kv.values["$flowmap"]), 0);
        noise = surfaceNormal(lower(kv.values["$flow_noise_texture"]), 0);
      }
      if (flowMap && noise) {
        m.flowNormalScale = 1 / normalSize;
        m.flowWorldScale = 1 / worldSize;
        if (flow) {
          swprintf(flowPath, 32, L"0x%llX", static_cast<unsigned long long>(flowMap->hash));
          swprintf(noisePath, 32, L"0x%llX", static_cast<unsigned long long>(noise->hash));
          flowing.pNext = &encoding;
          flowing.flowTexture = flowPath;
          flowing.noiseTexture = noisePath;
          std::copy_n(flow[0], 3, flowing.flowU);
          std::copy_n(flow[1], 3, flowing.flowV);
          flowing.noiseScale = number("$flow_noise_scale", 0) * normalSize; // from world units
          flowing.rate = g_world.options.freezeAnimation ? 0 : number("$flow_timescale", 1) / (2 * interval);
          flowing.distance = number("$flow_uvscrolldistance", 0);
          flowing.strength = number("$flow_bumpstrength", 1);
          opaque.pNext = &flowing;
        }
      }
    }
    static const bool translucentWater = [] {
      char v[8] = {};
      return !(GetEnvironmentVariableA("OPENREMIX_PROXY_WATER_TRANSLUCENT", v, sizeof(v)) && v[0] == '0');
    }();
    // The fog colour is what passes at the measurement distance: a distance
    // at which 5% of light (by luminance) is left at $fogend.
    // What lies behind the surface fades to the fog colour over $fogend, as
    // Source's water fog has it (remixapi_MaterialTranslucentFogEXT), instead
    // of being absorbed by the fog colour (its hue strips the rest from even
    // shallow water: gm_construct's {7 58 66} turned the sand under it cyan).
    // OPENREMIX_PROXY_WATER_FOG=0: absorbed, as before.
    static const bool fogWater = [] {
      char v[8] = {};
      return !(GetEnvironmentVariableA("OPENREMIX_PROXY_WATER_FOG", v, sizeof(v)) && v[0] == '0');
    }();
    remixapi_MaterialTranslucentFogEXT fade = {};
    fade.sType = REMIXAPI_STRUCT_TYPE_MATERIAL_TRANSLUCENT_FOG_EXT;
    fade.pNext = opaque.pNext;
    // The shader blends toward the fog color by that fraction less 0.05.
    fade.fogStart = 0.05f * fogRange;
    fade.fogEnd = 1.05f * fogRange;
    // $refracttint multiplies the refraction image, gamma-encoded as Source
    // samples it: linear, its 2.2 power ({}: 0-255, []: 0-1).
    float refractTint[3] = {1, 1, 1};
    if (kv.values.count("$refracttint") && parseColor(kv.values["$refracttint"], refractTint))
      for (float &c : refractTint)
        c = std::pow(std::clamp(c, 0.0f, 1.0f), 2.2f);
    fade.refractTint = {refractTint[0], refractTint[1], refractTint[2]};
    remixapi_MaterialInfoTranslucentEXT translucent = {};
    translucent.sType = REMIXAPI_STRUCT_TYPE_MATERIAL_INFO_TRANSLUCENT_EXT;
    translucent.pNext = fogWater ? static_cast<void *>(&fade) : opaque.pNext;
    translucent.refractiveIndex = 1.333f;
    translucent.transmittanceColor = opaque.albedoConstant;
    {
      const auto &c = opaque.albedoConstant;
      const float luminance = std::clamp(0.2126f * c.x + 0.7152f * c.y + 0.0722f * c.z, 1e-4f, 0.95f);
      translucent.transmittanceMeasurementDistance = fogRange * std::log(luminance) / std::log(0.05f);
    }
    // Baking captures the mean optical interface; animated ripple normals
    // remain on the live material and never become frozen texture inputs.
    remixapi_MaterialBakeBoundaryEXT boundary = {};
    boundary.sType = REMIXAPI_STRUCT_TYPE_MATERIAL_BAKE_BOUNDARY_EXT;
    boundary.pNext = &translucent;
    boundary.smoothBoundary = 1;
    remixapi_MaterialInfo info = {};
    info.sType = REMIXAPI_STRUCT_TYPE_MATERIAL_INFO;
    info.pNext = translucentWater ? static_cast<void *>(&boundary) : &opaque;
    if (normal)
      info.normalTexture = normalPath;
    info.hash = (flow ? XXH3_64bits(cacheKey.data(), cacheKey.size()) : XXH3_64bits(key.data(), key.size())) | 1;
    info.filterMode = 1;
    info.wrapModeU = info.wrapModeV = 1;
    if (g_world.api && g_world.api->CreateMaterial(&info, &m.ref.handle) == REMIXAPI_ERROR_CODE_SUCCESS) {
      m.resolved = m.owned = true;
      ++g_world.waterMaterials;
    }
    m.waterBody = true;
    // Both sides: a map's water has a downward face only in places (seen from
    // below Source draws the upward one with its $bottommaterial). One-sided,
    // light and shadow rays from under the water crossed it where it had one
    // and not elsewhere: sharp-edged dark patches on the bottom. Its downward
    // faces are left out (build): the upward ones serve both sides.
    m.noCull = true;
    std::memcpy(m.waterColor, &translucent.transmittanceColor, sizeof(m.waterColor));
    m.waterDistance = translucent.transmittanceMeasurementDistance;
    m.waterFogEnd = translucentWater && fogWater ? std::max(fogEnd, 1.0f) : 0;
    slot = int(g_world.materials.size());
    g_world.materials.push_back(std::move(m));
    return slot;
  }
  if (blackShader(kv.shader)) {
    m.noCull = std::atoi(kv.values["$nocull"].c_str()) != 0;
    m.ref.handle = createBlack(cacheKey);
    m.resolved = m.owned = m.ref.handle != nullptr;
    slot = int(g_world.materials.size());
    g_world.materials.push_back(std::move(m));
    return slot;
  }
  if (kv.shader == "lightmappedreflective" && mirrorsEnabled()) {
    m.ref.handle = createMirror(kv, key);
    if (m.ref.handle) {
      m.resolved = m.owned = true;
      ++g_world.mirrorMaterials;
    }
    slot = int(g_world.materials.size());
    g_world.materials.push_back(std::move(m));
    return slot;
  }
  if (!kv.shader.empty()) {
    auto flag = [&](const char *k) { return std::atoi(kv.values[k].c_str()) != 0; };
    m.alphaTest = flag("$alphatest");
    // Source's EvaluateBlendRequirements excludes texture alpha when alpha
    // testing is enabled. Stock rooftop01a sets both flags and is a cutout,
    // not a blended prop. Independent alpha sources still require blending.
    const float opacity = kv.values.count("$alpha") ? float(std::atof(kv.values["$alpha"].c_str())) : 1.f;
    const int detailMode = std::atoi(kv.values["$detailblendmode"].c_str());
    const bool detailAlpha = kv.values.count("$detail") &&
                             (detailMode == 3 || detailMode == 8 || detailMode == 9);
    m.blended = opacity < 1 || (flag("$translucent") && !m.alphaTest);
    m.opacity = std::clamp(opacity, 0.f, 1.f);
    if (flag("$additive") || flag("$vertexalpha") || !std::isfinite(opacity) ||
        detailAlpha || (brush && m.blended)) {
      ++g_world.skippedTranslucent;
      return slot;
    }
#if defined(PROXY_GAME_SDK2013SP_X32)
    // A window imposter (dev/dev_windowportal): a cubemap of the room behind,
    // which the path tracer has itself (see remix_output's onDraw).
    if (kv.shader.rfind("windowimposter", 0) == 0) {
      ++g_world.skippedIgnored;
      return slot;
    }
#endif
    m.noCull = flag("$nocull");
    m.pointSample = flag("$pointsample") || flag("$point");
    if (kv.values.count("$alphatestreference")) {
      const float r = float(std::atof(kv.values["$alphatestreference"].c_str()));
      if (r > 0)
        m.alphaRef = uint8_t(std::clamp(r, 0.0f, 1.0f) * 255 + 0.5f);
    }
    if (kv.values.count("$basetexture")) {
      m.baseTexture = lower(kv.values["$basetexture"]);
      m.renderTarget = m.baseTexture.rfind("_rt_", 0) == 0;
      m.candidates = textureHashes(m.baseTexture);
      if (!m.pointSample)
        m.pointSample = texturePointSample(m.baseTexture);
    }
    if (emissiveEnabled())
      m.shading = materialShading(kv, m.maskCandidates);
    if (localRefract(kv) && m.glassOver >= 0) {
      m.shading.base = m.baseTexture;
    } else if (localRefract(kv)) {
      m.shading.base = m.baseTexture;
      m.shading.pbr.active = true;
      m.shading.pbr.roughness = 0.12f;
      m.shading.pbr.normal = lower(kv.values.count("$normalmap") ? kv.values["$normalmap"] : std::string());
    } else if (pbr::enabled() && (m.shading.pbr = materialPbr(kv)).active) {
      m.shading.base = lower(kv.values["$basetexture"]);
      if (g_world.pbrNames.size() < 60000) {
        const auto &p = m.shading.pbr;
        char line[700];
        std::snprintf(line, sizeof(line),
                      "      %s (%s): roughness %g metallic %g normal %s | rough %s ch %u inv %d exp %g bias %g scale %g | "
                      "metal %s ch %u inv %d | blur %g%s\n",
                      name.c_str(), kv.shader.c_str(), p.roughness, p.metallic, p.normal.c_str(), p.maps[0].texture.c_str(),
                      p.maps[0].channel, int(p.maps[0].invert), p.maps[0].exponent, p.maps[0].bias, p.maps[0].scale,
                      p.maps[1].texture.c_str(), p.maps[1].channel, int(p.maps[1].invert), p.blur,
                      p.metalColored ? " metal colour" : "");
        g_world.pbrNames += line;
      }
    }
    // A texture is optional for a constant UnlitGeneric material. Lost Coast's
    // waterfog is only $color; waiting for a texture upload can never resolve it
    // and used to hold the entire map's bake in the loading state forever.
    if (kv.shader == "unlitgeneric" && kv.values["$basetexture"].empty() &&
        kv.blocks["proxies"].empty() && !m.blended && !m.alphaTest && !detailAlpha) {
      std::vector<uint64_t> unused;
      const auto shading = materialShading(kv, unused);
      remixapi_MaterialInfoSelfIlluminationEXT self = {};
      self.sType = REMIXAPI_STRUCT_TYPE_MATERIAL_SELF_ILLUMINATION_EXT;
      self.maskScale = 1;
      remixapi_MaterialInfoEmissionEXT emission = {};
      emission.sType = REMIXAPI_STRUCT_TYPE_MATERIAL_EMISSION_EXT;
      emission.pNext = &self;
      emission.suppressLightGeneration = !shading.luminous;
      remixapi_MaterialInfoOpaqueEXT opaque = {};
      opaque.sType = REMIXAPI_STRUCT_TYPE_MATERIAL_INFO_OPAQUE_EXT;
      opaque.pNext = &emission;
      opaque.albedoConstant = {1, 1, 1};
      opaque.opacityConstant = 1;
      opaque.alphaTestType = 7;
      remixapi_MaterialInfo info = {};
      info.sType = REMIXAPI_STRUCT_TYPE_MATERIAL_INFO;
      info.pNext = &opaque;
      info.hash = XXH3_64bits(cacheKey.data(), cacheKey.size()) | 1;
      info.emissiveIntensity = 1;
      info.emissiveColorConstant = {shading.tint[0], shading.tint[1], shading.tint[2]};
      if (g_world.api && g_world.api->CreateMaterial(&info, &m.ref.handle) == REMIXAPI_ERROR_CODE_SUCCESS)
        m.resolved = m.owned = true;
    }
  }
  m.categories |= textureCategories(m.baseTexture, m.candidates);
  if (m.categories & (REMIXAPI_INSTANCE_CATEGORY_BIT_IGNORE | REMIXAPI_INSTANCE_CATEGORY_BIT_HIDDEN)) {
    if (!brush) {
      ++g_world.skippedIgnored;
      return slot;
    }
    m.categories &= ~uint32_t(REMIXAPI_INSTANCE_CATEGORY_BIT_IGNORE | REMIXAPI_INSTANCE_CATEGORY_BIT_HIDDEN);
    ++g_world.keptIgnored;
  }
  slot = int(g_world.materials.size());
  g_world.materials.push_back(std::move(m));
  return slot;
}

// A material lit by the path tracer whatever its shader. Detail props are
// UnlitGeneric only because the engine lights them itself (their lighting
// baked at each object by the map compiler); as emitters they glowed in the
// dark. Other materials are returned as they are.
int litMaterial(int material) {
  if (material < 0 || g_world.materials[size_t(material)].shading.mode != engine_materials::Shading::Unlit)
    return material;
  const std::string key = "\x02" + lower(g_world.materials[size_t(material)].name);
  if (auto it = g_world.materialIndex.find(key); it != g_world.materialIndex.end())
    return it->second;
  Material m = g_world.materials[size_t(material)];
  m.shading = {};
  m.shading.base = m.baseTexture;
  m.maskCandidates.clear();
  m.resolved = m.owned = false;
  m.ref = {};
  const int slot = int(g_world.materials.size());
  g_world.materials.push_back(std::move(m));
  g_world.materialIndex[key] = slot;
  return slot;
}

// Whether a world material (by its g_world.materials index) has a second
// layer; `use`: one of its displacements blends it in, so its material and
// its blend modulation are needed too.
SecondLayer secondLayer(int base, bool use) {
  auto found = g_world.secondLayers.find(base);
  if (found == g_world.secondLayers.end()) {
    SecondLayer out;
    KeyValues kv;
    bool world = false;
    if (loadMaterial(g_world.materials[base].name, kv))
      // LightmappedGeneric blends a $basetexture2 by the displacement's alpha
      // as WorldVertexTransition does (Black Mesa's dm_undertow: sand over
      // concrete, CONCRETE_FLOOR_SAND01; gm_flatgrass's FLATGRASS, whose two
      // grass textures are hard to tell apart, shows another texture given as
      // its second exactly where its alpha is painted).
      for (const char *shader : {"worldvertextransition", "lightmapped_4wayblend", "lightmappedgeneric"})
        world |= kv.shader.rfind(shader, 0) == 0;
    // OPENREMIX_PROXY_BSP_LAYERS=0: the first texture alone, as before.
    static const bool enabled = [] {
      char v[8] = {};
      return !(GetEnvironmentVariableA("OPENREMIX_PROXY_BSP_LAYERS", v, sizeof(v)) && v[0] == '0');
    }();
    out.present = enabled && world && kv.values.count("$basetexture2") && !kv.values["$basetexture2"].empty();
    found = g_world.secondLayers.emplace(base, out).first;
  }
  if (!use || !found->second.present || found->second.prepared)
    return found->second;
  SecondLayer out = found->second;
  out.prepared = true;
  const std::string name = g_world.materials[base].name;
  KeyValues kv;
  loadMaterial(name, kv);
  auto &stats = g_world.layers;
  ++stats.materials;
  // Layers 3 and 4 of a 4-way blend need the multiblend lump (not written
  // for these maps): its second layer by alpha, as the shader falls back to.
  stats.fourWay += kv.shader.rfind("lightmapped_4wayblend", 0) == 0;
  Material m;
  m.name = name + " ($basetexture2 " + lower(kv.values["$basetexture2"]) + ")";
  m.baseTexture = lower(kv.values["$basetexture2"]);
  m.candidates = textureHashes(m.baseTexture);
  m.categories |= textureCategories(m.baseTexture, m.candidates);
  m.categories &= ~uint32_t(REMIXAPI_INSTANCE_CATEGORY_BIT_IGNORE | REMIXAPI_INSTANCE_CATEGORY_BIT_HIDDEN);
  m.noCull = g_world.materials[base].noCull;
  m.pointSample = g_world.materials[base].pointSample || texturePointSample(kv.values["$basetexture2"]);
  // Its PBR conversion as the first layer's, by its own maps ($bumpmap2).
  // Without one its triangles (the layer alone, where the blend is 1) were
  // the legacy material beside the sheets over the first layer, which shade
  // as the converted surface under them: the second texture stood out in
  // blocks, lighter, where a displacement is all the second.
  if (pbr::enabled()) {
    KeyValues second = kv;
    second.values["$basetexture"] = kv.values["$basetexture2"];
    second.values.erase("$bumpmap");
    if (kv.values.count("$bumpmap2"))
      second.values["$bumpmap"] = kv.values["$bumpmap2"];
    if ((m.shading.pbr = materialPbr(second)).active) {
      m.shading.base = m.baseTexture;
      ++stats.converted;
    }
  }
  if (m.candidates.empty()) {
    ++stats.noHash;
  } else {
    out.material = int(g_world.materials.size());
    g_world.materials.push_back(std::move(m));
  }
  if (kv.values.count("$blendmodulatetexture")) {
    float mean[4];
    if (textureMean(kv.values["$blendmodulatetexture"], mean)) {
      out.modulate = true;
      out.masked = std::atoi(kv.values["$maskedblending"].c_str()) != 0;
      out.centre = mean[1];
      out.halfWidth = mean[0];
      ++stats.modulated;
    } else {
      ++stats.modulateUnread;
    }
  }
  // $basetexturetransform2: the second texture's own coordinates (the first
  // texture's through it), on the layer's triangles (build).
  if (kv.values.count("$basetexturetransform2") && parseTextureTransform(kv.values["$basetexturetransform2"], out.uv))
    out.uvTransformed = true;
  // Per texel: the layer's material carries the mask, at the first texture's
  // coordinates through $blendmasktransform (Source samples it there), which
  // are the layer's own through the inverse of $basetexturetransform2.
  // (The x86 bridge does not carry the material extension: per vertex there.)
  static const bool perTexel = [] {
#ifdef _WIN64
    char v[8] = {};
    return !(GetEnvironmentVariableA("OPENREMIX_PROXY_BLEND_MODULATION", v, sizeof(v)) && v[0] == '0');
#else
    return false;
#endif
  }();
  if (perTexel && out.modulate && !out.masked && out.material >= 0) {
    Material &layer = g_world.materials[size_t(out.material)];
    layer.blendMask.texture = kv.values["$blendmodulatetexture"];
    layer.blendMaskCandidates = textureHashes(layer.blendMask.texture);
    float maskTransform[2][3] = {{1, 0, 0}, {0, 1, 0}}, toFirst[2][3];
    if (kv.values.count("$blendmasktransform"))
      parseTextureTransform(kv.values["$blendmasktransform"], maskTransform);
    if (!layer.blendMaskCandidates.empty() && invertTransform(out.uv, toFirst)) {
      composeTransforms(maskTransform, toFirst, layer.blendMask.transform);
      out.perTexel = true;
      ++stats.perTexel;
    }
  }
  if (stats.names.size() < 700) {
    char line[400];
    std::snprintf(line, sizeof(line), "      %s (%s): $basetexture2 %s%s", name.c_str(), kv.shader.c_str(),
                  lower(kv.values["$basetexture2"]).c_str(), out.material < 0 ? " (no texture hash: not layered)" : "");
    stats.names += line;
    if (out.modulate) {
      std::snprintf(line, sizeof(line), ", $blendmodulatetexture mean centre %.2f half width %.2f%s", out.centre,
                    out.halfWidth, out.masked ? " ($maskedblending)" : "");
      stats.names += line;
    } else if (kv.values.count("$blendmodulatetexture")) {
      stats.names += ", $blendmodulatetexture not read (plain alpha)";
    }
    stats.names += "\n";
  }
  g_world.secondLayers[base] = out;
  return out;
}

proxy::cubemaps::Watcher g_cubemapOverrides;

constexpr uint64_t kBatchId = 0x42535057; // "BSPW"

// The runtime's scene instances (resolved from the runtime module, game.h).
template <typename Fn> Fn sceneFunction(const char *name) {
  const HMODULE runtime = game::runtimeModule();
  return runtime ? reinterpret_cast<Fn>(GetProcAddress(runtime, name)) : nullptr;
}

void invalidateBakeScene() {
  if (auto publish = sceneFunction<PFN_remixapi_SetBakeSceneEXT>("remixapi_SetBakeSceneEXT")) {
    if (g_world.map.empty()) {
      publish(nullptr);
    } else {
      remixapi_BakeSceneInfoEXT info = {};
      info.structSize = sizeof(info);
      info.version = REMIXAPI_BAKE_SCENE_VERSION_EXT;
      info.sceneId = XXH3_64bits(g_world.map.data(), g_world.map.size()) | 1;
      info.revision = g_world.submitVersion + 1;
      info.sceneScale = .0254f;
      info.state = REMIXAPI_BAKE_SCENE_LOADING_EXT;
      publish(&info);
    }
  }
  g_world.bakeVersion = ~0ull;
  g_world.bakeStatus = -1;
  g_world.bakeReason = "waiting for retained map inputs";
}

// Removes the map's scene instances; before their meshes go.
void dropSceneInstances() {
  if (g_world.bakeVersion != ~0ull)
    invalidateBakeScene();
  static const auto remove = sceneFunction<PFN_remixapi_RemoveSceneInstancesEXT>("remixapi_RemoveSceneInstancesEXT");
  if (remove && !g_world.sceneInstances.empty())
    remove(g_world.sceneInstances.data(), uint32_t(g_world.sceneInstances.size()));
  g_world.sceneInstances.clear();
  g_world.bakeInstances.clear();
  g_world.bakeCharts.clear();
  g_world.sceneValid = false;
}

void destroyMeshes() {
  // Only map teardown discards authored bounds. Same-map retained/material
  // refreshes can invalidate diffuse inputs without forgetting the sidecar.
  if (auto publish = sceneFunction<PFN_remixapi_SetReflectionVolumesEXT>("remixapi_SetReflectionVolumesEXT"))
    publish(nullptr);
  dropSceneInstances();
  g_world.sceneVersion = ~0ull;
  // Brush entities: the engine draws them again, their instances go before
  // their meshes.
  {
    std::lock_guard<std::mutex> lock(g_brushLock);
    g_brushIndex.reset();
    g_brushSeen.clear();
  }
  static const auto removeScene =
      sceneFunction<PFN_remixapi_RemoveSceneInstancesEXT>("remixapi_RemoveSceneInstancesEXT");
  for (auto &[key, instance] : g_world.brushInstances)
    if (removeScene && !instance.scene.empty())
      removeScene(instance.scene.data(), uint32_t(instance.scene.size()));
  g_world.brushInstances.clear();
  for (auto &[index, model] : g_world.brushModels)
    for (auto &[key, group] : model.groups)
      if (group.mesh && g_world.api) {
        g_world.api->DestroyMesh(group.mesh);
        group.mesh = nullptr;
      }
  if (g_world.batchValid && g_world.api) {
    using BatchFn = remixapi_ErrorCode(REMIXAPI_CALL *)(uint64_t);
    if (auto drop = reinterpret_cast<BatchFn>(
            GetProcAddress(GetModuleHandleW(L"remix_bridge.dll"), "openremix_bridge_DeleteBatch")))
      drop(kBatchId);
  }
  for (auto &m : g_world.materials)
    if (m.owned && m.ref.handle && g_world.api)
      g_world.api->DestroyMaterial(m.ref.handle);
  for (auto &normal : g_world.surfaceNormals)
    if (normal->texture && g_world.api)
      g_world.api->DestroyTexture(normal->texture);
  g_world.surfaceNormals.clear();
  for (auto tint : g_world.opticalTints)
    if (g_world.api)
      g_world.api->DestroyTexture(tint);
  g_world.opticalTints.clear();
  g_world.animatedTints.clear();
  g_world.liveMaterials.clear();
  for (auto &[key, group] : g_world.overlayGroups)
    if (group.mesh && g_world.api)
      g_world.api->DestroyMesh(group.mesh);
  for (auto &[key, group] : g_world.layerGroups)
    if (group.mesh && g_world.api)
      g_world.api->DestroyMesh(group.mesh);
  for (auto &[key, group] : g_world.detailGroups)
    if (group.mesh && g_world.api)
      g_world.api->DestroyMesh(group.mesh);
  for (auto &[key, model] : g_world.propModels)
    for (auto &part : model.parts)
      if (part.mesh && g_world.api)
        g_world.api->DestroyMesh(part.mesh);
  for (auto &model : g_world.clippedSkyModels)
    for (auto &part : model->parts)
      if (part.mesh && g_world.api)
        g_world.api->DestroyMesh(part.mesh);
  for (auto &[key, group] : g_world.groups)
    if (group.mesh && g_world.api)
      g_world.api->DestroyMesh(group.mesh);
}

// Static props (game lump "sprp", version 9/10 placements of at least 72 bytes).
bool skyTraceEnabled() {
  static const bool enabled = [] {
    char v[8] = {};
    return !(GetEnvironmentVariableA("OPENREMIX_PROXY_SKY_TRACE", v, sizeof(v)) && v[0] == '0');
  }();
  return enabled;
}

// A 3D skybox point in world space (where the main camera sees it).
void skyToWorld(const float in[3], float out[3]) {
  for (int k = 0; k < 3; ++k)
    out[k] = (in[k] - g_world.skyOrigin[k]) * g_world.skyScale;
}

// Whether a point lies in space the player can occupy (an empty leaf of the
// main map): skybox geometry there stands in for the map itself. Skybox
// scenery lands behind the map's sky brushes, in solid or outside space.
bool insidePlayable(const Bsp &bsp, const float p[3]) {
  const int leaf = leafAt(bsp, p);
  return leaf >= 0 && size_t(leaf) < g_world.leafPlayable.size() && g_world.leafPlayable[leaf];
}

// Clips a convex polygon against the map's BSP: the pieces outside playable
// space (solid, or beyond the map) go to `out`. `split` reports any cut or
// drop, so an untouched polygon can keep its original vertices.
struct SkyClipResult { bool split = false, removed = false; };
void clipOutsidePlayable(const Bsp &bsp, int index, std::vector<remixapi_HardcodedVertex> polygon,
                         std::vector<std::vector<remixapi_HardcodedVertex>> &out, SkyClipResult &result, int depth = 0,
                         std::vector<std::vector<remixapi_HardcodedVertex>> *inside = nullptr) {
  const auto [nodes, nodeCount] = bsp.lump<Node>(kNodes);
  const auto [planes, planeCount] = bsp.lump<Plane>(kPlanes);
  if (polygon.size() < 3)
    return;
  if (index < 0) {
    const int leaf = -1 - index;
    if (size_t(leaf) < g_world.leafPlayable.size() && g_world.leafPlayable[leaf]) {
      result.split = result.removed = true;
      if (inside)
        inside->push_back(std::move(polygon));
      return;
    }
    out.push_back(std::move(polygon));
    return;
  }
  if (size_t(index) >= nodeCount || size_t(nodes[index].plane) >= planeCount || depth > 256) {
    out.push_back(std::move(polygon));
    return;
  }
  const Plane &plane = planes[nodes[index].plane];
  constexpr float kEpsilon = .01f;
  std::vector<float> d(polygon.size());
  bool front = false, back = false;
  for (size_t i = 0; i < polygon.size(); ++i) {
    d[i] = dot(plane.normal, polygon[i].position) - plane.dist;
    front |= d[i] > kEpsilon;
    back |= d[i] < -kEpsilon;
  }
  if (!back) // on the plane counts as in front, as leafAt does
    return clipOutsidePlayable(bsp, nodes[index].children[0], std::move(polygon), out, result, depth + 1, inside);
  if (!front)
    return clipOutsidePlayable(bsp, nodes[index].children[1], std::move(polygon), out, result, depth + 1, inside);
  result.split = true;
  auto lerp = [](const remixapi_HardcodedVertex &a, const remixapi_HardcodedVertex &b, float t) {
    remixapi_HardcodedVertex v = a;
    for (int k = 0; k < 3; ++k) {
      v.position[k] = a.position[k] + (b.position[k] - a.position[k]) * t;
      v.normal[k] = a.normal[k] + (b.normal[k] - a.normal[k]) * t;
    }
    for (int k = 0; k < 2; ++k)
      v.texcoord[k] = a.texcoord[k] + (b.texcoord[k] - a.texcoord[k]) * t;
    v.color = 0;
    for (int shift = 0; shift < 32; shift += 8) {
      const float ca = float((a.color >> shift) & 255), cb = float((b.color >> shift) & 255);
      v.color |= uint32_t(std::lround(ca + (cb - ca) * t)) << shift;
    }
    const float length = std::sqrt(dot(v.normal, v.normal));
    if (length > 1e-6f)
      for (float &n : v.normal)
        n /= length;
    return v;
  };
  std::vector<remixapi_HardcodedVertex> frontPart, backPart;
  for (size_t i = 0; i < polygon.size(); ++i) {
    const size_t j = (i + 1) % polygon.size();
    if (d[i] >= 0)
      frontPart.push_back(polygon[i]);
    if (d[i] < 0)
      backPart.push_back(polygon[i]);
    if ((d[i] >= 0) != (d[j] >= 0)) {
      const auto v = lerp(polygon[i], polygon[j], d[i] / (d[i] - d[j]));
      frontPart.push_back(v);
      backPart.push_back(v);
    }
  }
  clipOutsidePlayable(bsp, nodes[index].children[0], std::move(frontPart), out, result, depth + 1, inside);
  clipOutsidePlayable(bsp, nodes[index].children[1], std::move(backPart), out, result, depth + 1, inside);
}

void noteSkyReach(const float p[3]) {
  float d2 = 0;
  for (int k = 0; k < 3; ++k) {
    const float c = .5f * (g_world.playableMins[k] + g_world.playableMaxs[k]);
    d2 += (p[k] - c) * (p[k] - c);
  }
  g_world.skyReach = std::max(g_world.skyReach, std::sqrt(d2));
}

// Shared original meshes remain available to placements which need no cut.
// A cut placement keeps its model transform and replacement hash; only its base
// mesh changes, so material/mesh replacement lookup retains the original identity.
const PropModel *clipSkyProp(const Bsp &bsp, const PropModel &source, const float (&transform)[3][4]) {
  std::vector<sky::ClippedMesh> parts;
  bool changed = false;
  for (const auto &part : source.parts) {
    parts.push_back(sky::clipPlacedMesh(part.loadVertices, part.indices, transform,
        [&](sky::Polygon triangle, std::vector<sky::Polygon> &pieces) {
          SkyClipResult result;
          clipOutsidePlayable(bsp, 0, std::move(triangle), pieces, result);
          return result.removed;
        }));
    changed |= parts.back().changed;
  }
  if (!changed) return &source;
  auto model = std::make_unique<PropModel>();
  model->engineParts = source.engineParts;
  model->missingBakeOccluders = source.missingBakeOccluders;
  model->additiveEngineParts = source.additiveEngineParts;
  model->engineMaterials = source.engineMaterials;
  for (size_t i = 0; i < parts.size(); ++i) {
    auto &geometry = parts[i];
    if (geometry.indices.empty()) continue;
    remixapi_MeshInfoSurfaceTriangles surface{};
    surface.vertices_values = geometry.vertices.data();
    surface.vertices_count = geometry.vertices.size();
    surface.indices_values = geometry.indices.data();
    surface.indices_count = geometry.indices.size();
    remixapi_MeshInfo info{};
    info.sType = REMIXAPI_STRUCT_TYPE_MESH_INFO;
    auto hash = XXH3_64bits_withSeed(geometry.vertices.data(), geometry.vertices.size() * sizeof(sky::Vertex),
                                  source.parts[i].replacementHash);
    info.hash = XXH3_64bits_withSeed(geometry.indices.data(), geometry.indices.size() * sizeof(uint32_t), hash) | 1;
    info.surfaces_values = &surface;
    info.surfaces_count = 1;
    PropPart part;
    part.material = source.parts[i].material;
    part.replacementHash = source.parts[i].replacementHash;
    part.alternateHash = source.parts[i].alternateHash;
    if (g_world.api->CreateMesh(&info, &part.mesh) != REMIXAPI_ERROR_CODE_SUCCESS) {
      for (auto &made : model->parts) g_world.api->DestroyMesh(made.mesh);
      ++g_world.propModelsFailed; // refuse an incomplete map bake; engine retains fallback ownership
      std::fprintf(stderr, "Clipped sky prop mesh upload failed\n");
      return nullptr;
    }
    for (const auto &vertex : geometry.vertices)
      part.positions.insert(part.positions.end(), std::begin(vertex.position), std::end(vertex.position));
    part.indices = std::move(geometry.indices);
    model->parts.push_back(std::move(part));
  }
  if (model->parts.empty()) return nullptr;
  const auto *result = model.get();
  g_world.clippedSkyModels.push_back(std::move(model));
  return result;
}

template <typename InSky> void loadProps(const Bsp &bsp, const InSky &inSky) {
  // OPENREMIX_PROXY_BSP_PROPS=0 leaves static props to the engine.
  static const bool enabled = [] {
    char v[8] = {};
    return !(GetEnvironmentVariableA("OPENREMIX_PROXY_BSP_PROPS", v, sizeof(v)) && v[0] == '0');
  }();
  if (!enabled)
    return;
  const auto [directory, bytes] = bsp.lump<uint8_t>(kGameLump);
  if (!directory || bytes < 4)
    return;
  int32_t count;
  std::memcpy(&count, directory, 4);
  size_t start = 0, length = 0;
  uint16_t version = 0;
  bool compressedProps = false;
  for (int32_t i = 0; i < count && size_t(4 + (i + 1) * 16) <= bytes; ++i) {
    int32_t id, offset, size;
    uint16_t flags;
    std::memcpy(&id, directory + 4 + i * 16, 4);
    std::memcpy(&flags, directory + 8 + i * 16, 2);
    std::memcpy(&version, directory + 10 + i * 16, 2);
    std::memcpy(&offset, directory + 12 + i * 16, 4);
    std::memcpy(&size, directory + 16 + i * 16, 4);
    // Flag 1: compressed (an LZMA blob there; size is the decoded size).
    if (id == 0x73707270 && offset > 0 && size > 0 && size_t(offset) < bsp.file->size() &&
        ((flags & 1) || uint64_t(offset) + size <= bsp.file->size())) {
      start = size_t(offset);
      length = size_t(size);
      compressedProps = (flags & 1) != 0;
      break;
    }
  }
  // sprp v4 (HL2-era) .. v12: origin 0, angles 12, model 24, skin 32 in all.
  if (!length || version < 4)
    return;
  std::vector<uint8_t> lump;
  if (!bsp.gameLump(start, length, compressedProps, lump))
    return;
  const int32_t names = i32(lump, 0);
  size_t at = 4 + size_t(std::max(names, 0)) * 128;
  const int32_t leaves = i32(lump, at);
  const size_t leafList = at + 4;
  at += 4 + size_t(std::max(leaves, 0)) * 2;
  const int32_t props = i32(lump, at);
  at += 4;
  if (names <= 0 || props <= 0 || at > lump.size())
    return;
  const size_t stride = (lump.size() - at) / size_t(props);
  if (stride < 56) // v4 records are 56 bytes (GMod's gm_construct: v6, 64)
    return;
  for (int32_t p = 0; p < props; ++p) {
    const size_t rec = at + size_t(p) * stride;
    float origin[3], angles[3];
    uint16_t modelIndex = 0;
    int32_t skin = 0;
    if (!get(lump, rec, origin) || !get(lump, rec + 12, angles) || !get(lump, rec + 24, modelIndex) ||
        !get(lump, rec + 32, skin) || modelIndex >= names)
      continue;
    const std::string path = lower(cstring(lump, 4 + size_t(modelIndex) * 128));
    auto [it, fresh] = g_world.propModels.try_emplace({path, skin});
    if (fresh && !loadPropModel(path, skin, it->second)) {
      ++g_world.propModelsFailed;
      g_world.failedModels.push_back(path);
    }
    if (it->second.parts.empty())
      continue;
    // 3D skybox props stay with the engine: they are seen only through the
    // sky camera, which the engine's sky view already draws in full.
    Prop prop;
    angleMatrix(angles, origin, prop.transform);
    // A prop of the 3D skybox: its origin in the skybox, or, where the origin
    // lies in solid (a building sunk into the skybox's ground:
    // gm_excess_construct_13's), the leaves the map compiler listed it in
    // (record offsets 26 and 28: first leaf and count in the lump's leaf list).
    bool skyProp = inSky(origin);
    if (!skyProp && g_world.skyArea >= 0) {
      uint16_t firstLeaf = 0, leafCount = 0;
      if (get(lump, rec + 26, firstLeaf) && get(lump, rec + 28, leafCount))
        for (uint32_t l = firstLeaf; l < uint32_t(firstLeaf) + leafCount && l < uint32_t(std::max(leaves, 0)); ++l) {
          uint16_t leaf = 0;
          if (get(lump, leafList + size_t(l) * 2, leaf) && leaf < g_world.leafAreas.size() &&
              g_world.leafAreas[leaf] == g_world.skyArea) {
            skyProp = true;
            ++g_world.skyPropsByLeaf;
            break;
          }
        }
    }
    if (skyProp) {
      ++g_world.skyProps;
      if (!g_world.skyTraced)
        continue;
      {
        auto &placed = g_world.skyPropRows.emplace_back();
        std::memcpy(placed.rows.data(), prop.transform, sizeof(prop.transform));
        placed.whole = !it->second.engineParts;
      }
      float moved[3];
      skyToWorld(origin, moved);
      for (int r = 0; r < 3; ++r) {
        for (int c = 0; c < 3; ++c)
          prop.transform[r][c] *= g_world.skyScale;
        prop.transform[r][3] = moved[r];
      }
      try {
        prop.model = clipSkyProp(bsp, it->second, prop.transform);
      } catch (const std::exception &error) {
        ++g_world.propModelsFailed;
        std::fprintf(stderr, "Sky prop clipping refused %s: %s\n", path.c_str(), error.what());
        continue;
      }
      if (!prop.model) {
        ++g_world.skyStandInProps;
        continue;
      }
      noteSkyReach(moved);
      ++g_world.skyTracedProps;
      prop.skyTraced = true;
      for (const auto &part : prop.model->parts)
        part.skyMaterial = litMaterial(part.material);
    } else prop.model = &it->second;
    prop.id = XXH3_64bits_withSeed(&p, sizeof(p), 0x70726f70ull) | 1;
    g_world.propCells[propCell(origin)].push_back(uint32_t(g_world.props.size()));
    g_world.props.push_back(prop);
  }
  // The API copied vertices at CreateMesh. Retain only the existing compact
  // position/index occluders; full attributes were needed solely during loading.
  for (auto &[key, model] : g_world.propModels)
    for (auto &part : model.parts)
      std::vector<remixapi_HardcodedVertex>().swap(part.loadVertices);
}

// --- Detail props (game lump "dprp") ------------------------------------------
// The map's grass, bushes and small plants: sprites cut from the detail
// material's texture, and small models. The client's detail object system
// rebuilds the sprites every frame as quads turned to face the camera, in a
// dynamic buffer: traced, that was thousands of new alpha-tested quads a frame
// (an acceleration structure rebuild each time, and no history for the
// denoisers: flicker). Here they are built once per map as fixed world-space
// geometry, static instances like the map's own, and the engine's draws of
// them are dropped (providesDetailSprites, isDetailModel).
// OPENREMIX_PROXY_BSP_DETAIL=0 leaves them to the engine.
#pragma pack(push, 1)
// DetailObjectLump_t of dprp version 4, the only version Source SDK 2013's
// client reads (HL2, GMod): 52 bytes.
struct DetailObject {
  float origin[3], angles[3];
  uint16_t detailModel, leaf; // a model or sprite dictionary index, by type
  uint8_t lighting[4];        // ColorRGBExp32: the map compiler's lighting at the object
  uint32_t lightStyles;
  uint8_t lightStyleCount, swayAmount, shapeAngle, shapeSize, orientation, padding2[3], type, padding3[3];
  float scale; // of sprites
};
// DetailSpriteDictLump_t: the sprite's extent about its origin (x along its
// right, y up) and its corners in the detail texture.
struct DetailSprite {
  float ul[2], lr[2], texUL[2], texLR[2];
};
#pragma pack(pop)
static_assert(sizeof(DetailObject) == 52 && sizeof(DetailSprite) == 32, "detail lump layouts");
// DetailPropType_t.
enum : uint8_t { kDetailModel = 0, kDetailSprite = 1, kDetailShapeCross = 2, kDetailShapeTri = 3 };

bool detailEnabled() {
  static const bool enabled = [] {
    char v[8] = {};
    return !(GetEnvironmentVariableA("OPENREMIX_PROXY_BSP_DETAIL", v, sizeof(v)) && v[0] == '0');
  }();
  return enabled;
}

// A game lump by its id ("dprp" read as a little-endian int), decoded when
// compressed, and its version. False: the map has none.
bool gameLump(const Bsp &bsp, uint32_t wanted, std::vector<uint8_t> &out, uint16_t &version) {
  const auto [directory, bytes] = bsp.lump<uint8_t>(kGameLump);
  if (!directory || bytes < 4)
    return false;
  int32_t count;
  std::memcpy(&count, directory, 4);
  for (int32_t i = 0; i < count && size_t(4 + (i + 1) * 16) <= bytes; ++i) {
    int32_t id, offset, size;
    uint16_t flags, lumpVersion;
    std::memcpy(&id, directory + 4 + i * 16, 4);
    std::memcpy(&flags, directory + 8 + i * 16, 2);
    std::memcpy(&lumpVersion, directory + 10 + i * 16, 2);
    std::memcpy(&offset, directory + 12 + i * 16, 4);
    std::memcpy(&size, directory + 16 + i * 16, 4);
    if (uint32_t(id) != wanted || offset <= 0 || size <= 0 || size_t(offset) >= bsp.file->size())
      continue;
    version = lumpVersion;
    // Flag 1: compressed (an LZMA blob there), as loadProps reads "sprp".
    return bsp.gameLump(size_t(offset), size_t(size), (flags & 1) != 0, out);
  }
  return false;
}

// The detail sprite material (the one isDetailSpriteMaterial names), as the
// path tracer draws it. Its VMT is UnlitGeneric, translucent, with vertex
// colour and alpha: the engine lights each sprite with the lighting the map
// compiler baked there and fades it out with distance through the vertex
// alpha. Here it is lit by the path tracer and alpha-tested (GMod's VMT
// dropped $alphatest only because it broke that fade, which fixed geometry
// does not have): at its $alphatestreference, else half way, which keeps the
// blades about as wide as the blended sprites looked. -1: no texture.
int detailSpriteMaterial() {
  KeyValues kv;
  if (!loadMaterial(g_detailMaterial, kv) || kv.values["$basetexture"].empty())
    return -1;
  Material m;
  m.name = g_detailMaterial;
  m.baseTexture = lower(kv.values["$basetexture"]);
  m.candidates = textureHashes(m.baseTexture);
  if (m.candidates.empty())
    return -1;
  m.alphaTest = true;
  m.alphaRef = 128;
  if (kv.values.count("$alphatestreference")) {
    const float r = float(std::atof(kv.values["$alphatestreference"].c_str()));
    if (r > 0)
      m.alphaRef = uint8_t(std::clamp(r, 0.0f, 1.0f) * 255 + 0.5f);
  }
  m.noCull = true;
  m.pointSample = std::atoi(kv.values["$pointsample"].c_str()) != 0 || texturePointSample(m.baseTexture);
  m.shading.base = m.baseTexture;
  m.categories |= textureCategories(m.baseTexture, m.candidates);
  if (m.categories & (REMIXAPI_INSTANCE_CATEGORY_BIT_IGNORE | REMIXAPI_INSTANCE_CATEGORY_BIT_HIDDEN))
    return -1;
  const int slot = int(g_world.materials.size());
  g_world.materials.push_back(std::move(m));
  return slot;
}

// A texture's width over its height (VTF header), 1 when unknown. Source
// stretches the sprites' V coordinates by it for a texture wider than tall
// (CDetailObjectSystem::LevelInitPreEntity: "non-square textures (cropped)").
float textureAspect(const std::string &texture) {
  std::vector<uint8_t> vtf;
  uint16_t width = 0, height = 0;
  if (!fs::read(vtfPath(texture), vtf) || vtf.size() < 20 || std::memcmp(vtf.data(), "VTF", 3) != 0 ||
      !get(vtf, 16, width) || !get(vtf, 18, height) || !width || !height)
    return 1;
  return float(width) / float(height);
}

// Source's AngleVectors: forward, right and up of a QAngle.
void angleVectors(const float angles[3], float forward[3], float right[3], float up[3]) {
  const float zero[3] = {};
  float m[3][4];
  angleMatrix(angles, zero, m);
  for (int k = 0; k < 3; ++k) {
    forward[k] = m[k][0];
    right[k] = -m[k][1]; // the matrix's second column is left
    up[k] = m[k][2];
  }
}

// One detail quad laid out as Source's DrawSwayingQuad lays it out (corners
// o, o + h, o + h + w, o + w; texcoords t0 at o, t1 across), once per face:
// each face wound clockwise seen from its side (the map's convention: see
// PropPart), for an instance that is not double-sided. Two faces because of
// their normals: they point mostly up, tilted towards their own side,
// normalize(up + 0.5 n) (63 degrees above the horizon), so the blades light
// like the ground they stand on (a sun from above lights both sides of a
// clump) instead of as thin vertical cards, black on the side away from the
// light. One two-sided quad cannot carry that: the path tracer turns a
// shading normal to the side the ray comes from, and an upward normal turned
// to the far side points down.
void detailQuad(Geometry &g, const float o[3], const float w[3], const float h[3], const float t0[2], const float t1[2]) {
  float n[3] = {w[1] * h[2] - w[2] * h[1], w[2] * h[0] - w[0] * h[2], w[0] * h[1] - w[1] * h[0]};
  const float length = std::sqrt(dot(n, n));
  if (!(length > 1e-6f))
    return;
  for (float &x : n)
    x /= length;
  const float corners[4][3] = {{o[0], o[1], o[2]},
                               {o[0] + h[0], o[1] + h[1], o[2] + h[2]},
                               {o[0] + h[0] + w[0], o[1] + h[1] + w[1], o[2] + h[2] + w[2]},
                               {o[0] + w[0], o[1] + w[1], o[2] + w[2]}};
  const float uv[4][2] = {{t0[0], t0[1]}, {t0[0], t1[1]}, {t1[0], t1[1]}, {t1[0], t0[1]}};
  for (int side = 0; side < 2; ++side) {
    const float s = side ? -1.0f : 1.0f;
    const float face[3] = {n[0] * s, n[1] * s, n[2] * s};
    float shade[3] = {.5f * face[0], .5f * face[1], .5f * face[2] + 1};
    const float shadeLength = std::sqrt(dot(shade, shade));
    for (float &x : shade)
      x /= shadeLength;
    // A quad lying (nearly) flat: its face's own normal on its underside.
    if (dot(shade, face) < .1f)
      std::memcpy(shade, face, sizeof(shade));
    const uint32_t base = uint32_t(g.vertices.size());
    for (int c = 0; c < 4; ++c) {
      remixapi_HardcodedVertex v = {};
      std::memcpy(v.position, corners[c], sizeof(v.position));
      std::memcpy(v.normal, shade, sizeof(v.normal));
      v.texcoord[0] = uv[c][0];
      v.texcoord[1] = uv[c][1];
      v.color = 0xffffffff;
      g.vertices.push_back(v);
    }
    // cross(h, w) is -n: (0, 1, 2) is clockwise seen from n's side.
    if (!side)
      g.indices.insert(g.indices.end(), {base, base + 1, base + 2, base, base + 2, base + 3});
    else
      g.indices.insert(g.indices.end(), {base, base + 2, base + 1, base, base + 3, base + 2});
  }
  g_world.detail.triangles += 4;
}

template <typename InSky> void loadDetail(const Bsp &bsp, const InSky &inSky) {
  auto &stats = g_world.detail;
  if (!detailEnabled()) {
    stats.state = "off (OPENREMIX_PROXY_BSP_DETAIL=0)";
    return;
  }
  std::vector<uint8_t> lump;
  uint16_t version = 0;
  if (!gameLump(bsp, 0x64707270, lump, version))
    return;
  stats.version = version;
  // Older versions the client ignores ("Map uses old detail prop file
  // format"); newer ones (other branches' maps) are left to their engine.
  if (version != 4) {
    stats.state = "lump version not 4: left to the engine";
    return;
  }
  stats.state = "malformed lump: left to the engine";
  size_t at = 0;
  const int32_t names = i32(lump, at);
  at += 4;
  if (names < 0 || lump.size() < at || size_t(names) > (lump.size() - at) / 128)
    return;
  std::vector<std::string> models;
  for (int32_t m = 0; m < names; ++m, at += 128) {
    const auto *name = reinterpret_cast<const char *>(lump.data() + at);
    models.push_back(lower(std::string(name, strnlen(name, 128))));
  }
  const int32_t spriteCount = i32(lump, at);
  at += 4;
  if (spriteCount < 0 || at > lump.size() || size_t(spriteCount) > (lump.size() - at) / sizeof(DetailSprite))
    return;
  std::vector<DetailSprite> sprites{size_t(spriteCount)};
  if (spriteCount)
    std::memcpy(sprites.data(), lump.data() + at, sprites.size() * sizeof(DetailSprite));
  at += sprites.size() * sizeof(DetailSprite);
  const int32_t objectCount = i32(lump, at);
  at += 4;
  // The objects end the lump: a branch whose version 4 records differ in size
  // is not read as this one.
  if (objectCount < 0 || at > lump.size() || lump.size() - at != size_t(objectCount) * sizeof(DetailObject))
    return;
  stats.objects = uint32_t(objectCount);
  stats.state = "built";
  // The sprites' material and its texture's aspect (V stretch, as Source).
  int material = -1;
  float stretch = 1;
  if (!sprites.empty()) {
    material = stats.material = detailSpriteMaterial();
    if (material >= 0) {
      stats.textureRatio = textureAspect(g_world.materials[size_t(material)].baseTexture);
      stretch = stats.textureRatio > 1 ? stats.textureRatio : 1;
    } else {
      stats.state = "built (the sprite material has no texture: sprites left to the engine)";
    }
  }
  // Small cells: the distance cut (submit) shows and hides whole cells.
  constexpr float kCell = 256;
  for (int32_t i = 0; i < objectCount; ++i) {
    DetailObject o;
    std::memcpy(&o, lump.data() + at + size_t(i) * sizeof(DetailObject), sizeof(o));
    // Source alternates the sprites' horizontal flip over every object,
    // starting unflipped (CDetailObjectSystem::UnserializeModels).
    const bool flipped = (i & 1) != 0;
    bool finite = std::isfinite(o.scale);
    for (int k = 0; k < 3; ++k)
      finite &= std::isfinite(o.origin[k]) && std::isfinite(o.angles[k]);
    if (o.type > kDetailShapeTri) {
      ++stats.skippedType;
      continue;
    }
    if (!finite) {
      ++stats.skippedInvalid;
      continue;
    }
    // What the 3D skybox shows stays with the engine's sky view.
    if (inSky(o.origin)) {
      ++stats.skippedSky;
      continue;
    }
    if (o.type == kDetailModel) {
      if (o.detailModel >= models.size()) {
        ++stats.skippedInvalid;
        continue;
      }
      // As a static prop, its materials lit (litMaterial). A model the engine
      // still draws part of (translucent meshes) stays with the engine whole:
      // its draws are matched by placement and dropped as one.
      const std::string &path = models[o.detailModel];
      auto [it, fresh] = g_world.propModels.try_emplace({path, -2});
      if (fresh && !loadPropModel(path, 0, it->second, true))
        g_world.failedModels.push_back(path);
      if (it->second.parts.empty() || it->second.engineParts) {
        ++stats.skippedModels;
        continue;
      }
      Prop prop;
      angleMatrix(o.angles, o.origin, prop.transform);
      prop.model = &it->second;
      prop.detail = true;
      prop.id = XXH3_64bits_withSeed(&i, sizeof(i), 0x6470726f70ull) | 1;
      g_world.detailModelCells[propCell(o.origin)].push_back(uint32_t(g_world.props.size()));
      g_world.props.push_back(prop);
      ++stats.models;
      continue;
    }
    if (o.detailModel >= sprites.size() || !(o.scale > 0)) {
      ++stats.skippedInvalid;
      continue;
    }
    if (material < 0)
      continue;
    const DetailSprite &sprite = sprites[o.detailModel];
    const float ul[2] = {sprite.ul[0] * o.scale, sprite.ul[1] * o.scale};
    const float lr[2] = {sprite.lr[0] * o.scale, sprite.lr[1] * o.scale};
    float texUL[2] = {sprite.texUL[0], sprite.texUL[1] * stretch};
    float texLR[2] = {sprite.texLR[0], sprite.texLR[1] * stretch};
    if (!flipped)
      std::swap(texUL[0], texLR[0]);
    const std::array<int32_t, 3> key = {int32_t(std::floor(o.origin[0] / kCell)),
                                        int32_t(std::floor(o.origin[1] / kCell)),
                                        int32_t(std::floor(o.origin[2] / kCell))};
    Geometry &g = g_world.detailGroups[key].surfaces[uint32_t(material)];
    auto along = [](const float *p, const float *a, float s, const float *b, float t, float out[3]) {
      for (int k = 0; k < 3; ++k)
        out[k] = p[k] + a[k] * s + b[k] * t;
    };
    float forward[3], right[3], up[3], corner[3], width[3], height[3];
    angleVectors(o.angles, forward, right, up);
    if (o.type == kDetailSprite && o.orientation == 0) {
      // DrawTypeSprite: in the plane of the object's angles.
      along(o.origin, right, ul[0], up, ul[1], corner);
      for (int k = 0; k < 3; ++k) {
        width[k] = right[k] * (lr[0] - ul[0]);
        height[k] = up[k] * (lr[1] - ul[1]);
      }
      detailQuad(g, corner, width, height, texUL, texLR);
      ++stats.sprites;
    } else if (o.type == kDetailSprite) {
      // Screen-aligned (ComputeAngles: 1 turned towards the camera, 2 about
      // the vertical axis, nearly all of HL2's grass), which fixed geometry
      // cannot be: two upright quads crossed at the object's origin, each the
      // whole sprite, turned by a hash of the object so the field does not
      // line up.
      const uint64_t hash = XXH3_64bits_withSeed(o.origin, sizeof(o.origin), uint64_t(i));
      const float yaw = float(hash % 3600) * (3.14159265f / 1800);
      const float vertical[3] = {0, 0, 1};
      for (int q = 0; q < 2; ++q) {
        const float a = yaw + float(q) * 1.57079633f;
        const float r[3] = {std::cos(a), std::sin(a), 0};
        along(o.origin, r, ul[0], vertical, ul[1], corner);
        for (int k = 0; k < 3; ++k) {
          width[k] = r[k] * (lr[0] - ul[0]);
          height[k] = vertical[k] * (lr[1] - ul[1]);
        }
        detailQuad(g, corner, width, height, texUL, texLR);
      }
      ++stats.sprites;
      ++stats.screenAligned;
    } else if (o.type == kDetailShapeCross) {
      // DrawTypeShapeCross: four half-width quads out from the object's
      // vertical axis, along its back, left, forward and right (south, west,
      // north, east), each half of the sprite.
      const float halfWidth = (lr[0] - ul[0]) / 2, tall = lr[1] - ul[1];
      float base[3];
      along(o.origin, up, ul[1], up, 0, base);
      const float middle[2] = {(texUL[0] + texLR[0]) / 2, texUL[1]};
      const float lowerLeft[2] = {texUL[0], texLR[1]};
      const float directions[4] = {-1, -1, 1, 1};
      for (int b = 0; b < 4; ++b) {
        const float *axis = b == 0 || b == 2 ? forward : right;
        for (int k = 0; k < 3; ++k) {
          width[k] = axis[k] * halfWidth * directions[b];
          height[k] = up[k] * tall;
        }
        detailQuad(g, base, width, height, middle, b == 0 || b == 3 ? texLR : lowerLeft);
      }
      ++stats.crosses;
    } else {
      // DrawTypeShapeTri: three quads at 120 degrees about the object's up,
      // each tilted by shapeAngle and pushed out by shapeSize of its width.
      float rotation[3][4];
      angleMatrix(o.angles, o.origin, rotation);
      const float flWidth = lr[0] - ul[0], flHeight = lr[1] - ul[1];
      for (int side = 0; side < 3; ++side) {
        const float rotated[3] = {float(o.shapeAngle), float(side * 120), 0};
        float f0[3], r0[3], u0[3], f[3], r[3], u[3];
        angleVectors(rotated, f0, r0, u0);
        for (int k = 0; k < 3; ++k) {
          f[k] = rotation[k][0] * f0[0] + rotation[k][1] * f0[1] + rotation[k][2] * f0[2];
          r[k] = rotation[k][0] * r0[0] + rotation[k][1] * r0[1] + rotation[k][2] * r0[2];
          u[k] = rotation[k][0] * u0[0] + rotation[k][1] * u0[1] + rotation[k][2] * u0[2];
        }
        along(o.origin, r, ul[0], u, ul[1], corner);
        for (int k = 0; k < 3; ++k) {
          corner[k] += f[k] * (float(o.shapeSize) / 255) * flWidth;
          width[k] = r[k] * flWidth;
          height[k] = u[k] * flHeight;
        }
        detailQuad(g, corner, width, height, texUL, texLR);
      }
      ++stats.tris;
    }
  }
  for (auto it = g_world.detailGroups.begin(); it != g_world.detailGroups.end();) {
    for (auto s = it->second.surfaces.begin(); s != it->second.surfaces.end();)
      s = s->second.indices.empty() ? it->second.surfaces.erase(s) : std::next(s);
    if (it->second.surfaces.empty()) {
      it = g_world.detailGroups.erase(it);
      continue;
    }
    Group &group = it->second;
    const Material &m = g_world.materials[size_t(material)];
    group.alphaTest = true;
    group.alphaRef = m.alphaRef;
    group.categories = m.categories;
    group.id = XXH3_64bits_withSeed(it->first.data(), sizeof(it->first), 0x6474616cull) | 1;
    DetailUnit unit;
    unit.group = true;
    unit.key = it->first;
    float lo[3] = {FLT_MAX, FLT_MAX, FLT_MAX}, hi[3] = {-FLT_MAX, -FLT_MAX, -FLT_MAX};
    for (const auto &[index, geometry] : group.surfaces)
      for (const auto &v : geometry.vertices)
        for (int k = 0; k < 3; ++k) {
          lo[k] = std::min(lo[k], v.position[k]);
          hi[k] = std::max(hi[k], v.position[k]);
        }
    for (int k = 0; k < 3; ++k)
      unit.center[k] = (lo[k] + hi[k]) / 2;
    g_world.detailUnits.push_back(unit);
    ++it;
  }
  for (const auto &[cell, indices] : g_world.detailModelCells)
    for (uint32_t index : indices) {
      DetailUnit unit;
      unit.prop = index;
      for (int k = 0; k < 3; ++k)
        unit.center[k] = g_world.props[index].transform[k][3];
      g_world.detailUnits.push_back(unit);
    }
  // The distance the engine shows them to. Its detail object system fades
  // them out with the camera's squared distance d2, from (cl_detaildist -
  // cl_detailfade)^2 to cl_detaildist^2 (BuildDetailObjectRenderLists; 800
  // and 1200 units by default), and an env_detail_controller lowers both
  // (LevelInitPostEntity: cl_detailfade = min(cl_detailfade, fademindist),
  // cl_detaildist = min(cl_detaildist, fademaxdist)). Fixed geometry cannot
  // fade, so it is cut where that fade is half way (alpha 0.5, d2 midway):
  // 1020 units by default. Cut by whole cells (by their centre) it is a band
  // about as wide as the engine's fade. OPENREMIX_PROXY_DETAIL_DIST and
  // OPENREMIX_PROXY_DETAIL_FADE stand in for the console variables, which the
  // proxy does not read; a distance of 0 shows everything.
  auto setting = [](const char *name, float fallback) {
    char v[32] = {};
    return GetEnvironmentVariableA(name, v, sizeof(v)) ? float(std::atof(v)) : fallback;
  };
  stats.dist = setting("OPENREMIX_PROXY_DETAIL_DIST", 1200);
  stats.fade = setting("OPENREMIX_PROXY_DETAIL_FADE", 400);
  {
    const auto [text, length] = bsp.lump<char>(kEntities);
    const std::string entities = text ? std::string(text, length) : std::string();
    for (size_t open = entities.find('{'); open != std::string::npos; open = entities.find('{', open + 1)) {
      const size_t close = entities.find('}', open);
      if (close == std::string::npos)
        break;
      KeyValues kv;
      if (!parseKeyValues("entity " + entities.substr(open, close - open + 1), kv) ||
          lower(kv.values["classname"]) != "env_detail_controller")
        continue;
      stats.controller = true;
      if (kv.values.count("fademindist"))
        stats.fade = std::min(stats.fade, float(std::atof(kv.values["fademindist"].c_str())));
      if (kv.values.count("fademaxdist"))
        stats.dist = std::min(stats.dist, float(std::atof(kv.values["fademaxdist"].c_str())));
      break;
    }
  }
  const float fadeStart = std::max(stats.dist - stats.fade, 0.0f);
  stats.cut = stats.dist > 0 ? std::sqrt((stats.dist * stats.dist + fadeStart * fadeStart) / 2) : 0;
  for (auto &[key, model] : g_world.propModels)
    for (auto &part : model.parts)
      std::vector<remixapi_HardcodedVertex>().swap(part.loadVertices);
}

// A face's triangles in world space (displacements tessellated).
std::vector<std::array<std::array<float, 3>, 3>> faceTriangles(const Bsp &bsp, int32_t f) {
  const auto [vertexes, vertexCount] = bsp.lump<std::array<float, 3>>(kVertexes);
  const auto [edges, edgeCount] = bsp.lump<std::array<uint16_t, 2>>(kEdges);
  const auto [surfEdges, surfEdgeCount] = bsp.lump<int32_t>(kSurfEdges);
  const auto [faces, faceCount] = bsp.lump<Face>(kFaces);
  const auto [dispInfos, dispInfoCount] = bsp.lump<DispInfo>(kDispInfo);
  const auto [dispVerts, dispVertCount] = bsp.lump<DispVert>(kDispVerts);
  std::vector<std::array<std::array<float, 3>, 3>> out;
  if (f < 0 || size_t(f) >= faceCount)
    return out;
  const Face &face = faces[f];
  std::vector<std::array<float, 3>> corners;
  for (int e = 0; e < face.numEdges; ++e) {
    const size_t se = size_t(face.firstEdge + e);
    if (se >= surfEdgeCount)
      return out;
    const int32_t edge = surfEdges[se];
    const size_t ei = size_t(edge < 0 ? -edge : edge);
    if (ei >= edgeCount || edges[ei][edge < 0 ? 1 : 0] >= vertexCount)
      return out;
    corners.push_back(vertexes[edges[ei][edge < 0 ? 1 : 0]]);
  }
  if (face.dispInfo < 0) {
    for (size_t k = 1; k + 1 < corners.size(); ++k)
      out.push_back({corners[0], corners[k], corners[k + 1]});
    return out;
  }
  if (!dispInfos || size_t(face.dispInfo) >= dispInfoCount || corners.size() != 4)
    return out;
  const DispInfo &di = dispInfos[face.dispInfo];
  int first = 0;
  float best = 1e30f;
  for (int c = 0; c < 4; ++c) {
    float d2 = 0;
    for (int k = 0; k < 3; ++k)
      d2 += (corners[c][k] - di.start[k]) * (corners[c][k] - di.start[k]);
    if (d2 < best) {
      best = d2;
      first = c;
    }
  }
  const int size = (1 << di.power) + 1;
  if (di.power < 2 || di.power > 4 || di.firstVert < 0 || size_t(di.firstVert + size * size) > dispVertCount)
    return out;
  std::vector<std::array<float, 3>> grid(size_t(size) * size);
  for (int v = 0; v < size; ++v)
    for (int u = 0; u < size; ++u) {
      const float t = float(v) / float(size - 1), s = float(u) / float(size - 1);
      const DispVert &dv = dispVerts[di.firstVert + v * size + u];
      for (int k = 0; k < 3; ++k) {
        const float left = corners[first][k] + (corners[(first + 1) % 4][k] - corners[first][k]) * t;
        const float right = corners[(first + 3) % 4][k] + (corners[(first + 2) % 4][k] - corners[(first + 3) % 4][k]) * t;
        grid[size_t(v) * size + u][k] = left + (right - left) * s + dv.vector[k] * dv.dist;
      }
    }
  for (int v = 0; v + 1 < size; ++v)
    for (int u = 0; u + 1 < size; ++u) {
      const auto &a = grid[size_t(v) * size + u], &b = grid[size_t(v) * size + u + 1],
                 &c = grid[size_t(v + 1) * size + u], &d = grid[size_t(v + 1) * size + u + 1];
      // The cell's diagonal as build() has it (alternating, as the engine's
      // displacements do): by the other, an overlay's pieces lay on triangles
      // the surface does not have, above it across half of a cell that is
      // not flat and under it across the other.
      if ((v * size + u) % 2) {
        out.push_back({a, c, b});
        out.push_back({b, c, d});
      } else {
        out.push_back({a, c, d});
        out.push_back({a, d, b});
      }
    }
  return out;
}

// Overlay materials (usually translucent decals), by name.
int overlayMaterial(const std::string &name, bool &modulate) {
  const std::string key = lower(name);
  if (auto it = g_world.overlayMaterialIndex.find(key); it != g_world.overlayMaterialIndex.end()) {
    modulate = it->second < 0 ? false : g_world.materials[it->second].modulate;
    return it->second;
  }
  int &slot = g_world.overlayMaterialIndex[key];
  slot = -1;
  Material m;
  m.name = name;
  KeyValues kv;
  if (!loadMaterial(m.name, kv) || !kv.values.count("$basetexture"))
    return slot;
  m.modulate = kv.shader == "decalmodulate";
  m.additive = !m.modulate && std::atoi(kv.values["$additive"].c_str()) != 0;
  m.noCull = std::atoi(kv.values["$nocull"].c_str()) != 0;
  m.pointSample = (std::atoi(kv.values["$pointsample"].c_str()) != 0 ||
                   std::atoi(kv.values["$point"].c_str()) != 0) ||
                  texturePointSample(kv.values["$basetexture"]);
  m.baseTexture = lower(kv.values["$basetexture"]);
  m.candidates = textureHashes(m.baseTexture);
  m.categories |= textureCategories(m.baseTexture, m.candidates);
  if (m.categories & (REMIXAPI_INSTANCE_CATEGORY_BIT_IGNORE | REMIXAPI_INSTANCE_CATEGORY_BIT_HIDDEN))
    return slot;
  modulate = m.modulate;
  slot = int(g_world.materials.size());
  g_world.materials.push_back(std::move(m));
  return slot;
}

// info_overlay: the overlay's quad (in its plane's U/V basis) clipped against
// each listed face's triangles seen along the overlay normal, then placed on
// the triangle by its barycentric coordinates and lifted off it like the
// proxy's other decals.
template <typename InSky> void loadOverlays(const Bsp &bsp, const InSky &inSky) {
  const auto [overlays, count] = bsp.lump<Overlay>(kOverlays);
  const auto [texInfos, texInfoCount] = bsp.lump<TexInfo>(kTexInfo);
  const auto [texDatas, texDataCount] = bsp.lump<TexData>(kTexData);
  const auto [stringTable, stringTableCount] = bsp.lump<int32_t>(kTexDataStringTable);
  const auto [strings, stringsLength] = bsp.lump<char>(kTexDataStringData);
  if (!overlays || bsp.lumpVersion(kOverlays) != 0)
    return;
  constexpr float kOffset = 0.1f, kCell = 2048;
  struct Point {
    float p[2], uv[2];
  };
  for (size_t o = 0; o < count; ++o) {
    const Overlay &ov = overlays[o];
    if (ov.texInfo < 0 || size_t(ov.texInfo) >= texInfoCount)
      continue;
    const int32_t td = texInfos[ov.texInfo].texData;
    if (td < 0 || size_t(td) >= texDataCount)
      continue;
    const int32_t nameId = texDatas[td].nameId;
    if (nameId < 0 || size_t(nameId) >= stringTableCount || size_t(stringTable[nameId]) >= stringsLength)
      continue;
    const char *name = strings + stringTable[nameId];
    bool modulate = false;
    const int material = overlayMaterial(std::string(name, strnlen(name, stringsLength - stringTable[nameId])), modulate);
    if (material < 0)
      continue;
    // Basis: N, U (packed into the corners' z), V = N x U.
    float n[3], u[3], v[3];
    std::memcpy(n, ov.normal, 12);
    for (int k = 0; k < 3; ++k)
      u[k] = ov.uvPoints[k][2];
    v[0] = n[1] * u[2] - n[2] * u[1];
    v[1] = n[2] * u[0] - n[0] * u[2];
    v[2] = n[0] * u[1] - n[1] * u[0];
    const float quadUv[4][2] = {{ov.u[0], ov.v[0]}, {ov.u[0], ov.v[1]}, {ov.u[1], ov.v[1]}, {ov.u[1], ov.v[0]}};
    std::vector<Point> quad(4);
    for (int c = 0; c < 4; ++c)
      quad[c] = {{ov.uvPoints[c][0], ov.uvPoints[c][1]}, {quadUv[c][0], quadUv[c][1]}};
    // 3D skybox overlays stay with the engine, like its faces.
    if (inSky(ov.origin))
      continue;
    const bool sky = false, noCull = g_world.materials[material].noCull, additive = g_world.materials[material].additive;
    std::array<int32_t, 5> key = {int32_t(std::floor(ov.origin[0] / kCell)), int32_t(std::floor(ov.origin[1] / kCell)),
                                  int32_t(std::floor(ov.origin[2] / kCell)), int32_t(modulate) | (additive ? 2 : 0),
                                  int32_t(sky) | (noCull ? 4 : 0)};
    auto &group = g_world.overlayGroups[key];
    group.modulate = modulate;
    group.additive = additive;
    group.sky = sky;
    group.noCull = noCull;
    group.id = XXH3_64bits_withSeed(key.data(), sizeof(key), 0x6f766c79ull) | 1;
    Geometry &g = group.surfaces[uint32_t(material)];
    const uint32_t faceCount = ov.faceCountAndRenderOrder & 0x3fff;
    for (uint32_t fi = 0; fi < faceCount && fi < 64; ++fi) {
      for (const auto &tri : faceTriangles(bsp, ov.faces[fi])) {
        float t2[3][2];
        for (int k = 0; k < 3; ++k) {
          const float rel[3] = {tri[k][0] - ov.origin[0], tri[k][1] - ov.origin[1], tri[k][2] - ov.origin[2]};
          t2[k][0] = dot(rel, u);
          t2[k][1] = dot(rel, v);
        }
        const float area = (t2[1][0] - t2[0][0]) * (t2[2][1] - t2[0][1]) - (t2[2][0] - t2[0][0]) * (t2[1][1] - t2[0][1]);
        if (std::fabs(area) < 1e-4f)
          continue; // edge-on to the overlay
        // Clip the quad against the triangle's edges (Sutherland-Hodgman).
        std::vector<Point> poly = quad;
        for (int e = 0; e < 3 && poly.size() >= 3; ++e) {
          const float *a = t2[e], *b = t2[(e + 1) % 3];
          auto side = [&](const Point &p) {
            return ((b[0] - a[0]) * (p.p[1] - a[1]) - (b[1] - a[1]) * (p.p[0] - a[0])) * (area > 0 ? 1.0f : -1.0f);
          };
          std::vector<Point> next;
          for (size_t i = 0; i < poly.size(); ++i) {
            const Point &p = poly[i], &q = poly[(i + 1) % poly.size()];
            const float sp = side(p), sq = side(q);
            if (sp >= 0)
              next.push_back(p);
            if ((sp >= 0) != (sq >= 0)) {
              const float t = sp / (sp - sq);
              next.push_back({{p.p[0] + (q.p[0] - p.p[0]) * t, p.p[1] + (q.p[1] - p.p[1]) * t},
                              {p.uv[0] + (q.uv[0] - p.uv[0]) * t, p.uv[1] + (q.uv[1] - p.uv[1]) * t}});
            }
          }
          poly = std::move(next);
        }
        if (poly.size() < 3)
          continue;
        const float e1[3] = {tri[1][0] - tri[0][0], tri[1][1] - tri[0][1], tri[1][2] - tri[0][2]};
        const float e2[3] = {tri[2][0] - tri[0][0], tri[2][1] - tri[0][1], tri[2][2] - tri[0][2]};
        float tn[3] = {e1[1] * e2[2] - e1[2] * e2[1], e1[2] * e2[0] - e1[0] * e2[2], e1[0] * e2[1] - e1[1] * e2[0]};
        const float len = std::sqrt(dot(tn, tn));
        if (len < 1e-8f)
          continue;
        // The face's triangles wind clockwise seen from its front (faceTriangles
        // keeps the map's order): -tn is the face's front. The overlay lies on
        // the side its own normal names, as before; it is wound so that this
        // side is its front, like the face under it.
        const bool behind = dot(tn, n) > 0;
        g_world.cull.overlayBehind += behind;
        for (float &x : tn)
          x /= dot(tn, n) < 0 ? -len : len;
        float polyArea = 0;
        for (size_t i = 0; i < poly.size(); ++i) {
          const Point &p = poly[i], &q = poly[(i + 1) % poly.size()];
          polyArea += p.p[0] * q.p[1] - q.p[0] * p.p[1];
        }
        // Wound like the triangle it is mapped onto (clockwise seen from the
        // face's front) unless the overlay faces the other way.
        const bool sameAsFace = (polyArea > 0) == (area > 0);
        const bool rewind = sameAsFace == behind;
        ++(rewind ? g_world.cull.overlayRewound : g_world.cull.overlayKept);
        const uint32_t base = uint32_t(g.vertices.size());
        for (const Point &p : poly) {
          // Barycentric coordinates in the overlay plane.
          const float w1 = ((p.p[0] - t2[0][0]) * (t2[2][1] - t2[0][1]) - (t2[2][0] - t2[0][0]) * (p.p[1] - t2[0][1])) / area;
          const float w2 = ((t2[1][0] - t2[0][0]) * (p.p[1] - t2[0][1]) - (p.p[0] - t2[0][0]) * (t2[1][1] - t2[0][1])) / area;
          remixapi_HardcodedVertex vtx = {};
          for (int k = 0; k < 3; ++k)
            vtx.position[k] = tri[0][k] + e1[k] * w1 + e2[k] * w2 + tn[k] * kOffset;
          std::memcpy(vtx.normal, tn, 12);
          vtx.texcoord[0] = p.uv[0];
          vtx.texcoord[1] = p.uv[1];
          vtx.color = 0xffffffff;
          g.vertices.push_back(vtx);
        }
        for (uint32_t k = 1; k + 1 < poly.size(); ++k) {
          if (rewind)
            g.indices.insert(g.indices.end(), {base, base + k + 1, base + k});
          else
            g.indices.insert(g.indices.end(), {base, base + k, base + k + 1});
        }
        g_world.overlayTriangles += uint32_t(poly.size() - 2);
      }
    }
    ++g_world.overlays;
  }
  for (auto it = g_world.overlayGroups.begin(); it != g_world.overlayGroups.end();) {
    for (auto s = it->second.surfaces.begin(); s != it->second.surfaces.end();)
      s = s->second.indices.empty() ? it->second.surfaces.erase(s) : std::next(s);
    it = it->second.surfaces.empty() ? g_world.overlayGroups.erase(it) : std::next(it);
  }
}

// dworldlight_t, lump version 0 (88 bytes; HL2/GMod maps) and version 1
// (L4D2: shadow_cast_offset, 100 bytes).
struct WorldLightV0 {
  float origin[3], intensity[3], normal[3];
  int32_t cluster, type, style;
  float stopdot, stopdot2, exponent, radius, constantAttn, linearAttn, quadraticAttn;
  int32_t flags, texinfo, owner;
};
static_assert(sizeof(WorldLightV0) == 88);
struct WorldLight {
  float origin[3], intensity[3], normal[3], shadowCastOffset[3];
  int32_t cluster, type, style;
  float stopdot, stopdot2, exponent, radius, constantAttn, linearAttn, quadraticAttn;
  int32_t flags, texinfo, owner;
};
static_assert(sizeof(WorldLight) == 100);
enum { kEmitSurface = 0, kEmitPoint = 1, kEmitSpot = 2, kEmitSky = 3 };

// Half-Life 2 RTX's mod replaces the map's lights by the key NVIDIA's runtime
// gives the D3D9 light its engine sets for a point or spot worldlight
// (WorldLightToMaterialLight: Theta and Phi twice the arc cosines of stopdot
// and stopdot2, Falloff the exponent; dxvk-remix LightData::createFromPointSpot,
// its "stable" sphere-light hash: position, a radius of 4, and for a spot its
// shaping). The recompiled maps keep only dim stand-ins for what the mod's
// lights (light_<key> in its *_lights.usda) make of them.
uint64_t hl2rtxLightKey(const WorldLight &w) {
  const auto cosine = [](float angle) { return float(std::cos(double(angle))); };
  uint64_t shaping = 0;
  if (w.type == kEmitSpot) {
    const float theta = float(2 * std::acos(double(w.stopdot))), phi = float(2 * std::acos(double(w.stopdot2)));
    const float cone = phi / 2.0f, cosCone = cosine(cone), softness = cosine(theta / 2.0f) - cosine(cone);
    shaping = XXH64(w.normal, sizeof(w.normal), shaping);
    shaping = XXH64(&cosCone, sizeof(cosCone), shaping);
    shaping = XXH64(&softness, sizeof(softness), shaping);
    shaping = XXH64(&w.exponent, sizeof(w.exponent), shaping);
  }
  const float radius = 4.0f;
  uint64_t key = 0; // RtLightType::Sphere
  key = XXH64(w.origin, sizeof(w.origin), key);
  key = XXH64(&radius, sizeof(radius), key);
  key = XXH64(&key, sizeof(key), shaping);
  return key ? key : 1;
}

// The map's static lights (HDR worldlights; LDR when the map has no HDR
// lighting). Lights with a light style (switchable, flickering) keep it: the
// renderer scales them by the engine's lightstyle value each frame (without
// engine_lights they stay with the engine's per-model light state, as lights
// in the 3D skybox do).
// OPENREMIX_PROXY_BSP_LIGHTS=0 leaves all lights to the engine.
template <typename InSky> void loadLights(const Bsp &bsp, const InSky &inSky) {
  static const bool enabled = [] {
    char v[8] = {};
    return !(GetEnvironmentVariableA("OPENREMIX_PROXY_BSP_LIGHTS", v, sizeof(v)) && v[0] == '0');
  }();
  if (!enabled)
    return;
  static const bool useLightCutoffs = [] {
    char value[8] = {};
    return GetEnvironmentVariableA("OPENREMIX_PROXY_BSP_LIGHT_CUTOFFS", value, sizeof(value)) == 1 &&
           value[0] == '1';
  }();
  int index = kWorldLightsHdr;
  if (!bsp.lump<uint8_t>(index).second)
    index = kWorldLights;
  std::vector<WorldLight> lights;
  if (bsp.lumpVersion(index) == 1) {
    const auto [v1, n] = bsp.lump<WorldLight>(index);
    if (v1)
      lights.assign(v1, v1 + n);
  } else if (bsp.lumpVersion(index) == 0) {
    const auto [v0, n] = bsp.lump<WorldLightV0>(index);
    for (size_t i = 0; v0 && i < n; ++i) {
      WorldLight w = {};
      std::memcpy(w.origin, v0[i].origin, 36);
      std::memcpy(&w.cluster, &v0[i].cluster, sizeof(WorldLightV0) - 36);
      lights.push_back(w);
    }
  }
  const size_t count = lights.size();
  for (size_t i = 0; i < count; ++i) {
    const WorldLight &w = lights[i];
    if (w.type != kEmitSurface && w.type != kEmitPoint && w.type != kEmitSpot && w.type != kEmitSky) {
      ++g_world.otherLights; // Quake and sky ambient lights
      continue;
    }
    g_world.surfaceLights += w.type == kEmitSurface;
    // The sun keeps its light (GMod's light_environment often has a style,
    // e.g. 33 on gm_construct, for day/night control).
    const bool styled = w.style != 0 && w.type != kEmitSky;
    if (styled && !g_world.options.lightStylesAvailable) {
      ++g_world.styledLights;
      continue;
    }
    if (w.type != kEmitSky && inSky(w.origin)) {
      ++g_world.skyboxLights;
      continue;
    }
    // As the engine passes it to models (WorldLightToMaterialLight).
    Light l;
    // Retain texture-light sidedness instead of the isotropic point-light
    // approximation that Source passes to model lighting.
    l.type = w.type == kEmitSurface ? lighting::kSurface : w.type == kEmitPoint ? 1 : w.type == kEmitSpot ? 3 : 2;
    std::memcpy(l.color, w.intensity, 12);
    std::memcpy(l.position, w.origin, 12);
    std::memcpy(l.sourcePosition, w.origin, 12);
    std::memcpy(l.direction, w.normal, 12);
    l.attenuation[0] = w.constantAttn;
    l.attenuation[1] = w.linearAttn;
    l.attenuation[2] = w.quadraticAttn;
    if (w.type == kEmitSurface)
      l.attenuation[0] = l.attenuation[1] = 0, l.attenuation[2] = 1;
    l.thetaDot = w.stopdot;
    l.phiDot = w.stopdot2;
    if (useLightCutoffs && (w.type == kEmitPoint || w.type == kEmitSpot) &&
        std::isfinite(w.radius) && w.radius > 0)
      l.forwardCutoff = w.radius;
    // By index and contents: the index alone named the same light on every
    // map, so after a map change the renderer found the previous map's light
    // cached under that name and went on drawing it in place of the new one.
    l.hash = XXH3_64bits_withSeed(&w, sizeof(w), 0x6c696768745f6273ull ^ (uint64_t(i) * 0x9e3779b97f4a7c15ull)) | 1;
    if (hl2rtxHashes() && (w.type == kEmitPoint || w.type == kEmitSpot)) {
      l.hash = hl2rtxLightKey(w);
      ++g_world.hl2rtxLightKeys;
    }
    if (styled) {
      l.style = w.style;
      ++g_world.styleDrivenLights;
    }
    g_world.lights.push_back(l);
  }
}

// Lights a mapper sealed inside a static prop: a lamp's light_spot inside its
// housing (d2_prison_03's combine_light002a). Source never traced them (model
// lighting and VRAD's prop shadows let them out), but every path-traced
// shadow ray ends on the housing, so the light lit nothing. A light with the
// prop's opaque triangles all around it moves just past them: a spot along
// its direction, a point out through the housing's thinnest side, provided
// that lands in the playable map. OPENREMIX_PROXY_UNSEAL_LIGHTS=0 keeps them.
namespace {
// Two-sided ray/triangle distance (Moller-Trumbore), or -1.
float rayTriangle(const float o[3], const float d[3], const float *a, const float *b, const float *c) {
  const float e1[3] = {b[0] - a[0], b[1] - a[1], b[2] - a[2]}, e2[3] = {c[0] - a[0], c[1] - a[1], c[2] - a[2]};
  const float p[3] = {d[1] * e2[2] - d[2] * e2[1], d[2] * e2[0] - d[0] * e2[2], d[0] * e2[1] - d[1] * e2[0]};
  const float det = dot(e1, p);
  if (std::fabs(det) < 1e-9f)
    return -1;
  const float inv = 1 / det, s[3] = {o[0] - a[0], o[1] - a[1], o[2] - a[2]};
  const float u = dot(s, p) * inv;
  if (u < 0 || u > 1)
    return -1;
  const float q[3] = {s[1] * e1[2] - s[2] * e1[1], s[2] * e1[0] - s[0] * e1[2], s[0] * e1[1] - s[1] * e1[0]};
  const float v = dot(d, q) * inv;
  if (v < 0 || u + v > 1)
    return -1;
  const float t = dot(e2, q) * inv;
  return t > 1e-4f ? t : -1;
}

// The farthest hit of a model-space ray on the model's opaque parts, or -1.
float lastHit(const PropModel &model, const float o[3], const float d[3]) {
  float last = -1;
  for (const auto &part : model.parts)
    for (size_t i = 0; i + 2 < part.indices.size(); i += 3) {
      const float *a = &part.positions[3 * size_t(part.indices[i])];
      const float *b = &part.positions[3 * size_t(part.indices[i + 1])];
      const float *c = &part.positions[3 * size_t(part.indices[i + 2])];
      last = std::max(last, rayTriangle(o, d, a, b, c));
    }
  return last;
}
} // namespace

std::vector<Leaf> leafsOf(const Bsp &bsp);

void unsealLights(const Bsp &bsp) {
  static const bool enabled = [] {
    char v[8] = {};
    return !(GetEnvironmentVariableA("OPENREMIX_PROXY_UNSEAL_LIGHTS", v, sizeof(v)) && v[0] == '0');
  }();
  if (!enabled || g_world.lights.empty() || g_world.props.empty())
    return;
  const std::vector<Leaf> leafs = leafsOf(bsp);
  auto playable = [&](const float p[3]) {
    const int leaf = leafAt(bsp, p);
    return leaf > 0 && size_t(leaf) < leafs.size() && !(leafs[size_t(leaf)].contents & 1) &&
           leafs[size_t(leaf)].cluster >= 0;
  };
  // Model-space bounds of each model's opaque parts.
  std::map<const PropModel *, std::array<float, 6>> bounds;
  for (const auto &prop : g_world.props) {
    if (!prop.model || prop.skyTraced || bounds.count(prop.model))
      continue;
    std::array<float, 6> box = {FLT_MAX, FLT_MAX, FLT_MAX, -FLT_MAX, -FLT_MAX, -FLT_MAX};
    for (const auto &part : prop.model->parts)
      for (size_t i = 0; i + 2 < part.positions.size(); i += 3)
        for (int k = 0; k < 3; ++k) {
          box[k] = std::min(box[k], part.positions[i + k]);
          box[3 + k] = std::max(box[3 + k], part.positions[i + k]);
        }
    bounds[prop.model] = box;
  }
  // Directions spread evenly over the sphere (a Fibonacci spiral).
  constexpr int kRays = 64;
  float rays[kRays][3];
  for (int i = 0; i < kRays; ++i) {
    const float z = 1 - (2 * i + 1) / float(kRays), r = std::sqrt(std::max(0.f, 1 - z * z));
    const float phi = 2.39996323f * float(i);
    rays[i][0] = r * std::cos(phi), rays[i][1] = r * std::sin(phi), rays[i][2] = z;
  }
  for (auto &light : g_world.lights) {
    if (light.type != 1 && light.type != 3) // points and spots
      continue;
    for (const auto &prop : g_world.props) {
      if (!prop.model || prop.skyTraced)
        continue;
      const auto &t = prop.transform;
      // Static props are rotations: model space is the transpose.
      const float rel[3] = {light.position[0] - t[0][3], light.position[1] - t[1][3], light.position[2] - t[2][3]};
      float o[3];
      for (int k = 0; k < 3; ++k)
        o[k] = t[0][k] * rel[0] + t[1][k] * rel[1] + t[2][k] * rel[2];
      const auto &box = bounds[prop.model];
      if (o[0] < box[0] || o[1] < box[1] || o[2] < box[2] || o[0] > box[3] || o[1] > box[4] || o[2] > box[5])
        continue;
      // Sealed: (nearly) every direction ends on the prop.
      float out[kRays];
      int open = 0;
      for (int i = 0; i < kRays; ++i)
        open += (out[i] = lastHit(*prop.model, o, rays[i])) < 0;
      if (open > kRays / 32)
        continue;
      // Out along the spot's direction, else through the thinnest side, a
      // unit past the prop's last surface, into the playable map.
      float candidates[kRays][3], lengths[kRays];
      int order[kRays], count = 0;
      if (light.type == 3) {
        float d[3];
        for (int k = 0; k < 3; ++k)
          d[k] = t[0][k] * light.direction[0] + t[1][k] * light.direction[1] + t[2][k] * light.direction[2];
        std::memcpy(candidates[count], d, 12);
        lengths[count++] = std::max(lastHit(*prop.model, o, d), 0.f);
      } else {
        for (int i = 0; i < kRays; ++i)
          if (out[i] >= 0) {
            std::memcpy(candidates[count], rays[i], 12);
            lengths[count++] = out[i];
          }
      }
      for (int i = 0; i < count; ++i)
        order[i] = i;
      std::sort(order, order + count, [&](int a, int b) { return lengths[a] < lengths[b]; });
      bool moved = false;
      for (int n = 0; n < count && !moved; ++n) {
        const float *d = candidates[order[n]];
        const float step = lengths[order[n]] + 1;
        float p[3];
        for (int k = 0; k < 3; ++k)
          p[k] = light.position[k] + step * (t[k][0] * d[0] + t[k][1] * d[1] + t[k][2] * d[2]);
        if (!playable(p))
          continue;
        std::memcpy(light.position, p, 12);
        moved = true;
      }
      ++(moved ? g_world.unsealedLights : g_world.sealedLights);
      if (g_world.unsealExamples.size() < 600) {
        char line[160];
        std::snprintf(line, sizeof(line), "%s %s at %.0f %.0f %.0f by %.1f; ", light.type == 3 ? "spot" : "point",
                      moved ? "moved" : "kept (no playable way out)", light.sourcePosition[0],
                      light.sourcePosition[1], light.sourcePosition[2],
                      std::sqrt((light.position[0] - light.sourcePosition[0]) * (light.position[0] - light.sourcePosition[0]) +
                                (light.position[1] - light.sourcePosition[1]) * (light.position[1] - light.sourcePosition[1]) +
                                (light.position[2] - light.sourcePosition[2]) * (light.position[2] - light.sourcePosition[2])));
        g_world.unsealExamples += line;
      }
      break;
    }
  }
}

// Leafs as lump version 1 records: version 0 (HL2-era v19 maps) adds a
// 24-byte ambient cube per leaf after the same first 30 bytes.
std::vector<Leaf> leafsOf(const Bsp &bsp) {
  std::vector<Leaf> out;
  const int32_t version = bsp.lumpVersion(kLeafs);
  const size_t stride = version == 0 ? 56 : version == 1 ? sizeof(Leaf) : 0;
  const auto [bytes, size] = bsp.lump<uint8_t>(kLeafs);
  if (!stride || !bytes || size % stride)
    return out;
  out.resize(size / stride);
  for (size_t i = 0; i < out.size(); ++i)
    std::memcpy(&out[i], bytes + i * stride, std::min<size_t>(30, sizeof(Leaf)));
  return out;
}

// The last load's steps and what each took (loadTimings).
std::string g_loadTimings;
LARGE_INTEGER g_loadLap{};
void loadLap(const char *step) {
  LARGE_INTEGER now, frequency;
  QueryPerformanceCounter(&now);
  QueryPerformanceFrequency(&frequency);
  if (step) {
    char text[96];
    std::snprintf(text, sizeof(text), "%s%s %.0f", g_loadTimings.empty() ? "" : ", ", step,
                  double(now.QuadPart - g_loadLap.QuadPart) * 1000 / double(frequency.QuadPart));
    g_loadTimings += text;
  } else {
    g_loadTimings.clear();
  }
  g_loadLap = now;
}

bool build(const Bsp &bsp) {
  const auto [planes, planeCount] = bsp.lump<Plane>(kPlanes);
  const auto [vertexes, vertexCount] = bsp.lump<std::array<float, 3>>(kVertexes);
  const auto [edges, edgeCount] = bsp.lump<std::array<uint16_t, 2>>(kEdges);
  const auto [surfEdges, surfEdgeCount] = bsp.lump<int32_t>(kSurfEdges);
  const auto [texInfos, texInfoCount] = bsp.lump<TexInfo>(kTexInfo);
  const auto [texDatas, texDataCount] = bsp.lump<TexData>(kTexData);
  const auto [stringTable, stringTableCount] = bsp.lump<int32_t>(kTexDataStringTable);
  const auto [strings, stringsLength] = bsp.lump<char>(kTexDataStringData);
  const auto [faces, faceCount] = bsp.lump<Face>(kFaces);
  const auto [models, modelCount] = bsp.lump<Model>(kModels);
  const std::vector<Leaf> leafStore = leafsOf(bsp);
  const Leaf *leafs = leafStore.empty() ? nullptr : leafStore.data();
  const size_t leafCount = leafStore.size();
  const auto [dispInfos, dispInfoCount] = bsp.lump<DispInfo>(kDispInfo);
  const auto [dispVerts, dispVertCount] = bsp.lump<DispVert>(kDispVerts);
  if (!planes || !vertexes || !edges || !surfEdges || !texInfos || !texDatas || !stringTable || !strings || !faces ||
      !models || !modelCount || bsp.lumpVersion(kFaces) > 1 || !leafs)
    return false;
  // Brush faces' vertex normals as VRAD wrote them (Hammer's smoothing
  // groups; flat faces get their plane's): per face in lump order, one index
  // into the normals per corner in edge order, as the engine reads them.
  // Without them a smoothed pipe drew as flat facets (Portal's chamber
  // pipes). normalStart[f]: face f's first index; none when the lumps do not
  // cover every face.
  const auto [vertNormals, vertNormalCount] = bsp.lump<std::array<float, 3>>(kVertNormals);
  const auto [vertNormalIndices, vertNormalIndexCount] = bsp.lump<uint16_t>(kVertNormalIndices);
  std::vector<size_t> normalStart;
  if (vertNormals && vertNormalIndices) {
    normalStart.resize(faceCount);
    size_t at = 0;
    for (size_t f = 0; f < faceCount; ++f) {
      normalStart[f] = at;
      at += size_t(std::max<int>(faces[f].numEdges, 0));
    }
    if (at > vertNormalIndexCount)
      normalStart.clear();
  }

  // The 3D skybox is a sealed room: its own BSP area (Leaf::areaFlags low 9
  // bits). Faces referenced by leaves of the sky camera's area, and points
  // inside them, belong to it. (The PVS of the camera's cluster is not
  // enough: skybox geometry spans clusters that cluster does not list.)
  parseMapCameras(bsp);
  int skyArea = -1;
  if (g_world.skyCamera && leafs) {
    const int leaf = leafAt(bsp, g_world.skyOrigin);
    if (leaf >= 0 && size_t(leaf) < leafCount)
      skyArea = leafs[leaf].areaFlags & 0x1ff;
  }
  g_world.skyArea = skyArea;
  g_world.skyTraced = skyArea >= 0 && skyTraceEnabled() && g_world.skyScale > 0;
  {
    char v[8] = {};
    g_world.backdrop =
        !(GetEnvironmentVariableA("OPENREMIX_PROXY_SKY_BACKDROP", v, sizeof(v)) && v[0] == '0') &&
        sceneFunction<PFN_remixapi_InstanceBackdropSupportedEXT>("remixapi_InstanceBackdropSupportedEXT") != nullptr;
  }
  {
    // Bake bounds are needed on every map, including maps without a 3D skybox
    // and runs with sky tracing disabled. Keep the separate sky area excluded.
    bool any = false;
    for (size_t l = 1; l < leafCount; ++l) {
      const Leaf &leaf = leafs[l];
      if ((leaf.contents & 1) || leaf.cluster < 0 || (leaf.areaFlags & 0x1ff) == skyArea)
        continue;
      for (int k = 0; k < 3; ++k) {
        g_world.playableMins[k] = any ? std::min(g_world.playableMins[k], float(leaf.mins[k])) : float(leaf.mins[k]);
        g_world.playableMaxs[k] = any ? std::max(g_world.playableMaxs[k], float(leaf.maxs[k])) : float(leaf.maxs[k]);
      }
      any = true;
    }
    g_world.skyTraced &= any;
    g_world.backdrop &= g_world.skyTraced;
  }
  {
    const auto [nodes, nodeCount] = bsp.lump<Node>(kNodes);
    if (nodes)
      g_world.nodes.assign(nodes, nodes + nodeCount);
    g_world.planes.assign(planes, planes + planeCount);
    for (size_t l = 0; leafs && l < leafCount; ++l) {
      g_world.leafAreas.push_back(int16_t(leafs[l].areaFlags & 0x1ff));
      g_world.leafPlayable.push_back(l > 0 && !(leafs[l].contents & 1) && leafs[l].cluster >= 0 &&
                                     (leafs[l].areaFlags & 0x1ff) != skyArea);
    }
  }
  std::vector<uint8_t> skyFace(faceCount, 0);
  if (skyArea >= 0) {
    const auto [leafFaces, leafFaceCount] = bsp.lump<uint16_t>(kLeafFaces);
    for (size_t l = 0; leafFaces && l < leafCount; ++l) {
      if ((leafs[l].areaFlags & 0x1ff) != skyArea)
        continue;
      for (uint32_t k = 0; k < leafs[l].numLeafFaces; ++k) {
        const size_t at = size_t(leafs[l].firstLeafFace) + k;
        if (at < leafFaceCount && leafFaces[at] < faceCount)
          skyFace[leafFaces[at]] = 1;
      }
    }
  }
  auto inSky = [&](const float p[3]) {
    if (skyArea < 0)
      return false;
    const int leaf = leafAt(bsp, p);
    return leaf >= 0 && size_t(leaf) < leafCount && (leafs[leaf].areaFlags & 0x1ff) == skyArea;
  };

  // Materials by texdata.
  std::vector<int> materialOf(texDataCount, -2); // -2 unvisited
  auto material = [&](int texData) -> int {
    if (texData < 0 || size_t(texData) >= texDataCount)
      return -1;
    int &slot = materialOf[texData];
    if (slot != -2)
      return slot;
    slot = -1;
    const int32_t nameId = texDatas[texData].nameId;
    if (nameId < 0 || size_t(nameId) >= stringTableCount || size_t(stringTable[nameId]) >= stringsLength)
      return slot;
    const char *name = strings + stringTable[nameId];
    return slot = materialByName(std::string(name, strnlen(name, stringsLength - stringTable[nameId])), true);
  };

  // Leaves under water: the water material each one is in, for a camera
  // inside it (waterAt).
  {
    const auto [waterData, waterDataCount] = bsp.lump<LeafWater>(kLeafWaterData);
    const auto [infos, infoCount] = bsp.lump<TexInfo>(kTexInfo);
    g_world.leafWater.assign(leafCount, -1);
    for (size_t l = 0; leafs && waterData && infos && l < leafCount; ++l) {
      const int16_t w = leafs[l].waterData;
      if (!(leafs[l].contents & 0x20) || w < 0 || size_t(w) >= waterDataCount) // CONTENTS_WATER
        continue;
      const int16_t surface = waterData[w].surfaceTexInfo;
      if (surface < 0 || size_t(surface) >= infoCount)
        continue;
      const int m = material(infos[surface].texData);
      if (m >= 0 && g_world.materials[size_t(m)].waterBody)
        g_world.leafWater[l] = m;
    }
  }

  constexpr float kCell = 2048;
  // skybox: a face of the 3D skybox baked into world space. Such faces and
  // $nocull materials get groups of their own (the camera's culling is per
  // instance); the other groups keep the keys, and so the ids, they had.
  // role: a group of its own for a backdrop role (Group::backdrop).
  // behindOf: a 3D skybox geometry's counterpart for its pieces inside the
  // map's space (role 2), where the backdrop is on.
  std::unordered_map<const Geometry *, Geometry *> behindOf;
  // terrain: the face at hand is a displacement, whose groups are the runtime's
  // TERRAIN (waves break on that alone: waterShoreTerrain).
  bool terrain = false;
  std::function<Geometry &(const float *, bool, int, bool, int)> groupFor =
      [&](const float *centroid, bool sky, int materialIndex, bool skybox, int role) -> Geometry & {
    // (The skybox's unlit faces are lit by the path tracer, as its props: PropPart::skyMaterial.)
    if (skybox)
      materialIndex = litMaterial(materialIndex);
    const auto &m = g_world.materials[materialIndex];
    const uint32_t categories = m.categories | (terrain ? uint32_t(REMIXAPI_INSTANCE_CATEGORY_BIT_TERRAIN) : 0u);
    std::array<int32_t, 6> key = {int32_t(std::floor(centroid[0] / kCell)), int32_t(std::floor(centroid[1] / kCell)),
                                  int32_t(std::floor(centroid[2] / kCell)),
                                  int32_t(sky) | (skybox ? 2 : 0) | (m.noCull ? 4 : 0) | role << 3,
                                  m.alphaTest ? m.alphaRef + 1 : 0, int32_t(categories)};
    auto &group = g_world.groups[key];
    if (!group.id) {
      group.sky = sky;
      group.skybox = skybox;
      group.backdrop = uint8_t(role);
      group.noCull = m.noCull;
      group.alphaTest = m.alphaTest;
      group.alphaRef = m.alphaRef;
      group.categories = categories;
      group.id = XXH3_64bits_withSeed(key.data(), sizeof(key), 0x6273707764ull) | 1;
    }
    Geometry &geometry = group.surfaces[uint32_t(materialIndex)];
    if (skybox && !role && g_world.backdrop)
      behindOf[&geometry] = &groupFor(centroid, sky, materialIndex, true, 2);
    return geometry;
  };
  // What a surface's texel coordinates are divided by: the size of its
  // material's $basetexture, as the engine's (GetMappingWidth). The map's own
  // record is what the compiler found, which reads %tooltexture before: all of
  // INFRA's blended terrain names a 128x128 preview for 1024x1024 textures,
  // and was tiled eight times too often. It serves where there is no file (a
  // render target, water without a base texture).
  std::vector<std::array<float, 2>> mappingSizes(texDataCount);
  auto mappingSize = [&](const TexData &td) -> const std::array<float, 2> & {
    auto &size = mappingSizes[size_t(&td - texDatas)];
    if (size[0] > 0)
      return size;
    size = {td.width > 0 ? float(td.width) : 1, td.height > 0 ? float(td.height) : 1};
    KeyValues kv;
    if (td.nameId >= 0 && size_t(td.nameId) < stringTableCount && size_t(stringTable[td.nameId]) < stringsLength) {
      const char *name = strings + stringTable[td.nameId];
      float actual[2];
      if (loadMaterial(std::string(name, strnlen(name, stringsLength - stringTable[td.nameId])), kv) &&
          !kv.values["$basetexture"].empty() && textureSize(kv.values["$basetexture"], actual) &&
          (actual[0] != size[0] || actual[1] != size[1])) {
        size = {actual[0], actual[1]};
        ++g_world.resizedMappings;
      }
    }
    return size;
  };
  auto vertex = [&](const float p[3], const float n[3], const TexInfo &ti, const TexData &td) {
    remixapi_HardcodedVertex v = {};
    std::memcpy(v.position, p, 12);
    std::memcpy(v.normal, n, 12);
    const auto [w, h] = mappingSize(td);
    v.texcoord[0] = (dot(ti.textureVecs[0], p) + ti.textureVecs[0][3]) / w;
    v.texcoord[1] = (dot(ti.textureVecs[1], p) + ti.textureVecs[1][3]) / h;
    v.color = 0xffffffff;
    return v;
  };

  const Model &world = models[0];
  // The map's own visible flat faces (planes and bounds): a traced skybox's
  // copies of the map boundary that lie on them would z-fight with them.
  struct WorldPlane {
    float normal[3], dist, mins[3], maxs[3];
  };
  std::vector<WorldPlane> worldPlanes;
  if (g_world.skyTraced)
    for (int32_t f = world.firstFace; f < world.firstFace + world.numFaces && size_t(f) < faceCount; ++f) {
      const Face &face = faces[f];
      if (face.texInfo < 0 || size_t(face.texInfo) >= texInfoCount || face.numEdges < 3 || face.dispInfo >= 0 ||
          size_t(face.plane) >= planeCount || skyFace[size_t(f)])
        continue;
      if (texInfos[face.texInfo].flags & (kSurfSky2D | kSurfSky | kSurfNoDraw | kSurfHint | kSurfSkip | kSurfTrans))
        continue;
      WorldPlane w;
      std::memcpy(w.normal, planes[face.plane].normal, sizeof(w.normal));
      w.dist = planes[face.plane].dist;
      bool valid = true;
      for (int e = 0; e < face.numEdges && valid; ++e) {
        const size_t se = size_t(face.firstEdge + e);
        const int32_t edge = se < surfEdgeCount ? surfEdges[se] : 0;
        const size_t ei = size_t(edge < 0 ? -edge : edge);
        valid = se < surfEdgeCount && ei < edgeCount && edges[ei][edge < 0 ? 1 : 0] < vertexCount;
        if (!valid)
          break;
        const auto &v = vertexes[edges[ei][edge < 0 ? 1 : 0]];
        for (int k = 0; k < 3; ++k) {
          w.mins[k] = e ? std::min(w.mins[k], v[k]) : v[k];
          w.maxs[k] = e ? std::max(w.maxs[k], v[k]) : v[k];
        }
      }
      if (valid && !inSky(w.mins))
        worldPlanes.push_back(w);
    }
  // Whether a skybox piece lies on (within a sky unit of) a world face's plane, over that face.
  auto onWorldFace = [&](const std::vector<remixapi_HardcodedVertex> &piece) {
    const float *a = piece[0].position, *b = piece[1].position, *c = piece[2].position;
    const float e1[3] = {b[0] - a[0], b[1] - a[1], b[2] - a[2]}, e2[3] = {c[0] - a[0], c[1] - a[1], c[2] - a[2]};
    float n[3] = {e1[1] * e2[2] - e1[2] * e2[1], e1[2] * e2[0] - e1[0] * e2[2], e1[0] * e2[1] - e1[1] * e2[0]};
    const float length = std::sqrt(dot(n, n));
    if (length < 1e-6f)
      return false;
    for (float &x : n)
      x /= length;
    float centroid[3] = {};
    for (const auto &v : piece)
      for (int k = 0; k < 3; ++k)
        centroid[k] += v.position[k] / float(piece.size());
    const float tolerance = g_world.skyScale;
    for (const auto &w : worldPlanes) {
      if (std::fabs(dot(w.normal, n)) < 0.996f || std::fabs(dot(w.normal, centroid) - w.dist) > tolerance)
        continue;
      // Over the face itself: within its bounds along the plane (the
      // tolerance is for the plane's own axis). A piece beside the face, its
      // centre a few units past the face's edge, is not on it: dropped, it
      // left a strip of nothing along the map's edge.
      bool over = true;
      for (int k = 0; k < 3 && over; ++k) {
        const float slack = std::fabs(w.normal[k]) > 0.9f ? tolerance : 0;
        over = centroid[k] >= w.mins[k] - slack && centroid[k] <= w.maxs[k] + slack;
      }
      if (over)
        return true;
    }
    return false;
  };
  // A kept skybox piece lying on a world face it overlaps, or less than
  // kBehind behind it, goes kBehind behind that face's plane (into the solid
  // the face bounds). onWorldFace drops the pieces whose centre lies over a
  // face; a piece mostly elsewhere (gm_construct's skybox ground continuing the
  // north wall down into the ground) still overlaps the face with its rest and
  // z-fought with it. Behind it the face hides it, and beyond the face (behind
  // the sky brushes) it is where it was within a few units.
  constexpr float kBehind = 2;
  auto behindWorldFace = [&](std::vector<remixapi_HardcodedVertex> &piece) {
    const float *a = piece[0].position, *b = piece[1].position, *c = piece[2].position;
    const float e1[3] = {b[0] - a[0], b[1] - a[1], b[2] - a[2]}, e2[3] = {c[0] - a[0], c[1] - a[1], c[2] - a[2]};
    float n[3] = {e1[1] * e2[2] - e1[2] * e2[1], e1[2] * e2[0] - e1[0] * e2[2], e1[0] * e2[1] - e1[1] * e2[0]};
    const float length = std::sqrt(dot(n, n));
    if (length < 1e-6f)
      return false;
    for (float &x : n)
      x /= length;
    float mins[3], maxs[3], centroid[3] = {};
    for (int k = 0; k < 3; ++k) {
      mins[k] = maxs[k] = piece[0].position[k];
      for (const auto &v : piece) {
        mins[k] = std::min(mins[k], v.position[k]);
        maxs[k] = std::max(maxs[k], v.position[k]);
        centroid[k] += v.position[k] / float(piece.size());
      }
    }
    for (const auto &w : worldPlanes) {
      const float d = dot(w.normal, centroid) - w.dist;
      if (std::fabs(dot(w.normal, n)) < 0.996f || d >= 0.5f || d <= -kBehind)
        continue;
      // Overlapping the face, by more than a unit along the plane: a piece
      // that only touches the face's edge (the skybox's ground where the map's
      // ground ends: gm_flatgrass) does not fight with it, and moved it left a
      // step along the map's edge with nothing on its riser, the sky showing
      // through from the skybox's side.
      bool overlap = true;
      for (int k = 0; k < 3 && overlap; ++k)
        overlap = std::fabs(w.normal[k]) > 0.9f ? mins[k] <= w.maxs[k] + 1 && maxs[k] >= w.mins[k] - 1
                                                : mins[k] < w.maxs[k] - 1 && maxs[k] > w.mins[k] + 1;
      if (!overlap)
        continue;
      const float shift = d + kBehind;
      for (auto &v : piece)
        for (int k = 0; k < 3; ++k)
          v.position[k] -= w.normal[k] * shift;
      return true;
    }
    return false;
  };

  loadLap("setup");
  // The world's faces, then those of the func_lod brushes.
  std::vector<int32_t> faceList;
  for (int32_t f = world.firstFace; f < world.firstFace + world.numFaces && size_t(f) < faceCount; ++f)
    faceList.push_back(f);
  const size_t worldFaces = faceList.size();
  const std::vector<int32_t> lodList = lodModels(bsp, modelCount);
  for (int32_t index : lodList) {
    ++g_world.lodEntities;
    const Model &lod = models[index];
    for (int32_t f = lod.firstFace; f < lod.firstFace + lod.numFaces && size_t(f) < faceCount; ++f)
      faceList.push_back(f);
  }
  for (size_t listed = 0; listed < faceList.size(); ++listed) {
    const int32_t f = faceList[listed];
    const bool lodFace = listed >= worldFaces;
    const Face &face = faces[f];
    if (face.texInfo < 0 || size_t(face.texInfo) >= texInfoCount || face.numEdges < 3 ||
        size_t(face.plane) >= planeCount)
      continue;
    const TexInfo &ti = texInfos[face.texInfo];
    // A sky face of the map (a sky brush's, not the 3D skybox room's own): a
    // portal onto the backdrop, where that is on.
    const bool portalFace = g_world.backdrop && !lodFace && face.dispInfo < 0 && (ti.flags & kSurfSky) &&
                            !(ti.flags & (kSurfNoDraw | kSurfHint | kSurfSkip));
    if ((ti.flags & (kSurfSky2D | kSurfSky | kSurfNoDraw | kSurfHint | kSurfSkip)) && !portalFace)
      continue;
    if ((ti.flags & kSurfTrans) && !portalFace) {
      ++g_world.skippedTranslucent;
      continue;
    }
    const int m = material(ti.texData);
    if (m < 0)
      continue;
    const TexData &td = texDatas[ti.texData];
    lightmaps::Mapping lightmapMapping;
    std::memcpy(lightmapMapping.vectors, ti.lightmapVecs, sizeof(ti.lightmapVecs));
    std::copy_n(face.lightmapMins, 2, lightmapMapping.minimum);
    std::copy_n(face.lightmapSize, 2, lightmapMapping.size);
    // The face looks along its plane's normal: dface_t::planenum is the face's
    // own plane and dface_t::side only that plane's parity (vbsp numbers the
    // two planes of a pair 2n and 2n + 1; the node the face lies on holds the
    // even one). On gm_construct, gm_flatgrass and gm_7eleven_v6 the parity
    // equals side for every face, the empty leaf is on the normal's side of
    // every face with one solid side, the brush the face belongs to is behind
    // it, and the face's vertices run clockwise seen from that side.
    float normal[3];
    std::memcpy(normal, planes[face.plane].normal, sizeof(normal));
    std::vector<std::array<float, 3>> corners;
    for (int e = 0; e < face.numEdges; ++e) {
      const size_t se = size_t(face.firstEdge + e);
      if (se >= surfEdgeCount)
        break;
      const int32_t edge = surfEdges[se];
      const size_t ei = size_t(edge < 0 ? -edge : edge);
      if (ei >= edgeCount)
        break;
      const uint16_t vi = edges[ei][edge < 0 ? 1 : 0];
      if (vi >= vertexCount)
        break;
      corners.push_back(vertexes[vi]);
    }
    if (corners.size() != size_t(face.numEdges))
      continue;
    if (lodFace) {
      ++g_world.lodFaces;
      for (const auto &c : corners)
        g_world.lodCorners.insert(cornerKey(c.data()));
    }
    // Which way the polygon winds seen from its front (twice its area along
    // the normal, negative: clockwise). The runtime takes a triangle's front
    // from its winding (clockwise seen from the front): a polygon wound the
    // other way is emitted reversed.
    float winding = 0;
    for (size_t k = 1; k + 1 < corners.size(); ++k) {
      const float *a = corners[0].data(), *b = corners[k].data(), *c = corners[k + 1].data();
      const float e1[3] = {b[0] - a[0], b[1] - a[1], b[2] - a[2]}, e2[3] = {c[0] - a[0], c[1] - a[1], c[2] - a[2]};
      const float n[3] = {e1[1] * e2[2] - e1[2] * e2[1], e1[2] * e2[0] - e1[0] * e2[2], e1[0] * e2[1] - e1[1] * e2[0]};
      winding += dot(n, normal);
    }
    const bool reversed = winding > 0;
    float centroid[3] = {};
    for (auto &c : corners)
      for (int k = 0; k < 3; ++k)
        centroid[k] += c[k] / float(corners.size());
    // Into the leaf in front of the face. A displacement's brush is not solid
    // and its base face may lie buried in another brush (a terrain block
    // sunk into the skybox's floor): the leaf behind it counts as well. (For
    // brush faces it must not: what is behind them is another room.)
    const float probe[3] = {centroid[0] + normal[0], centroid[1] + normal[1], centroid[2] + normal[2]};
    const float behind[3] = {centroid[0] - normal[0], centroid[1] - normal[1], centroid[2] - normal[2]};
    // The 3D skybox: path traced in world space, or left to the engine's
    // sky view (l4d2-rtx keeps its draws).
    const bool skyboxFace = skyFace[size_t(f)] != 0 || inSky(probe) || (face.dispInfo >= 0 && inSky(behind));
    if (portalFace) {
      if (skyboxFace)
        continue;
      Geometry &g = groupFor(centroid, false, m, false, 3);
      const uint32_t base = uint32_t(g.vertices.size());
      for (const auto &corner : corners)
        g.vertices.push_back(vertex(corner.data(), normal, ti, td));
      for (uint32_t k = 1; k + 1 < corners.size(); ++k) {
        if (reversed)
          g.indices.insert(g.indices.end(), {base, base + k + 1, base + k});
        else
          g.indices.insert(g.indices.end(), {base, base + k, base + k + 1});
      }
      ++g_world.skyPortalFaces;
      continue;
    }
    if (skyboxFace) {
      ++g_world.skyFaces;
      if (!g_world.skyTraced)
        continue;
      float moved[3];
      skyToWorld(centroid, moved);
      std::memcpy(centroid, moved, sizeof(moved));
    }
    const bool sky = false;
    // Bakes a skybox face's vertices (from `base`, indices from `firstIndex`)
    // into world space and drops triangles inside the playable map.
    auto toWorld = [&](Geometry &g, size_t base, size_t firstIndex, bool count = true) {
      if (!skyboxFace)
        return;
      for (size_t v = base; v < g.vertices.size(); ++v) {
        float p[3];
        skyToWorld(g.vertices[v].position, p);
        std::memcpy(g.vertices[v].position, p, sizeof(p));
        noteSkyReach(p);
      }
      // Source draws the skybox behind the whole map. Here it shares world
      // space: what reaches into playable space (stand-ins of the map, or
      // skybox walls and ground misaligned with the map's own) is clipped
      // away along the map's BSP planes.
      const std::vector<uint32_t> triangles(g.indices.begin() + firstIndex, g.indices.end());
      g.indices.resize(firstIndex);
      // With the backdrop, the pieces inside the map's space are kept in the
      // geometry's counterpart (behindOf): seen past a sky face only.
      const auto counterpart = behindOf.find(&g);
      Geometry *const behindGeometry = counterpart != behindOf.end() ? counterpart->second : nullptr;
      std::vector<std::vector<remixapi_HardcodedVertex>> pieces, insidePieces;
      for (size_t i = 0; i + 2 < triangles.size(); i += 3) {
        pieces.clear();
        insidePieces.clear();
        SkyClipResult clipped;
        clipOutsidePlayable(bsp, 0,
                            {g.vertices[triangles[i]], g.vertices[triangles[i + 1]], g.vertices[triangles[i + 2]]},
                            pieces, clipped, 0, behindGeometry ? &insidePieces : nullptr);
        for (const auto &piece : insidePieces) {
          if (piece.size() < 3)
            continue;
          const uint32_t first = uint32_t(behindGeometry->vertices.size());
          behindGeometry->vertices.insert(behindGeometry->vertices.end(), piece.begin(), piece.end());
          for (uint32_t k = 1; k + 1 < piece.size(); ++k)
            behindGeometry->indices.insert(behindGeometry->indices.end(), {first, first + k, first + k + 1});
          g_world.skyBehindPieces += count;
        }
        pieces.erase(std::remove_if(pieces.begin(), pieces.end(),
                                    [&](const auto &piece) {
                                      const bool coplanar = onWorldFace(piece);
                                      g_world.skyCoplanarPieces += coplanar && count;
                                      clipped.split |= coplanar;
                                      return coplanar;
                                    }),
                     pieces.end());
        for (auto &piece : pieces) {
          const bool moved = behindWorldFace(piece);
          g_world.skyPiecesBehind += moved && count;
          clipped.split |= moved;
        }
        if (!clipped.split) {
          g.indices.insert(g.indices.end(), triangles.begin() + i, triangles.begin() + i + 3);
          g_world.skyTracedTriangles += count;
          continue;
        }
        if (pieces.empty())
          g_world.skyStandInTriangles += count;
        else
          g_world.skyClippedTriangles += count;
        for (const auto &piece : pieces) {
          const uint32_t first = uint32_t(g.vertices.size());
          g.vertices.insert(g.vertices.end(), piece.begin(), piece.end());
          for (uint32_t k = 1; k + 1 < piece.size(); ++k)
            g.indices.insert(g.indices.end(), {first, first + k, first + k + 1});
        }
      }
    };

    terrain = face.dispInfo >= 0 && !sky && !skyboxFace;
    if (face.dispInfo >= 0 && dispInfos && size_t(face.dispInfo) < dispInfoCount && corners.size() == 4) {
      // Displacement: a (2^power+1)^2 grid over the face, offset per vertex;
      // the corners start at the one nearest the displacement's start.
      const DispInfo &di = dispInfos[face.dispInfo];
      int first = 0;
      float best = 1e30f;
      for (int c = 0; c < 4; ++c) {
        float d2 = 0;
        for (int k = 0; k < 3; ++k)
          d2 += (corners[c][k] - di.start[k]) * (corners[c][k] - di.start[k]);
        if (d2 < best) {
          best = d2;
          first = c;
        }
      }
      std::array<float, 3> p[4];
      for (int c = 0; c < 4; ++c)
        p[c] = corners[(first + c) % 4];
      const int size = (1 << di.power) + 1;
      if (di.power < 2 || di.power > 4 || di.firstVert < 0 || size_t(di.firstVert + size * size) > dispVertCount)
        continue;
      // The grid, then its triangles (indices into it).
      std::vector<remixapi_HardcodedVertex> grid;
      std::vector<float> alpha; // DISP_VERTS alpha, 0..255
      std::vector<std::array<float, 2>> lightmapCoordinates;
      grid.reserve(size_t(size) * size);
      alpha.reserve(size_t(size) * size);
      for (int v = 0; v < size; ++v) {
        const float t = float(v) / float(size - 1);
        float left[3], right[3];
        for (int k = 0; k < 3; ++k) {
          left[k] = p[0][k] + (p[1][k] - p[0][k]) * t;
          right[k] = p[3][k] + (p[2][k] - p[3][k]) * t;
        }
        for (int u = 0; u < size; ++u) {
          const float s = float(u) / float(size - 1);
          const DispVert &dv = dispVerts[di.firstVert + v * size + u];
          float flat[3], pos[3];
          for (int k = 0; k < 3; ++k) {
            flat[k] = left[k] + (right[k] - left[k]) * s;
            pos[k] = flat[k] + dv.vector[k] * dv.dist;
          }
          // Texture coordinates follow the undisplaced surface.
          auto out = vertex(flat, normal, ti, td);
          std::memcpy(out.position, pos, 12);
          std::memset(out.normal, 0, 12);
          grid.push_back(out);
          lightmapCoordinates.push_back(lightmapMapping.displacement(s, t));
          alpha.push_back(std::isfinite(dv.alpha) ? std::clamp(dv.alpha, 0.0f, 255.0f) : 0.0f);
        }
      }
      std::vector<uint32_t> triangles;
      triangles.reserve(size_t(size - 1) * (size - 1) * 6);
      for (int v = 0; v + 1 < size; ++v)
        for (int u = 0; u + 1 < size; ++u) {
          const uint32_t i = uint32_t(v * size + u), right = i + 1, down = i + uint32_t(size), diagonal = down + 1;
          if ((v * size + u) % 2)
            triangles.insert(triangles.end(), {i, down, right, right, down, diagonal});
          else
            triangles.insert(triangles.end(), {i, down, diagonal, i, diagonal, right});
        }
      // (The grid's triangles wind like the base face's corners.)
      if (reversed)
        for (size_t i = 0; i + 2 < triangles.size(); i += 3)
          std::swap(triangles[i + 1], triangles[i + 2]);
      g_world.cull.sideFaces += face.side != 0;
      // Smooth normals from the triangles, facing the base surface's side.
      for (size_t i = 0; i + 2 < triangles.size(); i += 3) {
        auto &a = grid[triangles[i]], &b = grid[triangles[i + 1]], &c = grid[triangles[i + 2]];
        const float e1[3] = {b.position[0] - a.position[0], b.position[1] - a.position[1], b.position[2] - a.position[2]};
        const float e2[3] = {c.position[0] - a.position[0], c.position[1] - a.position[1], c.position[2] - a.position[2]};
        float n[3] = {e1[1] * e2[2] - e1[2] * e2[1], e1[2] * e2[0] - e1[0] * e2[2], e1[0] * e2[1] - e1[1] * e2[0]};
        // (Against the base's normal: clockwise seen from the base's front.
        // The rest are overhangs, seen from where the displaced surface faces.)
        ++(dot(n, normal) < 0 ? g_world.cull.dispClockwise : g_world.cull.dispCounterClockwise);
        if (dot(n, normal) < 0)
          for (float &x : n)
            x = -x;
        for (auto *vtx : {&a, &b, &c})
          for (int k = 0; k < 3; ++k)
            vtx->normal[k] += n[k];
      }
      for (auto &vtx : grid) {
        float *n = vtx.normal;
        const float len = std::sqrt(dot(n, n));
        for (int k = 0; k < 3; ++k)
          n[k] = len > 1e-12f ? n[k] / len : normal[k];
      }
      // Adds triangles of the grid to a geometry. sheet: as a layer lifted off
      // the surface whose vertex alpha is `blend`.
      constexpr float kLayerOffset = 0.05f; // below the overlays and the engine's decals (0.1)
      std::vector<float> blend;
      // uv (may be null): the second texture's coordinates from the first's.
      auto emit = [&](Geometry &g, const std::vector<uint32_t> &indices, bool sheet,
                      const float (*uv)[3] = nullptr) {
        if (indices.empty())
          return;
        const uint32_t base = uint32_t(g.vertices.size());
        const size_t firstIndex = g.indices.size();
        g.vertices.insert(g.vertices.end(), grid.begin(), grid.end());
        if (uv)
          for (size_t v = base; v < g.vertices.size(); ++v) {
            float *t = g.vertices[v].texcoord;
            const float u0 = t[0], v0 = t[1];
            t[0] = uv[0][0] * u0 + uv[0][1] * v0 + uv[0][2];
            t[1] = uv[1][0] * u0 + uv[1][1] * v0 + uv[1][2];
          }
        if (sheet)
          for (size_t v = 0; v < grid.size(); ++v) {
            auto &vtx = g.vertices[base + v];
            for (int k = 0; k < 3; ++k)
              vtx.position[k] += vtx.normal[k] * kLayerOffset;
            vtx.color = 0x00ffffffu | uint32_t(std::lround(std::clamp(blend[v], 0.0f, 1.0f) * 255)) << 24;
          }
        for (uint32_t i : indices)
          g.indices.push_back(base + i);
        if (!skyboxFace)
          if (auto chart = lightmaps::capture(lightmapMapping, uint32_t(firstIndex), g.indices, base, lightmapCoordinates))
            g.lightmaps.push_back(std::move(*chart));
        toWorld(g, base, firstIndex, !sheet);
      };
      // A two-layer material ($basetexture2): the displacement's alpha blends
      // the second texture over the first, lerp(base, base2, alpha / 255) (the
      // engine bakes the alpha into the lightmap's alpha channel, which the
      // shaders read as the blend factor). Triangles whose blend is 1 at
      // every vertex are drawn with the second texture alone, those at 0 with
      // the first; across the others the second texture is a decal sheet over
      // the first with the blend as its vertex alpha, which the runtime
      // composes into the surface below like the overlays.
      bool anyAlpha = false;
      for (float a : alpha)
        anyAlpha |= a > 0;
      const bool twoLayers = secondLayer(m, false).present;
      // (Looked up for every such displacement: $maskedblending blends
      // without alpha.)
      const SecondLayer layer = twoLayers ? secondLayer(m, true) : SecondLayer{};
      if (twoLayers) {
        ++g_world.layers.displacements;
        for (float a : alpha) {
          g_world.layers.alphaMin = std::min(g_world.layers.alphaMin, a);
          g_world.layers.alphaMax = std::max(g_world.layers.alphaMax, a);
        }
      }
      if (layer.material < 0 || (!anyAlpha && !layer.masked)) {
        if (twoLayers)
          ++(layer.material < 0 ? g_world.layers.withoutTexture : g_world.layers.flat);
        emit(groupFor(centroid, sky, m, skyboxFace, 0), triangles, false);
      } else {
        blend.resize(alpha.size());
        const float low = std::clamp(layer.centre - layer.halfWidth, 0.0f, 1.0f),
                    high = std::clamp(layer.centre + layer.halfWidth, 0.0f, 1.0f);
        for (size_t v = 0; v < alpha.size(); ++v) {
          const float a = alpha[v] / 255;
          if (layer.masked) {
            blend[v] = layer.centre;
          } else if (layer.modulate && !layer.perTexel) {
            const float x = high > low ? std::clamp((a - low) / (high - low), 0.0f, 1.0f) : (a >= high ? 1.0f : 0.0f);
            blend[v] = x * x * (3 - 2 * x);
          } else {
            blend[v] = a;
          }
        }
        std::vector<uint32_t> first, second, mixed;
        for (size_t i = 0; i + 2 < triangles.size(); i += 3) {
          const float b[3] = {blend[triangles[i]], blend[triangles[i + 1]], blend[triangles[i + 2]]};
          const bool none = std::max({b[0], b[1], b[2]}) < 0.002f, all = std::min({b[0], b[1], b[2]}) > 0.998f;
          auto &to = all ? second : first;
          to.insert(to.end(), triangles.begin() + i, triangles.begin() + i + 3);
          if (!all && !none)
            mixed.insert(mixed.end(), triangles.begin() + i, triangles.begin() + i + 3);
        }
        // (groupFor creates the group's surface for the material: only for
        // triangles. A surface without any makes the runtime reject the whole
        // mesh of the group, and with it the first layer under the sheets.)
        if (!first.empty())
          emit(groupFor(centroid, sky, m, skyboxFace, 0), first, false);
        const float (*layerUv)[3] = layer.uvTransformed ? layer.uv : nullptr;
        if (!second.empty())
          emit(groupFor(centroid, sky, layer.material, skyboxFace, 0), second, false, layerUv);
        if (!mixed.empty()) {
          const bool noCull = g_world.materials[m].noCull;
          std::array<int32_t, 5> key = {int32_t(std::floor(centroid[0] / kCell)), int32_t(std::floor(centroid[1] / kCell)),
                                        int32_t(std::floor(centroid[2] / kCell)), 2,
                                        int32_t(sky) | (skyboxFace ? 2 : 0) | (noCull ? 4 : 0)};
          auto &group = g_world.layerGroups[key];
          group.sky = sky;
          group.skybox = skyboxFace;
          group.noCull = noCull;
          group.id = XXH3_64bits_withSeed(key.data(), sizeof(key), 0x6c61796572ull) | 1;
          emit(group.surfaces[uint32_t(layer.material)], mixed, true, layerUv);
        }
        ++g_world.layers.layered;
        g_world.layers.baseTriangles += uint32_t((first.size() - mixed.size()) / 3);
        g_world.layers.secondTriangles += uint32_t(second.size() / 3);
        g_world.layers.blendedTriangles += uint32_t(mixed.size() / 3);
      }
      g_world.triangles += uint32_t((size - 1) * (size - 1) * 2);
      ++g_world.displacements;
    } else if (face.dispInfo < 0 && g_world.materials[size_t(m)].waterBody && normal[2] < 0) {
      // Water is two-sided (see materialByName): its upward faces cover it,
      // and a downward face at the same place stopped rays going down at once
      // (no depth seen through the water there).
      ++g_world.waterDownFaces;
    } else if (face.dispInfo < 0) {
      g_world.layers.brushFaces += secondLayer(m, false).present;
      // A $flowmap water's face: the world's coordinates, and the material of
      // its texture alignment.
      FlowMapping mapping;
      int surface = m;
      const auto [mappingWidth, mappingHeight] = mappingSize(td);
      const bool flowing = flowMapping(g_world.materials[size_t(m)], normal, corners[0].data(), ti, float(mappingWidth),
                                       float(mappingHeight), mapping);
      if (flowing)
        surface = materialByName(std::string(g_world.materials[size_t(m)].name), true, mapping.flow);
      Geometry &g = groupFor(centroid, sky, surface, skyboxFace, 0);
      const uint32_t base = uint32_t(g.vertices.size());
      const size_t firstIndex = g.indices.size();
      for (size_t e = 0; e < corners.size(); ++e) {
        // Use the flat face plane normal (smoothed VRAD vertex normals can bend
        // reflections on flat brush walls).
        g.vertices.push_back(vertex(corners[e].data(), normal, ti, td));
        if (flowing)
          for (int k = 0; k < 2; ++k)
            g.vertices.back().texcoord[k] = dot(mapping.axes[k], corners[e].data());
      }
      g_world.cull.sideFaces += face.side != 0;
      ++(winding < 0 ? g_world.cull.clockwise : winding > 0 ? g_world.cull.counterClockwise : g_world.cull.degenerate);
      for (uint32_t k = 1; k + 1 < corners.size(); ++k) {
        if (reversed)
          g.indices.insert(g.indices.end(), {base, base + k + 1, base + k});
        else
          g.indices.insert(g.indices.end(), {base, base + k, base + k + 1});
        // A fan triangle wound against its face: a sliver at collinear
        // vertices, covered by its neighbours (kept: the map's triangles
        // are the same with or without culling).
        const float *a = corners[0].data(), *b = corners[k].data(), *c = corners[k + 1].data();
        const float e1[3] = {b[0] - a[0], b[1] - a[1], b[2] - a[2]}, e2[3] = {c[0] - a[0], c[1] - a[1], c[2] - a[2]};
        const float n[3] = {e1[1] * e2[2] - e1[2] * e2[1], e1[2] * e2[0] - e1[0] * e2[2], e1[0] * e2[1] - e1[1] * e2[0]};
        g_world.cull.slivers += winding != 0 && dot(n, normal) * winding < 0;
      }
      if (!skyboxFace) {
        std::vector<std::array<float, 2>> coordinates;
        for (const auto &corner : corners)
          coordinates.push_back(lightmapMapping.project(corner.data()));
        for (auto &chart : lightmaps::captureFan(lightmapMapping, uint32_t(firstIndex), g.indices, base, coordinates))
          g.lightmaps.push_back(std::move(chart));
      }
      toWorld(g, base, firstIndex);
      g_world.triangles += uint32_t(corners.size() - 2);
      ++g_world.faces;
    }
  }
  loadLap("world faces");
  // Brush entities' models: their opaque faces in model space, one group per
  // draw state, placed where the engine draws the entity (takeBrushEntity,
  // placeBrushEntities). Translucent faces stay the engine's (it draws them
  // whether or not the rest is taken). A model with a displacement or water,
  // or whose entity stands in the 3D skybox, is left to the engine whole, and
  // so is a monitor (func_monitor: its screen shows a render target): the
  // screen camera goes with the engine's draw of it (remix_output's
  // screenSlot), and the same face from here, in the same place without a
  // picture, was what the runtime's ray for the screen met: a black monitor.
  // OPENREMIX_PROXY_BSP_BRUSH_ENTITIES=0: all of them.
  static const bool brushEntities = [] {
    char v[8] = {};
    return !(GetEnvironmentVariableA("OPENREMIX_PROXY_BSP_BRUSH_ENTITIES", v, sizeof(v)) && v[0] == '0');
  }();
  for (const auto &[index, origin] : brushEntities ? brushEntityModels(bsp, modelCount, lodList)
                                                   : std::map<int32_t, std::array<float, 3>>()) {
    const Model &source = models[index];
    BrushModel brush;
    brush.firstFace = source.firstFace;
    brush.numFaces = source.numFaces;
    bool usable = source.numFaces > 0, sky = false, screen = false;
    uint32_t faceTotal = 0, triangleTotal = 0, translucent = 0;
    for (int32_t f = source.firstFace; usable && f < source.firstFace + source.numFaces && size_t(f) < faceCount; ++f) {
      const Face &face = faces[f];
      if (face.texInfo < 0 || size_t(face.texInfo) >= texInfoCount || face.numEdges < 3 ||
          size_t(face.plane) >= planeCount)
        continue;
      const TexInfo &ti = texInfos[face.texInfo];
      if (ti.flags & (kSurfSky2D | kSurfSky | kSurfNoDraw | kSurfHint | kSurfSkip))
        continue;
      if (ti.flags & kSurfTrans) {
        ++translucent;
        continue;
      }
      const int m = material(ti.texData);
      if (m < 0)
        continue;
      if (face.dispInfo >= 0 || g_world.materials[size_t(m)].waterBody) {
        usable = false;
        break;
      }
      if (g_world.materials[size_t(m)].renderTarget) {
        usable = false;
        screen = true;
        break;
      }
      const TexData &td = texDatas[ti.texData];
      float normal[3];
      std::memcpy(normal, planes[face.plane].normal, sizeof(normal));
      std::vector<std::array<float, 3>> corners;
      for (int e = 0; e < face.numEdges; ++e) {
        const size_t se = size_t(face.firstEdge + e);
        if (se >= surfEdgeCount)
          break;
        const int32_t edge = surfEdges[se];
        const size_t ei = size_t(edge < 0 ? -edge : edge);
        if (ei >= edgeCount)
          break;
        const uint16_t vi = edges[ei][edge < 0 ? 1 : 0];
        if (vi >= vertexCount)
          break;
        corners.push_back(vertexes[vi]);
      }
      if (corners.size() != size_t(face.numEdges))
        continue;
      float winding = 0, centroid[3] = {};
      for (size_t k = 1; k + 1 < corners.size(); ++k) {
        const float *a = corners[0].data(), *b = corners[k].data(), *c = corners[k + 1].data();
        const float e1[3] = {b[0] - a[0], b[1] - a[1], b[2] - a[2]}, e2[3] = {c[0] - a[0], c[1] - a[1], c[2] - a[2]};
        const float n[3] = {e1[1] * e2[2] - e1[2] * e2[1], e1[2] * e2[0] - e1[0] * e2[2], e1[0] * e2[1] - e1[1] * e2[0]};
        winding += dot(n, normal);
      }
      for (const auto &c : corners)
        for (int k = 0; k < 3; ++k)
          centroid[k] += c[k] / float(corners.size());
      const float placed[3] = {centroid[0] + origin[0] + normal[0], centroid[1] + origin[1] + normal[1],
                               centroid[2] + origin[2] + normal[2]};
      if (brush.probes.size() < 128)
        for (float side : {4.0f, -4.0f})
          brush.probes.push_back(
              {centroid[0] + normal[0] * side, centroid[1] + normal[1] * side, centroid[2] + normal[2] * side});
      if (inSky(placed)) {
        usable = false;
        sky = true;
        break;
      }
      const auto &mat = g_world.materials[size_t(m)];
      const std::array<int32_t, 3> key = {int32_t(mat.noCull), mat.alphaTest ? mat.alphaRef + 1 : 0,
                                          int32_t(mat.categories)};
      Group &group = brush.groups[key];
      if (!group.id) {
        group.noCull = mat.noCull;
        group.alphaTest = mat.alphaTest;
        group.alphaRef = mat.alphaRef;
        group.categories = mat.categories;
        const int32_t named[4] = {index, key[0], key[1], key[2]};
        group.id = XXH3_64bits_withSeed(named, sizeof(named), 0x6272757368ull) | 1;
      }
      Geometry &g = group.surfaces[uint32_t(m)];
      const uint32_t base = uint32_t(g.vertices.size());
      for (size_t e = 0; e < corners.size(); ++e)
        g.vertices.push_back(vertex(corners[e].data(), normal, ti, td));
      for (uint32_t k = 1; k + 1 < corners.size(); ++k) {
        if (winding > 0)
          g.indices.insert(g.indices.end(), {base, base + k + 1, base + k});
        else
          g.indices.insert(g.indices.end(), {base, base + k, base + k + 1});
      }
      ++faceTotal;
      triangleTotal += uint32_t(corners.size() - 2);
    }
    if (!usable || brush.groups.empty()) {
      const bool nothing = source.numFaces <= 0 || usable;
      ++(sky ? g_world.brushLeftSky : screen ? g_world.brushLeftScreen : nothing ? g_world.brushNothing : g_world.brushLeftOther);
      continue;
    }
    g_world.brushFaces += faceTotal;
    g_world.brushTriangles += triangleTotal;
    g_world.brushTranslucentFaces += translucent;
    g_world.brushModels[index] = std::move(brush);
  }
  loadLap("brush entities");
  loadProps(bsp, inSky);
  loadLap("props");
  loadOverlays(bsp, inSky);
  loadLap("overlays");
  loadLights(bsp, inSky);
  loadLap("lights");
  unsealLights(bsp);
  loadLap("unsealing lights");
  // After unsealLights: a light is never sealed in a tuft of grass.
  loadDetail(bsp, inSky);
  loadLap("detail props");
  return !g_world.groups.empty();
}

// The map's potentially visible sets for the runtime's light selection
// (remixapi_SetVisibilityPartitionEXT): BSP nodes, leaf clusters and the
// decompressed cluster PVS rows. OPENREMIX_PROXY_PVS=0 disables it.
struct PartitionStats {
  uint32_t nodes = 0, leaves = 0, clusters = 0;
  int result = -1;
} g_partition;

void sendPartition(const Bsp *bsp) {
  static const bool enabled = [] {
    char v[8] = {};
    return !(GetEnvironmentVariableA("OPENREMIX_PROXY_PVS", v, sizeof(v)) && v[0] == '0');
  }();
  static auto set = reinterpret_cast<PFN_remixapi_SetVisibilityPartitionEXT>(
      GetProcAddress(game::runtimeModule(), "remixapi_SetVisibilityPartitionEXT"));
  if (!set)
    return;
  g_partition = {};
  if (!bsp || !enabled) {
    g_partition.result = set(nullptr);
    return;
  }
  const auto [nodes, nodeCount] = bsp->lump<Node>(kNodes);
  const auto [planes, planeCount] = bsp->lump<Plane>(kPlanes);
  const std::vector<Leaf> leafStore = leafsOf(*bsp);
  const Leaf *leafs = leafStore.empty() ? nullptr : leafStore.data();
  const size_t leafCount = leafStore.size();
  const auto [vis, visBytes] = bsp->lump<uint8_t>(kVisibility);
  if (!nodes || !planes || !leafs || !vis || visBytes < 4) {
    g_partition.result = set(nullptr);
    return;
  }
  int32_t clusters = 0;
  std::memcpy(&clusters, vis, 4);
  if (clusters <= 0 || size_t(4 + clusters * 8) > visBytes) {
    g_partition.result = set(nullptr);
    return;
  }
  std::vector<float> nodePlanes(nodeCount * 4);
  std::vector<int32_t> children(nodeCount * 2);
  for (size_t i = 0; i < nodeCount; ++i) {
    const Plane &plane = planes[size_t(nodes[i].plane) < planeCount ? nodes[i].plane : 0];
    std::memcpy(&nodePlanes[i * 4], plane.normal, 12);
    nodePlanes[i * 4 + 3] = plane.dist;
    children[i * 2] = nodes[i].children[0];
    children[i * 2 + 1] = nodes[i].children[1];
  }
  std::vector<int32_t> leafClusters(leafCount);
  for (size_t i = 0; i < leafCount; ++i)
    leafClusters[i] = leafs[i].cluster < clusters ? leafs[i].cluster : -1;
  const uint32_t rowBytes = uint32_t(clusters + 7) / 8;
  std::vector<uint8_t> rows(size_t(clusters) * rowBytes, 0);
  for (int32_t c = 0; c < clusters; ++c) {
    const auto row = pvs(*bsp, c);
    if (row.size() == rowBytes)
      std::memcpy(&rows[size_t(c) * rowBytes], row.data(), rowBytes);
    else
      std::memset(&rows[size_t(c) * rowBytes], 0xff, rowBytes); // unknown: everything visible
  }
  remixapi_VisibilityPartitionEXT info = {};
  info.structSize = sizeof(info);
  info.nodeCount = uint32_t(nodeCount);
  info.planes = nodePlanes.data();
  info.children = children.data();
  info.leafCount = uint32_t(leafCount);
  info.leafClusters = leafClusters.data();
  info.clusterCount = uint32_t(clusters);
  info.rowBytes = rowBytes;
  info.visibility = rows.data();
  g_partition = {uint32_t(nodeCount), uint32_t(leafCount), uint32_t(clusters), int(set(&info))};
  g_world.leafClusters = std::move(leafClusters);
  g_world.clusterRows = std::move(rows);
  g_world.clusterCount = uint32_t(clusters);
  g_world.clusterRowBytes = rowBytes;
}

std::wstring gameRoot() {
  wchar_t exe[32768] = {};
  const DWORD count = GetEnvironmentVariableW(L"OPENREMIX_PROXY_CONTENT_ROOT", exe, 32768);
  if (count && count < 32768)
    return exe;
  GetModuleFileNameW(nullptr, exe, MAX_PATH);
  std::wstring root = exe;
  return root.substr(0, root.find_last_of(L"\\/"));
}

void ensureFileSystem() {
  static bool initialized = false;
  if (!initialized) {
    fs::init(gameRoot());
    initialized = true;
  }
}

} // namespace

std::vector<uint64_t> textureCandidates(const std::string &name, uint32_t frame) {
  ensureFileSystem();
  return textureHashes(name, frame);
}

uint64_t textureReplacementHash(const std::string &name, uint64_t sourceHash) {
  ensureFileSystem();
  const auto path = vtfPath(name);
  for (const bool engine : {false, true}) {
    const auto hashes = textureHashes(path, engine);
    const auto found = std::find(hashes.begin(), hashes.end(), sourceHash);
    if (found != hashes.end()) {
      const auto legacy = textureHashes(path, engine, true);
      const auto index = size_t(found - hashes.begin());
      return index < legacy.size() ? legacy[index] : 0;
    }
  }
  return 0;
}

bool textureImage(const std::string &name, uint32_t &width, uint32_t &height,
                  std::vector<uint8_t> &rgba, std::string &error, bool freezeAnimation) {
  ensureFileSystem();
  std::vector<std::vector<uint8_t>> frames;
  if (const char *failure = vtfFrames(name, width, height, frames)) {
    error = failure;
    return false;
  }
  if (frames.empty()) {
    error = "texture has no decoded frames";
    return false;
  }
  if (frames.size() != 1 && !freezeAnimation) {
    error = "animated texture requires engine playback";
    return false;
  }
  if (frames.size() > 1)
    std::fprintf(stderr, "Diagnostic texture snapshot: %s frozen at frame 0 of %zu\n", name.c_str(), frames.size());
  rgba = std::move(frames.front());
  error.clear();
  return true;
}

bool materialSource(uint64_t textureHash, std::string &baseTexture) {
  for (const auto &material : g_world.materials)
    if (std::find(material.candidates.begin(), material.candidates.end(), textureHash) != material.candidates.end()) {
      baseTexture = material.baseTexture;
      return !baseTexture.empty();
    }
  return false;
}

bool playerStart(float origin[3], float angles[3]) {
  if (!g_active || !g_world.hasPlayerStart)
    return false;
  std::copy_n(g_world.playerOrigin, 3, origin);
  std::copy_n(g_world.playerAngles, 3, angles);
  return true;
}

float textureLuminance(const std::string &name) {
  static std::mutex lock;
  static std::unordered_map<std::string, float> known;
  {
    std::lock_guard<std::mutex> guard(lock);
    if (auto it = known.find(name); it != known.end())
      return it->second;
  }
  ensureFileSystem();
  float rgba[4];
  const float value = textureMean(name, rgba) ? 0.2126f * rgba[0] + 0.7152f * rgba[1] + 0.0722f * rgba[2] : -1.0f;
  std::lock_guard<std::mutex> guard(lock);
  if (known.size() > 8192)
    known.clear();
  known[name] = value;
  return value;
}

bool ambientSelfIllumination(const std::string &mask, const float tint[3], float maskScale) {
  if (mask.empty() || !(std::max({tint[0], tint[1], tint[2]}) * maskScale <= 0.125f))
    return false;
  static std::mutex lock;
  static std::unordered_map<std::string, bool> known;
  {
    std::lock_guard<std::mutex> guard(lock);
    if (auto it = known.find(mask); it != known.end())
      return it->second;
  }
  ensureFileSystem();
  uint32_t width = 0, height = 0;
  std::vector<uint8_t> rgba;
  std::string error;
  bool flat = textureImage(mask, width, height, rgba, error) && rgba.size() >= 4;
  for (size_t at = 4; flat && at + 3 < rgba.size(); at += 4)
    for (int c = 0; c < 3; ++c)
      flat &= std::abs(int(rgba[at + c]) - int(rgba[c])) <= 8; // DXT's rounding
  std::lock_guard<std::mutex> guard(lock);
  if (known.size() > 8192)
    known.clear();
  known[mask] = flat;
  return flat;
}

static void loadSkyFace(KeyValues &values, SkyboxFace &image) {
  std::string error;
  const auto &compressed = values.values["$hdrcompressedtexture"];
  const auto &hdr = values.values["$hdrbasetexture"];
  if (!compressed.empty()) {
    // RGBS is linear RGB times alpha times eight, decoded before filtering.
    if (!textureImage(compressed, image.width, image.height, image.rgba, error))
      throw std::runtime_error(error);
    image.linearRgba = proxy::sky::decodeRgbs(image.rgba);
    image.rgba.clear();
  } else if (!values.values["$hdrcompressedtexture0"].empty()) {
    throw std::runtime_error("three-texture HDR sky encoding is unsupported");
  } else if (!hdr.empty()) {
    std::vector<uint8_t> file;
    const auto path = vtfPath(hdr);
    uint64_t bytes = 0;
    if (!fs::size(path, bytes) || bytes > (64u << 20) || !fs::read(path, file, 0, bytes) || file.size() != bytes)
      throw std::runtime_error("HDR sky texture is missing or exceeds 64 MiB");
    uint32_t format = 0;
    if (file.size() >= 56) std::memcpy(&format, file.data() + 52, 4);
    if (format == 24 || format == 25 || format == 28 || format == 29)
      image.linearRgba = proxy::sky::decodeHdrVtf(file, image.width, image.height);
    else if (!textureImage(hdr, image.width, image.height, image.rgba, error))
      throw std::runtime_error(error);
  } else if (!textureImage(values.values["$basetexture"], image.width, image.height, image.rgba, error)) {
    throw std::runtime_error(error);
  }
  float tint[3]{1, 1, 1};
  if (values.values.count("$color")) {
    if (!parseColor(values.values["$color"], tint) ||
        std::any_of(tint, tint + 3, [](float v) { return !std::isfinite(v) || v < 0; }))
      throw std::runtime_error("invalid sky colour multiplier");
    if (image.linearRgba.empty()) {
      image.linearRgba.resize(image.rgba.size(), 1);
      for (size_t pixel = 0; pixel < image.rgba.size(); pixel += 4)
        for (unsigned c = 0; c < 3; ++c) {
          const float value = float(image.rgba[pixel + c]) / 255;
          image.linearRgba[pixel + c] = value <= .04045f ? value / 12.92f : std::pow((value + .055f) / 1.055f, 2.4f);
        }
      image.rgba.clear();
    }
    for (size_t pixel = 0; pixel < image.linearRgba.size(); pixel += 4)
      for (unsigned c = 0; c < 3; ++c) image.linearRgba[pixel + c] *= tint[c];
  }
}

const SkyboxImages &skyboxImages() { return g_world.skyboxImages; }

bool subRectMaterial(const std::string &name, std::string &page, float low[2], float high[2]) {
  KeyValues kv, of;
  if (!loadMaterial(name, kv) || kv.shader != "subrect")
    return false;
  float at[2], size[2];
  page = lower(kv.values["$material"]);
  if (std::sscanf(kv.values["$pos"].c_str(), "%f %f", at, at + 1) != 2 ||
      std::sscanf(kv.values["$size"].c_str(), "%f %f", size, size + 1) != 2 || !loadMaterial(page, of))
    return false;
  uint32_t width = 0, height = 0;
  std::vector<uint8_t> pixels;
  if (!textureRgba(of.values["$basetexture"], width, height, pixels) || !width || !height)
    return false;
  low[0] = at[0] / width, low[1] = at[1] / height;
  high[0] = (at[0] + size[0]) / width, high[1] = (at[1] + size[1]) / height;
  return true;
}

bool textureRgba(const std::string &name, uint32_t &width, uint32_t &height, std::vector<uint8_t> &rgba) {
  ensureFileSystem();
  std::vector<std::vector<uint8_t>> frames;
  if (vtfFrames(name, width, height, frames) || frames.empty() ||
      frames[0].size() != size_t(width) * height * 4)
    return false;
  rgba = std::move(frames[0]);
  return true;
}

bool textureRgbaFrames(const std::string &name, uint32_t &width, uint32_t &height,
                       std::vector<std::vector<uint8_t>> &frames) {
  ensureFileSystem();
  frames.clear();
  if (vtfFrames(name, width, height, frames) || frames.empty())
    return false;
  for (const auto &frame : frames)
    if (frame.size() != size_t(width) * height * 4)
      return false;
  return true;
}

bool textureMeanColor(const std::string &name, float rgba[4]) {
  static std::mutex lock;
  static std::unordered_map<std::string, std::array<float, 5>> known; // rgba, found
  {
    std::lock_guard<std::mutex> guard(lock);
    if (auto it = known.find(name); it != known.end()) {
      std::copy_n(it->second.begin(), 4, rgba);
      return it->second[4] != 0;
    }
  }
  ensureFileSystem();
  std::array<float, 5> value = {1, 1, 1, 1, 0};
  if (textureMean(name, value.data()))
    value[4] = 1;
  std::lock_guard<std::mutex> guard(lock);
  if (known.size() > 8192)
    known.clear();
  known[name] = value;
  std::copy_n(value.begin(), 4, rgba);
  return value[4] != 0;
}

bool load(const remixapi_Interface &api, const std::string &requestedMap, LoadOptions options) {
  std::string mapName = lower(requestedMap);
  if (mapName.rfind("maps/", 0) == 0)
    mapName.erase(0, 5);
  if (mapName.size() > 4 && mapName.compare(mapName.size() - 4, 4, ".bsp") == 0)
    mapName.resize(mapName.size() - 4);
  static const bool enabled = [] {
    char v[8] = {};
    return !(GetEnvironmentVariableA("OPENREMIX_PROXY_BSP_WORLD", v, sizeof(v)) && v[0] == '0');
  }();
  if (!mapName.empty() && mapName == g_world.map && g_active && options == g_world.options)
    return true;
  publishPropIndex(nullptr);
  destroyMeshes();
  g_world = World{};
  g_world.api = &api;
  g_world.options = options;
  g_active = false;
  // Old inputs must not survive a map unload, missing BSP, or disabled world.
  invalidateBakeScene();
  g_detailMaterial = kDefaultDetailMaterial;
  if (mapName.empty()) {
    g_inactiveReason = "no map";
    sendPartition(nullptr);
    return false;
  }
  loadLap(nullptr);
  ensureFileSystem();
  Bsp bsp;
  // A loose map file, else through the file system (workshop addons, etc.).
  const std::string file = "maps/" + lower(mapName) + ".bsp";
  const std::wstring path = fs::locate(file);
  const auto map = path.empty() ? fs::File::open(file) : fs::File::openLoose(path);
  if (!bsp.open(map)) {
    g_inactiveReason = map || !path.empty() ? bsp.error : "map file not found in the search paths";
    sendPartition(nullptr);
    return false;
  }
  {
    wchar_t overridePath[32768]{};
    const auto length = GetEnvironmentVariableW(L"OPENREMIX_PROXY_CUBEMAP_BOUNDS", overridePath, 32768);
    const auto destination = length && length < 32768 ? std::filesystem::path(overridePath)
        : std::filesystem::path(gameRoot()) / L"garrysmod/data/openremix/cubemaps" / (mapName + ".cubemaps.bin");
    try {
      g_cubemapOverrides.configure([file, path] {
        const auto map = path.empty() ? fs::File::open(file) : fs::File::openLoose(path);
        if (!map)
          throw std::runtime_error("Cannot open the map file for its fingerprint");
        return cubemaps::fingerprint(map->size(), [&](uint64_t offset, uint8_t *to, size_t length) {
          return map->read(offset, to, length);
        });
      }, XXH3_64bits(mapName.data(), mapName.size()) | 1, destination);
    } catch (const std::exception &error) {
      std::fprintf(stderr, "Cubemap authoring unavailable: %s\n", error.what());
    }
  }
  loadLap("file");
  sendPartition(&bsp);
  parseDetailMaterial(bsp); // with the BSP world or without it
  if (!enabled) {
    g_inactiveReason = "off (OPENREMIX_PROXY_BSP_WORLD=0)";
    return false;
  }
  if (size_t pak, pakBytes; bsp.span(kPakfile, pak, pakBytes))
    fs::setPakfile(bsp.file, pak, pakBytes);
  else
    fs::setPakfile(nullptr);
  g_world.map = lower(mapName);
  invalidateBakeScene();
  loadLap("partition and pakfile");
  g_active = build(bsp);
  g_inactiveReason = g_active ? "" : "the map's lumps are missing or of other versions";
  char reflectionHints[8] = {};
  const bool useReflectionHints = !(GetEnvironmentVariableA("OPENREMIX_PROXY_REFLECTION_HINTS", reflectionHints,
                                                            sizeof(reflectionHints)) && reflectionHints[0] == '0');
  if (g_active && useReflectionHints && bsp.lumpVersion(kCubemaps) == 0) {
    // dcubemapsample_t is 16 bytes: three integer coordinates, size, padding.
    // Its authored positions seed fitting; they never supply room boundaries.
    const auto [samples, count] = bsp.lump<std::array<int32_t, 4>>(kCubemaps);
    for (size_t i = 0; samples && i < count && g_world.reflectionSeeds.size() < 4096; ++i) {
      const std::array<float, 3> position{float(samples[i][0]), float(samples[i][1]), float(samples[i][2])};
      bool inside = insidePlayable(bsp, position.data());
      for (uint32_t c = 0; c < 3; ++c)
        inside &= position[c] >= g_world.playableMins[c] && position[c] <= g_world.playableMaxs[c];
      if (inside)
        g_world.reflectionSeeds.push_back(position);
    }
  }
  if (g_active && !g_world.props.empty()) {
    auto index = std::make_shared<PropIndex>();
    index->cells = g_world.propCells;
    for (const auto &prop : g_world.props) {
      std::array<float, 12> t;
      std::memcpy(t.data(), prop.transform, sizeof(prop.transform));
      if (prop.model->engineParts)
        t[3] = NAN; // never matches: the engine still draws part of it
      index->transforms.push_back(t);
    }
    publishPropIndex(std::move(index));
  }
  if (g_active && !g_world.brushModels.empty()) {
    auto index = std::make_unique<BrushIndex>();
    for (const auto &[model, brush] : g_world.brushModels)
      index->byFirstFace[brush.firstFace] = {model, brush.numFaces, false};
    std::lock_guard<std::mutex> lock(g_brushLock);
    g_brushIndex = std::move(index);
    g_brushSeen.clear();
  }
  if (g_active && options.decodeSkybox && !g_world.skyboxImages.name.empty()) {
    // Decode while the map pakfile is mounted, just like ordinary BSP assets.
    // Procedural painted skies need an explicit frozen live-sky reference.
    const char *suffixes[] = {"rt", "lf", "bk", "ft", "up", "dn"};
    auto &sky = g_world.skyboxImages;
    if (lower(sky.name) == "painted") sky.error = "procedural painted sky requires a live-sky reference";
    for (unsigned face = 0; face < 6 && sky.error.empty(); ++face) {
      const auto material = "skybox/" + sky.name + suffixes[face];
      KeyValues values;
      if (!loadMaterial(material, values)) {
        sky.error = material + ": missing sky material";
        break;
      }
      auto &image = sky.faces[face];
      try {
        loadSkyFace(values, image);
      } catch (const std::exception &failure) {
        sky.error = material + ": " + failure.what();
      }
    }
  }
  fs::setPakfile(nullptr);
  loadLap("indices and sky");
  if (!g_active)
    g_world = World{};
  return g_active;
}

const std::string &loadTimings() { return g_loadTimings; }

bool active() { return g_active; }

const std::string &mapName() { return g_world.map; }
const std::vector<MapDecal> &mapDecals() { return g_mapDecals; }

bool isDetailSpriteMaterial(const char *materialName) {
  return materialName && *materialName && g_detailMaterial == materialName;
}

bool overlaysActive() { return g_active && !g_world.overlayGroups.empty(); }

void publishBakeScene(const std::vector<remixapi_LightHandle> &lights,
                      const std::vector<remixapi_BakeStyledLightEXT> &styled,
                      const std::array<float, 6> *probeBounds) {
  static const auto publishCubemaps = sceneFunction<PFN_remixapi_SetReflectionVolumesEXT>("remixapi_SetReflectionVolumesEXT");
  if (g_active) g_cubemapOverrides.poll(publishCubemaps);
  static const auto publish = sceneFunction<PFN_remixapi_SetBakeSceneEXT>("remixapi_SetBakeSceneEXT");
  if (!publish) {
    g_world.bakeReason = "native bake-scene API unavailable";
    return;
  }
  if (!g_active || !g_world.sceneValid)
    return;
  // Never label missing brush groups or failed/partially decoded props a
  // complete map. Keep direct Forward+ lighting while static inputs load.
  if (g_world.propModelsFailed || std::any_of(g_world.propModels.begin(), g_world.propModels.end(),
                                             [](const auto &entry) { return entry.second.missingBakeOccluders; })) {
    g_world.bakeReason = "static prop geometry is incomplete";
    return;
  }
  for (const auto &[key, group] : g_world.groups)
    if (!group.mesh && std::any_of(group.surfaces.begin(), group.surfaces.end(),
                                   [](const auto &entry) { return !entry.second.indices.empty(); })) {
      g_world.bakeReason = "brush geometry is still loading";
      return;
    }
  if (g_world.bakeMaterialVersion != g_world.submitVersion ||
      g_world.bakeMaterialCount != g_world.materials.size()) {
    g_world.bakeMaterials = bakeMaterialDependencies(g_world);
    g_world.bakeMaterialVersion = g_world.submitVersion;
    g_world.bakeMaterialCount = g_world.materials.size();
  }
  if (const auto pending = firstUnreadyBakeMaterial(g_world.bakeMaterials, g_world.materials)) {
    if (*pending >= g_world.materials.size())
      g_world.bakeReason = "retained geometry references an invalid static material";
    else if (g_world.materials[*pending].candidates.empty())
      g_world.bakeReason = "required static material has no supported texture source";
    else
      g_world.bakeReason = "static material textures are still loading";
    return;
  }
  uint64_t signature = XXH3_64bits(lights.data(), lights.size() * sizeof(lights[0]));
  if (probeBounds)
    signature = XXH3_64bits_withSeed(probeBounds->data(), sizeof(*probeBounds), signature);
  for (const auto &light : styled) {
    const uint64_t fields[] = {uint64_t(reinterpret_cast<uintptr_t>(light.authoredLight)),
                               uint64_t(reinterpret_cast<uintptr_t>(light.runtimeLight)), light.style};
    signature = XXH3_64bits_withSeed(fields, sizeof(fields), signature);
  }
  // Successful requests compare dependency revisions: the native runtime
  // captures again only when a material/mod/light changed. Retry
  // refused inputs twice a second while late assets finish resolving.
  if (g_world.bakeStatus != int(REMIXAPI_ERROR_CODE_SUCCESS) &&
      g_world.bakeVersion == g_world.submitVersion && g_world.bakeLights == signature && g_world.frames % 30)
    return;
  remixapi_BakeSceneStyledLightsInfoEXT styledInfo = {};
  auto &reflections = styledInfo.reflections;
  auto &surfaces = reflections.surfaces;
  auto &bounds = surfaces.bounds;
  auto &info = bounds.scene;
  info.structSize = styled.empty() ? sizeof(reflections) : sizeof(styledInfo);
  info.version = styled.empty() ? REMIXAPI_BAKE_SCENE_REFLECTIONS_VERSION_EXT
                               : REMIXAPI_BAKE_SCENE_STYLED_LIGHTS_VERSION_EXT;
  styledInfo.styledLightCount = uint32_t(styled.size());
  styledInfo.styledLights = styled.data();
  reflections.reflectionRevision = 1;
  reflections.positionCount = uint32_t(g_world.reflectionSeeds.size());
  reflections.positions = g_world.reflectionSeeds.empty() ? nullptr : g_world.reflectionSeeds.front().data();
  std::vector<std::array<float, 3>> localReflectionSeeds;
  if (probeBounds) {
    for (const auto &seed : g_world.reflectionSeeds) {
      bool inside = true;
      for (size_t axis = 0; axis < 3; ++axis)
        inside &= seed[axis] >= (*probeBounds)[axis] && seed[axis] <= (*probeBounds)[axis + 3];
      if (inside) localReflectionSeeds.push_back(seed);
    }
    reflections.positionCount = uint32_t(localReflectionSeeds.size());
    reflections.positions = localReflectionSeeds.empty() ? nullptr : localReflectionSeeds.front().data();
  }
  surfaces.chartRevision = g_world.submitVersion + 1;
  surfaces.chartCount = uint32_t(g_world.bakeCharts.size());
  surfaces.charts = g_world.bakeCharts.data();
  std::copy_n(g_world.playableMins, 3, bounds.minimum);
  std::copy_n(g_world.playableMaxs, 3, bounds.maximum);
  // Diagnostic hosts can concentrate probe density in a reference domain.
  // This never clips the captured surfaces, occluders or light list.
  if (probeBounds) {
    std::copy_n(probeBounds->begin(), 3, bounds.minimum);
    std::copy_n(probeBounds->begin() + 3, 3, bounds.maximum);
  }
  info.sceneId = XXH3_64bits(g_world.map.data(), g_world.map.size()) | 1;
  info.revision = g_world.submitVersion + 1;
  info.sceneScale = .0254f;
  info.state = REMIXAPI_BAKE_SCENE_READY_EXT;
  info.instances = g_world.bakeInstances.data();
  info.instanceCount = uint32_t(g_world.bakeInstances.size());
  info.lights = lights.data();
  info.lightCount = uint32_t(lights.size());
  g_world.bakeStatus = int(publish(&info));
  g_world.bakeReason = g_world.bakeStatus == int(REMIXAPI_ERROR_CODE_SUCCESS)
                           ? "static inputs captured for GPU baking"
                           : "native capture refused unresolved or time-dependent inputs";
  if (g_world.bakeStatus != int(REMIXAPI_ERROR_CODE_SUCCESS)) {
    info.state = REMIXAPI_BAKE_SCENE_LOADING_EXT;
    info.instanceCount = info.lightCount = 0;
    info.instances = nullptr;
    info.lights = nullptr;
    surfaces.chartCount = 0;
    surfaces.charts = nullptr;
    reflections.positionCount = 0;
    reflections.positions = nullptr;
    styledInfo.styledLightCount = 0;
    styledInfo.styledLights = nullptr;
    publish(&info);
  }
  g_world.bakeVersion = g_world.submitVersion;
  g_world.bakeLights = signature;
}

float skyTracedReach() { return g_active && g_world.skyTraced ? g_world.skyReach : 0; }

bool skyBackdrop() { return g_active && g_world.skyTraced && g_world.backdrop; }

bool skyCamera(float origin[3], float &scale) {
  if (!g_active || !g_world.skyCamera || !g_world.skyFaces)
    return false;
  std::memcpy(origin, g_world.skyOrigin, 12);
  scale = g_world.skyScale;
  return true;
}

static bool updateCubemapReceivers() {
  static const bool bindReceivers = [] {
    char option[8] = {};
    return GetEnvironmentVariableA("OPENREMIX_PROXY_CUBEMAP_RECEIVER_BINDINGS", option, sizeof(option)) && option[0] == '1';
  }();
  bool bindingsChanged = false;
  if (bindReceivers) {
    static const bool supported = [] {
      const auto query = sceneFunction<PFN_remixapi_GetReflectionBindingVersionEXT>("remixapi_GetReflectionBindingVersionEXT");
      const bool capable = cubemaps::supportsReceiverBindings(query);
      if (!capable)
        std::fprintf(stderr, "BSP receiver bindings disabled: runtime lacks frame-safe receiver binding support\n");
      return capable;
    }();
    if (!supported) return false;
    static const auto publish = sceneFunction<PFN_remixapi_SetReflectionVolumesEXT>("remixapi_SetReflectionVolumesEXT");
    g_cubemapOverrides.poll(publish);
    const auto revision = g_cubemapOverrides.acceptedRevision();
    if (g_world.receiverDocumentRevision == revision && g_world.receiverMaterialCount == g_world.materials.size())
      return false;
    g_world.receiverDocumentRevision = revision;
    g_world.receiverMaterialCount = g_world.materials.size();
    const auto document = g_cubemapOverrides.accepted();
    const auto sceneId = XXH3_64bits(g_world.map.data(), g_world.map.size()) | 1;
    for (auto &material : g_world.materials) {
      if (material.owned || material.requiresOwned || material.blended || material.modulate) continue;
      if (!material.captureReference) continue;
      const auto volumeId = document ? cubemaps::uniqueVolume(*material.captureReference, *document) : 0;
      const auto scope = volumeId ? sceneId : 0;
      auto &shading = material.shading;
      const auto receiver = XXH3_64bits_withSeed(material.name.data(), material.name.size(), sceneId) | 1;
      if (shading.reflectionReceiverKey == receiver && shading.reflectionSceneId == scope &&
          shading.reflectionVolumeId == volumeId) continue;
      shading.reflectionReceiverKey = receiver;
      shading.reflectionSceneId = scope;
      shading.reflectionVolumeId = volumeId;
      material.resolved = false; // retain its previous pin until the replacement resolves
      bindingsChanged = true;
    }
    if (bindingsChanged) {
      ++g_world.receiverRevision;
      const auto count = std::count_if(g_world.materials.begin(), g_world.materials.end(),
          [](const auto &material) { return material.shading.reflectionVolumeId != 0; });
      std::fprintf(stderr, "BSP authored receiver bindings: %zu materials, generation %llu\n", size_t(count),
                   static_cast<unsigned long long>(g_world.receiverRevision));
    }
  }
  return bindingsChanged;
}

// What the camera does not see of the map, as in Source: back faces (except
// $nocull materials) and what lies in clusters outside the camera cluster's
// potentially visible set (the runtime locates the camera and each surface
// point in the partition sendPartition() gave it; the 3D skybox, drawn by
// Source whatever the PVS says, is exempt). Camera rays only: shadows,
// bounces and reflections still meet every instance from both sides, so
// lighting is what it was. OPENREMIX_PROXY_BSP_CULL_BACKFACES=0 and
// OPENREMIX_PROXY_BSP_CULL_PVS=0 switch each off.
uint32_t cameraCullFlags() {
  static const uint32_t flags = [] {
    char v[8] = {};
    uint32_t flags = REMIXAPI_INSTANCE_CAMERA_CULL_BACK_FACES_EXT | REMIXAPI_INSTANCE_CAMERA_CULL_VISIBILITY_EXT;
    if (GetEnvironmentVariableA("OPENREMIX_PROXY_BSP_CULL_BACKFACES", v, sizeof(v)) && v[0] == '0')
      flags &= ~uint32_t(REMIXAPI_INSTANCE_CAMERA_CULL_BACK_FACES_EXT);
    if (GetEnvironmentVariableA("OPENREMIX_PROXY_BSP_CULL_PVS", v, sizeof(v)) && v[0] == '0')
      flags &= ~uint32_t(REMIXAPI_INSTANCE_CAMERA_CULL_VISIBILITY_EXT);
    return flags;
  }();
  return flags;
}

// Chains camera culling (flags) in front of info.pNext.
void chainCulling(remixapi_InstanceInfo &info, remixapi_InstanceInfoCameraCullingEXT &culling, uint32_t flags) {
  culling = {};
  culling.sType = REMIXAPI_STRUCT_TYPE_INSTANCE_INFO_CAMERA_CULLING_EXT;
  culling.flags = flags;
  if (!flags)
    return;
  culling.pNext = info.pNext;
  info.pNext = &culling;
}

// A prop's part as an instance, handed to emit(info, material), which may
// chain more in front of info.pNext before drawing it.
template <typename Emit> void describePropPart(const Prop &prop, const PropPart &part, Emit &&emit) {
  const auto &m = g_world.materials[prop.skyTraced && part.skyMaterial >= 0 ? part.skyMaterial : part.material];
  remixapi_InstanceInfoMaterialEXT material = {};
  material.sType = REMIXAPI_STRUCT_TYPE_INSTANCE_INFO_MATERIAL_EXT;
  material.material = m.ref.handle;
  remixapi_InstanceInfoBlendEXT blend = {};
  blend.sType = REMIXAPI_STRUCT_TYPE_INSTANCE_INFO_BLEND_EXT;
  blend.pNext = m.ref.handle ? &material : nullptr;
  blend.alphaTestEnabled = m.alphaTest;
  blend.alphaTestReferenceValue = m.alphaRef;
  blend.alphaTestCompareOp = m.alphaTest ? 6 : 7;
  if (m.blended) {
    blend.alphaBlendEnabled = 1;
    blend.srcColorBlendFactor = blend.srcAlphaBlendFactor = 6;
    blend.dstColorBlendFactor = blend.dstAlphaBlendFactor = 7;
    blend.writeMask = 15;
    blend.tFactor = 0x00ffffffu | (uint32_t(m.opacity * 255 + .5f) << 24);
    blend.textureAlphaOperation = 3; // modulate texture alpha by constant opacity
    blend.textureAlphaArg1Source = 1;
    blend.textureAlphaArg2Source = 3;
  }
  remixapi_InstanceInfoReplacementHashEXT replacement = {};
  replacement.sType = REMIXAPI_STRUCT_TYPE_INSTANCE_INFO_REPLACEMENT_HASH_EXT;
  replacement.pNext = &blend;
  replacement.meshHash = part.replacementHash;
  remixapi_InstanceReplacementKeysEXT alternates = {};
  alternates.sType = REMIXAPI_STRUCT_TYPE_INSTANCE_REPLACEMENT_KEYS_EXT;
  alternates.pNext = &blend;
  alternates.count = 1;
  alternates.keys = &part.alternateHash;
  if (part.alternateHash)
    replacement.pNext = &alternates;
  remixapi_InstanceIdentityEXT identity = {};
  identity.sType = REMIXAPI_STRUCT_TYPE_INSTANCE_IDENTITY_EXT;
  identity.pNext = &replacement;
  identity.instanceId = prop.id ^ part.replacementHash;
  identity.classification = REMIXAPI_INSTANCE_STATIC_EXT;
  identity.rasterVisible = 1;
  remixapi_InstanceInfo info = {};
  info.sType = REMIXAPI_STRUCT_TYPE_INSTANCE_INFO;
  info.pNext = &identity;
  info.mesh = part.mesh;
  info.categoryFlags = m.categories;
  std::memcpy(info.transform.matrix, prop.transform, sizeof(info.transform.matrix));
  info.doubleSided = m.blended ? m.noCull : 1;
  // (A prop is hidden per point like the map, not per leaf list as Source
  // draws it: see the runtime's VISIBILITY flag.)
  emit(info, m);
}

// A detail unit's instances, handed to emit(info) ready to draw: a sprite
// cell alpha-tested like the map's foliage and not double-sided (each quad
// is in the mesh once per face, with its own normal); a model as its parts.
template <typename Emit> void describeDetail(const DetailUnit &unit, Emit &&emit) {
  if (!unit.group) {
    const Prop &prop = g_world.props[unit.prop];
    for (const auto &part : prop.model->parts)
      describePropPart(prop, part, [&](remixapi_InstanceInfo &info, const Material &m) {
        remixapi_InstanceInfoCameraCullingEXT culling;
        chainCulling(info, culling,
                     cameraCullFlags() & ~(m.noCull ? uint32_t(REMIXAPI_INSTANCE_CAMERA_CULL_BACK_FACES_EXT) : 0u));
        emit(info);
      });
    return;
  }
  const auto found = g_world.detailGroups.find(unit.key);
  if (found == g_world.detailGroups.end() || !found->second.mesh)
    return;
  const Group &group = found->second;
  remixapi_InstanceInfoBlendEXT blend = {};
  blend.sType = REMIXAPI_STRUCT_TYPE_INSTANCE_INFO_BLEND_EXT;
  blend.alphaTestEnabled = 1;
  blend.alphaTestReferenceValue = group.alphaRef;
  blend.alphaTestCompareOp = 6; // VK_COMPARE_OP_GREATER_OR_EQUAL
  remixapi_InstanceIdentityEXT identity = {};
  identity.sType = REMIXAPI_STRUCT_TYPE_INSTANCE_IDENTITY_EXT;
  identity.pNext = &blend;
  identity.instanceId = group.id;
  identity.classification = REMIXAPI_INSTANCE_STATIC_EXT;
  identity.rasterVisible = 1;
  remixapi_InstanceInfo info = {};
  info.sType = REMIXAPI_STRUCT_TYPE_INSTANCE_INFO;
  info.pNext = &identity;
  info.mesh = group.mesh;
  info.categoryFlags = group.categories;
  info.transform.matrix[0][0] = info.transform.matrix[1][1] = info.transform.matrix[2][2] = 1;
  info.doubleSided = 0;
  remixapi_InstanceInfoCameraCullingEXT culling;
  chainCulling(info, culling, cameraCullFlags());
  emit(info);
}

// The distance cut (loadDetail's detail.cut) at the camera: which detail
// units are shown, by the distance to their centre, with a margin either way
// so that a camera standing at the cut does not flip a cell every frame.
// changed: the units whose state changed. Without a camera everything shows.
void cutDetail(const float *eye, std::vector<uint32_t> &changed) {
  constexpr float kMargin = 32;
  const float cut = g_world.detail.cut;
  uint32_t shown = 0;
  for (uint32_t i = 0; i < g_world.detailUnits.size(); ++i) {
    auto &unit = g_world.detailUnits[i];
    bool show = true;
    if (eye && cut > 0) {
      float d2 = 0;
      for (int k = 0; k < 3; ++k)
        d2 += (unit.center[k] - eye[k]) * (unit.center[k] - eye[k]);
      const float edge = unit.shown ? cut + kMargin : cut - kMargin;
      show = d2 < edge * edge;
    }
    shown += show;
    if (show != unit.shown) {
      unit.shown = show;
      changed.push_back(i);
    }
  }
  g_world.detail.shown = shown;
  g_world.detail.changes += changed.size();
  g_world.detail.changeFrames += !changed.empty();
}

// Shows or hides kept detail units' scene instances (the units in `only`,
// else every hidden one: just added, all visible), leaving the map's other
// scene instances, and so the scene version and its static set, as they are.
void showDetail(const std::vector<uint32_t> *only) {
  static const auto change =
      sceneFunction<PFN_remixapi_ChangeSceneInstancesEXT>("remixapi_ChangeSceneInstancesEXT");
  std::vector<remixapi_SceneInstanceChangeEXT> changes;
  auto add = [&](const DetailUnit &unit) {
    for (uint64_t handle : unit.scene) {
      remixapi_SceneInstanceChangeEXT c = {};
      c.instance = handle;
      c.fields = REMIXAPI_SCENE_INSTANCE_VISIBLE_EXT;
      c.visible = unit.shown;
      changes.push_back(c);
    }
  };
  if (only) {
    for (uint32_t i : *only)
      add(g_world.detailUnits[i]);
  } else {
    for (const auto &unit : g_world.detailUnits)
      if (!unit.shown)
        add(unit);
  }
  if (!changes.empty() &&
      (!change || change(changes.data(), uint32_t(changes.size())) != REMIXAPI_ERROR_CODE_SUCCESS))
    ++g_world.detail.refused;
}

// A brush entity's group at a transform, as a scene instance description
// handed to emit(info): like the map's groups (two-sided, back faces and
// alpha test from the group), dynamic, and not hidden by the map's cluster
// visibility (the entity moves).
template <typename Emit>
void describeBrushGroup(const Group &group, uint64_t entity, const float (&transform)[3][4], Emit &&emit) {
  remixapi_InstanceInfoBlendEXT blend = {};
  blend.sType = REMIXAPI_STRUCT_TYPE_INSTANCE_INFO_BLEND_EXT;
  blend.alphaTestEnabled = group.alphaTest;
  blend.alphaTestReferenceValue = group.alphaRef;
  blend.alphaTestCompareOp = group.alphaTest ? 6 : 7;
  remixapi_InstanceIdentityEXT identity = {};
  identity.sType = REMIXAPI_STRUCT_TYPE_INSTANCE_IDENTITY_EXT;
  identity.pNext = &blend;
  identity.instanceId = (group.id ^ entity) | 1;
  identity.classification = REMIXAPI_INSTANCE_DYNAMIC_EXT;
  identity.rasterVisible = 1;
  remixapi_InstanceInfo info = {};
  info.sType = REMIXAPI_STRUCT_TYPE_INSTANCE_INFO;
  info.pNext = &identity;
  info.mesh = group.mesh;
  info.categoryFlags = group.categories;
  std::memcpy(info.transform.matrix, transform, sizeof(info.transform.matrix));
  info.doubleSided = 1;
  remixapi_InstanceInfoCameraCullingEXT culling;
  chainCulling(info, culling,
               cameraCullFlags() & ~(uint32_t(REMIXAPI_INSTANCE_CAMERA_CULL_VISIBILITY_EXT) |
                                     (group.noCull ? uint32_t(REMIXAPI_INSTANCE_CAMERA_CULL_BACK_FACES_EXT) : 0u)));
  emit(info);
}

// Removes the scene instances of every entity drawing a brush model (before
// its meshes are rebuilt); placeBrushEntities adds them again.
void unplaceBrushModel(int32_t model) {
  static const auto remove = sceneFunction<PFN_remixapi_RemoveSceneInstancesEXT>("remixapi_RemoveSceneInstancesEXT");
  for (auto &[key, instance] : g_world.brushInstances)
    if (instance.model == model && !instance.scene.empty()) {
      if (remove)
        remove(instance.scene.data(), uint32_t(instance.scene.size()));
      g_world.brushRemoved += instance.scene.size();
      instance.scene.clear();
      instance.meshes.clear();
      instance.visible = false;
    }
}

// The cluster of the map's visibility a point is in (-1: none: solid,
// outside, or no partition).
int clusterAt(const float p[3]) {
  int index = 0;
  for (int guard = 0; index >= 0 && guard < 4096; ++guard) {
    if (size_t(index) >= g_world.nodes.size() || size_t(g_world.nodes[index].plane) >= g_world.planes.size())
      return -1;
    const auto &plane = g_world.planes[g_world.nodes[index].plane];
    index = g_world.nodes[index].children[dot(plane.normal, p) - plane.dist >= 0 ? 0 : 1];
  }
  const int leaf = index < 0 ? -1 - index : -1;
  return leaf >= 0 && size_t(leaf) < g_world.leafClusters.size() ? g_world.leafClusters[leaf] : -1;
}

// Whether the camera's cluster sees none of the clusters a placed brush
// entity stands in: the engine draws no entity there, whatever its state.
// False where that cannot be told (no partition, the camera outside the
// map, the entity in no cluster).
bool brushEntityUnseen(const BrushInstance &instance, int cameraCluster) {
  if (cameraCluster < 0 || uint32_t(cameraCluster) >= g_world.clusterCount || !g_world.clusterRowBytes)
    return false;
  const auto model = g_world.brushModels.find(instance.model);
  if (model == g_world.brushModels.end())
    return false;
  const uint8_t *row = &g_world.clusterRows[size_t(cameraCluster) * g_world.clusterRowBytes];
  bool located = false;
  for (const auto &probe : model->second.probes) {
    float p[3];
    for (int r = 0; r < 3; ++r)
      p[r] = instance.transform[r][0] * probe[0] + instance.transform[r][1] * probe[1] +
             instance.transform[r][2] * probe[2] + instance.transform[r][3];
    const int cluster = clusterAt(p);
    if (cluster < 0 || uint32_t(cluster) >= g_world.clusterCount)
      continue;
    located = true;
    if (row[cluster >> 3] >> (cluster & 7) & 1)
      return false;
  }
  return located;
}

// The brush entities the engine drew lately (takeBrushEntity), as scene
// instances: added when an entity is first drawn, moved when it moves,
// hidden when the engine has not drawn it for a few views (broken, removed)
// and removed after a while. An entity the engine no longer draws because
// the camera cannot see where it stands (the map's visibility) stays as it
// was: it still shadows and lights what the camera does see (a window
// across a hall from the room the player is in: d1_trainstation_02), and
// when the camera sees its place again the engine's draws tell its state.
// A model is taken from the engine only once its meshes are built
// (BrushIndex ready).
void placeBrushEntities(const float *eye) {
  if (g_world.brushModels.empty())
    return;
  static const auto add = sceneFunction<PFN_remixapi_AddSceneInstancesEXT>("remixapi_AddSceneInstancesEXT");
  static const auto change =
      sceneFunction<PFN_remixapi_ChangeSceneInstancesEXT>("remixapi_ChangeSceneInstancesEXT");
  static const auto remove = sceneFunction<PFN_remixapi_RemoveSceneInstancesEXT>("remixapi_RemoveSceneInstancesEXT");
  static const auto drawScene = sceneFunction<PFN_remixapi_DrawSceneInstancesEXT>("remixapi_DrawSceneInstancesEXT");
  if (!add || !change || !remove || !drawScene)
    return; // never placed: the engine keeps drawing them
  // Drawn within this many views (generations); removed after kForget.
  constexpr uint64_t kRecent = 8, kForget = 2000;
  std::vector<std::pair<uint64_t, BrushDrawn>> seen;
  uint64_t generation;
  {
    std::lock_guard<std::mutex> lock(g_brushLock);
    if (!g_brushIndex)
      return;
    for (auto &[first, entry] : g_brushIndex->byFirstFace) {
      bool ready = false;
      if (const auto found = g_world.brushModels.find(entry.model); found != g_world.brushModels.end()) {
        ready = true;
        for (const auto &[key, group] : found->second.groups)
          ready &= group.mesh != nullptr;
      }
      entry.ready = ready;
    }
    // The view the draws have come to. (Markers not arriving: the last begun.)
    const uint64_t begun = g_brushGeneration.load(), reached = g_brushReached.load();
    generation = reached && reached <= begun && begun - reached <= 12 ? reached : begun;
    g_brushAhead = uint32_t(begun - generation);
    for (auto it = g_brushSeen.begin(); it != g_brushSeen.end();) {
      if (begun - it->second.generation > kForget) {
        it = g_brushSeen.erase(it);
        continue;
      }
      if (const BrushPlace *place = it->second.at(generation); place && generation - place->generation <= kRecent) {
        BrushDrawn drawn;
        drawn.model = it->second.model;
        std::memcpy(drawn.transform, place->transform, sizeof(drawn.transform));
        seen.emplace_back(it->first, drawn);
      }
      ++it;
    }
  }
  g_brushPlacedTick = GetTickCount64();
  std::vector<remixapi_SceneInstanceChangeEXT> changes;
  auto changeAll = [&](BrushInstance &instance, bool visible, bool moved) {
    for (uint64_t handle : instance.scene) {
      remixapi_SceneInstanceChangeEXT c = {};
      c.instance = handle;
      c.fields = REMIXAPI_SCENE_INSTANCE_VISIBLE_EXT | (moved ? REMIXAPI_SCENE_INSTANCE_TRANSFORM_EXT : 0u);
      c.visible = visible;
      std::memcpy(c.transform.matrix, instance.transform, sizeof(c.transform.matrix));
      changes.push_back(c);
    }
  };
  uint32_t shown = 0, keptUnseen = 0;
  const int cameraCluster = eye ? clusterAt(eye) : -1;
  for (const auto &[key, drawn] : seen) {
    const auto found = g_world.brushModels.find(drawn.model);
    if (found == g_world.brushModels.end())
      continue;
    BrushInstance &instance = g_world.brushInstances[key];
    instance.seen = generation;
    std::vector<remixapi_MeshHandle> meshes;
    for (const auto &[groupKey, group] : found->second.groups)
      if (group.mesh)
        meshes.push_back(group.mesh);
    if (instance.model != drawn.model || instance.meshes != meshes) {
      if (!instance.scene.empty()) {
        remove(instance.scene.data(), uint32_t(instance.scene.size()));
        g_world.brushRemoved += instance.scene.size();
      }
      instance.scene.clear();
      instance.meshes.clear();
      instance.model = drawn.model;
      std::memcpy(instance.transform, drawn.transform, sizeof(instance.transform));
      bool all = true;
      for (const auto &[groupKey, group] : found->second.groups) {
        if (!group.mesh)
          continue;
        describeBrushGroup(group, key, instance.transform, [&](const remixapi_InstanceInfo &info) {
          uint64_t handle = 0;
          if (add(&info, 1, &handle) == REMIXAPI_ERROR_CODE_SUCCESS) {
            instance.scene.push_back(handle);
            ++g_world.brushAdded;
          } else {
            all = false;
            ++g_world.brushRefused;
          }
        });
      }
      instance.meshes = all ? meshes : std::vector<remixapi_MeshHandle>(); // retried next frame
      instance.visible = true;
      shown += !instance.scene.empty();
      continue;
    }
    const bool moved = std::memcmp(instance.transform, drawn.transform, sizeof(instance.transform)) != 0;
    if (moved)
      std::memcpy(instance.transform, drawn.transform, sizeof(instance.transform));
    if (moved || !instance.visible) {
      changeAll(instance, true, moved);
      g_world.brushChanged += instance.scene.size();
    }
    instance.visible = true;
    shown += !instance.scene.empty();
  }
  for (auto it = g_world.brushInstances.begin(); it != g_world.brushInstances.end();) {
    BrushInstance &instance = it->second;
    if (instance.seen == generation) {
      ++it;
      continue;
    }
    if (instance.visible && brushEntityUnseen(instance, cameraCluster)) {
      ++keptUnseen;
      ++it;
      continue;
    }
    if (generation - instance.seen > kForget) {
      if (!instance.scene.empty()) {
        remove(instance.scene.data(), uint32_t(instance.scene.size()));
        g_world.brushRemoved += instance.scene.size();
      }
      it = g_world.brushInstances.erase(it);
      continue;
    }
    if (instance.visible) {
      changeAll(instance, false, false);
      g_world.brushHidden += instance.scene.size();
      instance.visible = false;
    }
    ++it;
  }
  if (!changes.empty() && change(changes.data(), uint32_t(changes.size())) != REMIXAPI_ERROR_CODE_SUCCESS)
    ++g_world.brushRefused;
  g_world.brushShown = shown + keptUnseen;
  g_world.brushKeptUnseen = keptUnseen;
}

std::atomic<bool> g_refreshMaterials{false};
void refreshMaterials() { g_refreshMaterials = true; }

void submit(MaterialLookup lookup, const float *eye) {
  if (!g_active || !g_world.api)
    return;
  const bool refresh = g_refreshMaterials.exchange(false);
  const auto &api = *g_world.api;
  const uint64_t frame = g_world.frames++;
  animateSurfaceNormals();
  const bool bindingsChanged = updateCubemapReceivers();
  // Materials resolve once the engine has uploaded their textures (at map
  // load, as a rule): every frame at first, then twice a second.
  if (bindingsChanged || refresh || frame < 600 || frame % 30 == 0)
    for (auto &m : g_world.materials) {
      if (m.requiresOwned || (m.resolved && !m.provisional && !refresh))
        continue;
      // Shown without a map for 600 frames: it stays so.
      if (m.provisional && frame >= 600) {
        m.provisional = false;
        continue;
      }
      using engine_materials::Shading;
      BlendMask blend = m.blendMask;
      blend.candidates = &m.blendMaskCandidates;
      // A material found with its base texture alone before (maskDropped,
      // blendDropped) is asked for so again, unless it may still be completed.
      auto lit = m.shading;
      lit.mode = Shading::Lit;
      lit.pbr = {};
      lit.mask.clear();
      const Shading &shading = m.maskDropped && !m.provisional ? lit : m.shading;
      const bool emissive = shading.mode != Shading::Lit || shading.pbr.active;
      const bool variant = emissive || shading.reflectionReceiverKey;
      const BlendMask *modulated =
          m.blendMaskCandidates.empty() || (m.blendDropped && !m.provisional) ? nullptr : &blend;
      MaterialRef ref;
      for (uint64_t h : m.candidates)
        if ((ref = lookup(h, variant ? &shading : nullptr, &m.maskCandidates, m.pointSample, modulated)).handle)
          break;
      if (ref.handle) {
        // Complete: a material shown without a map until now is exchanged.
        if (ref.handle != m.ref.handle) ++g_world.submitVersion;
        if (m.provisional) {
          m.maskDropped = m.blendDropped = m.provisional = false;
          ++m.completed;
        } else if (m.resolved && ref.handle != m.ref.handle) {
          // Found again as another one (refreshMaterials): the meshes with
          // it are rebuilt. They kept the old one, which goes once nothing
          // holds it: the map's surfaces without a material, white.
          ++m.completed;
        }
        m.ref = std::move(ref);
        m.resolved = true;
        continue;
      }
      if (m.resolved)
        continue;
      // A map the engine has not uploaded (a mask, a blend mask, a PBR
      // conversion's maps; a format the proxy does not take, or one the game's
      // settings leave out: Portal 2's normal maps) must not keep the surface
      // untextured: it is shown lit with its base texture at once, and
      // completed if the map comes within 600 frames. (It waited those 600
      // frames untextured: the map's surfaces white for seconds.)
      bool maskDropped = false, blendDropped = false;
      for (uint64_t h : m.candidates) {
        if (emissive) {
          ref = lookup(h, lit.reflectionReceiverKey ? &lit : nullptr, nullptr, m.pointSample, modulated);
          maskDropped = ref.handle != nullptr;
        }
        if (!ref.handle && modulated) {
          ref = lookup(h, variant ? &shading : nullptr, &m.maskCandidates, m.pointSample, nullptr);
          maskDropped = false;
          if (!ref.handle && emissive) {
            ref = lookup(h, lit.reflectionReceiverKey ? &lit : nullptr, nullptr, m.pointSample, nullptr);
            maskDropped = ref.handle != nullptr;
          }
          blendDropped = ref.handle != nullptr;
        }
        if (ref.handle)
          break;
      }
      if (ref.handle) {
        if (ref.handle != m.ref.handle) ++g_world.submitVersion;
        m.ref = std::move(ref);
        m.resolved = true;
        m.maskDropped = maskDropped;
        m.blendDropped = blendDropped;
        m.provisional = frame < 600;
      }
    }
  // Meshes are built when their materials are known (or after a grace
  // period, with the default material), and rebuilt as late ones resolve.
  auto build = [&](auto &group, bool resolvedOnly = false) {
    uint32_t resolved = 0;
    for (auto &[index, geometry] : group.surfaces)
      resolved += g_world.materials[index].resolved + g_world.materials[index].completed;
    if (group.mesh && resolved == group.builtResolved)
      return;
    // resolvedOnly (second layers): a sheet without its texture would paint
    // the default material over the first layer; it waits for the texture.
    if (resolvedOnly ? resolved == 0 : !group.mesh && resolved < group.surfaces.size() && frame < 30)
      return;
    std::vector<remixapi_MeshInfoSurfaceTriangles> surfaces;
    for (auto &[index, geometry] : group.surfaces) {
      if (resolvedOnly && !g_world.materials[index].resolved)
        continue;
      // CreateMesh rejects a mesh with an empty surface.
      if (geometry.indices.empty() || geometry.vertices.empty())
        continue;
      remixapi_MeshInfoSurfaceTriangles s = {};
      s.vertices_values = geometry.vertices.data();
      s.vertices_count = geometry.vertices.size();
      s.indices_values = geometry.indices.data();
      s.indices_count = geometry.indices.size();
      s.material = g_world.materials[index].ref.handle;
      surfaces.push_back(s);
    }
    if (surfaces.empty()) {
      group.builtResolved = resolved;
      return;
    }
    remixapi_MeshInfo info = {};
    info.sType = REMIXAPI_STRUCT_TYPE_MESH_INFO;
    info.hash = group.id ^ resolved;
    info.surfaces_values = surfaces.data();
    info.surfaces_count = uint32_t(surfaces.size());
    remixapi_MeshHandle mesh = nullptr;
    if (api.CreateMesh(&info, &mesh) != REMIXAPI_ERROR_CODE_SUCCESS)
      return;
    if (group.mesh)
      api.DestroyMesh(group.mesh);
    group.mesh = mesh;
    group.builtResolved = resolved;
    ++g_world.submitVersion;
  };
  for (auto &[key, group] : g_world.groups)
    build(group);
  // Brush entities' meshes: a rebuild (a late material) first takes away
  // the instances of the old mesh.
  for (auto &[index, brush] : g_world.brushModels) {
    bool rebuild = false;
    for (auto &[key, group] : brush.groups) {
      uint32_t resolved = 0;
      for (auto &[material, geometry] : group.surfaces)
        resolved += g_world.materials[material].resolved + g_world.materials[material].completed;
      rebuild |= group.mesh && resolved != group.builtResolved;
    }
    if (rebuild)
      unplaceBrushModel(index);
    for (auto &[key, group] : brush.groups)
      build(group);
  }
  for (auto &[key, group] : g_world.overlayGroups)
    build(group);
  for (auto &[key, group] : g_world.layerGroups)
    build(group, true);
  // Detail sprites wait for their texture (untextured, they were white
  // cards): until then the engine's draws of them stay (providesDetailSprites).
  g_world.detailMeshes = 0;
  for (auto &[key, group] : g_world.detailGroups) {
    build(group, true);
    g_world.detailMeshes += group.mesh != nullptr;
  }
  // The detail props within the cut. They come and go as the camera moves
  // without changing the instances' version: a kept scene shows and hides
  // their instances (showDetail), a recorded batch leaves them out and they
  // are drawn after it (drawDetail).
  std::vector<uint32_t> detailChanged;
  cutDetail(eye, detailChanged);
  // Brush entities are scene instances whatever happens to the map's below:
  // DrawSceneInstancesEXT runs once every frame while there are any.
  placeBrushEntities(eye);
  struct SceneDrawn {
    uint64_t frame;
    ~SceneDrawn() {
      static const auto drawScene =
          sceneFunction<PFN_remixapi_DrawSceneInstancesEXT>("remixapi_DrawSceneInstancesEXT");
      if (drawScene && !g_world.brushInstances.empty() && g_world.sceneDrawnFrame != frame) {
        drawScene(nullptr);
        g_world.sceneDrawnFrame = frame;
      }
    }
  } sceneDrawn{frame};
  const auto drawDetail = [&] {
    for (const auto &unit : g_world.detailUnits)
      if (unit.shown)
        describeDetail(unit, [&](const remixapi_InstanceInfo &info) { api.DrawInstance(&info); });
  };
  // The instances below change rarely: once the submission has been stable
  // for a while it is recorded as a bridge batch (openremix_bridge_*) and
  // replayed with one command per frame instead of thousands of DrawInstance
  // encodings. OPENREMIX_PROXY_BSP_BATCH=0 always submits directly.
  using BeginFn = remixapi_ErrorCode(REMIXAPI_CALL *)(void);
  using BatchFn = remixapi_ErrorCode(REMIXAPI_CALL *)(uint64_t);
  static const HMODULE bridge = GetModuleHandleW(L"remix_bridge.dll");
  static const bool batchEnabled = [] {
    char v[8] = {};
    return !(GetEnvironmentVariableA("OPENREMIX_PROXY_BSP_BATCH", v, sizeof(v)) && v[0] == '0');
  }();
  // Scene instances, where the runtime (or the bridge) has them, take the
  // place of batches: the runtime keeps those, a batch is replayed by the host.
  static const auto beginRecording =
      bridge && batchEnabled && !sceneFunction<PFN_remixapi_AddSceneInstancesEXT>("remixapi_AddSceneInstancesEXT")
          ? reinterpret_cast<BeginFn>(GetProcAddress(bridge, "openremix_bridge_BeginRecording"))
          : nullptr;
  static const auto endRecording =
      bridge ? reinterpret_cast<BatchFn>(GetProcAddress(bridge, "openremix_bridge_EndRecording")) : nullptr;
  static const auto replayBatch =
      bridge ? reinterpret_cast<BatchFn>(GetProcAddress(bridge, "openremix_bridge_ReplayBatch")) : nullptr;
  if (g_world.submitVersion != g_world.stableVersion) {
    g_world.stableVersion = g_world.submitVersion;
    g_world.stableSince = frame;
  }
  if (g_world.batchValid && g_world.batchVersion == g_world.submitVersion && replayBatch &&
      replayBatch(kBatchId) == REMIXAPI_ERROR_CODE_SUCCESS) {
    drawDetail();
    ++g_world.replayedFrames;
    return;
  }
  g_world.batchValid = false;
  // In process there is no bridge: the stable submission becomes the
  // runtime's scene instances, added once and drawn by one call a frame. The
  // map is thousands of instances, and describing each to the runtime every
  // frame was a quarter of the frame (gm_voidplaces: 8200 instances, 4.8 ms).
  static const auto addScene =
      batchEnabled ? sceneFunction<PFN_remixapi_AddSceneInstancesEXT>("remixapi_AddSceneInstancesEXT") : nullptr;
  static const auto drawScene = sceneFunction<PFN_remixapi_DrawSceneInstancesEXT>("remixapi_DrawSceneInstancesEXT");
  if (g_world.sceneValid && g_world.sceneVersion == g_world.submitVersion && drawScene) {
    if (!detailChanged.empty())
      showDetail(&detailChanged);
    if (drawScene(nullptr) == REMIXAPI_ERROR_CODE_SUCCESS) {
      g_world.sceneDrawnFrame = frame;
      ++g_world.replayedFrames;
      return;
    }
  }
  dropSceneInstances();
  const bool keep = addScene && drawScene && frame - g_world.stableSince >= 30 &&
                    g_world.sceneVersion != g_world.submitVersion;
  bool kept = keep;
  // An instance of the map: the runtime keeps it, or it is drawn this frame.
  const auto draw = [&](const remixapi_InstanceInfo &info) {
    uint64_t instance = 0;
    if (!keep)
      api.DrawInstance(&info);
    else if (addScene(&info, 1, &instance) == REMIXAPI_ERROR_CODE_SUCCESS) {
      g_world.sceneInstances.push_back(instance);
      if (!(info.categoryFlags & REMIXAPI_INSTANCE_CATEGORY_BIT_SKY))
        g_world.bakeInstances.push_back(instance);
    } else
      kept = false;
    return instance;
  };
  const auto captureCharts = [&](uint64_t retained, const auto &group, bool resolvedOnly = false) {
    if (!retained || group.sky)
      return;
    uint32_t surfaceIndex = 0;
    for (const auto &[material, geometry] : group.surfaces) {
      if (geometry.indices.empty() || geometry.vertices.empty() ||
          (resolvedOnly && !g_world.materials[material].resolved))
        continue;
      for (const auto &chart : geometry.lightmaps)
        g_world.bakeCharts.push_back({retained, surfaceIndex, 0, chart.firstIndex,
                                     uint32_t(chart.texcoords.size() / 2), chart.width, chart.height,
                                     chart.texcoords.data()});
      ++surfaceIndex;
    }
  };
  // What the camera does not see of the map (cameraCullFlags).
  const uint32_t cullEnabled = cameraCullFlags();
  auto &cullStats = g_world.cull;
  cullStats.backFaces = cullStats.visibility = cullStats.twoSided = cullStats.skybox = cullStats.instances = 0;
  // Chains the camera culling of an instance in front of info.pNext.
  // And the backdrop role of 3D skybox geometry (1) or the group's own
  // (Group::backdrop), where the backdrop is on.
  std::deque<remixapi_InstanceInfoBackdropEXT> backdropRoles;
  auto cameraCulling = [&](remixapi_InstanceInfo &info, remixapi_InstanceInfoCameraCullingEXT &culling, bool noCull,
                           bool skybox, uint8_t role = 0) {
    if (g_world.backdrop && (role || skybox)) {
      auto &backdrop = backdropRoles.emplace_back();
      backdrop = {};
      backdrop.sType = REMIXAPI_STRUCT_TYPE_INSTANCE_INFO_BACKDROP_EXT;
      backdrop.role = role ? role : uint32_t(REMIXAPI_INSTANCE_BACKDROP_GEOMETRY_EXT);
      backdrop.pNext = info.pNext;
      info.pNext = &backdrop;
    }
    culling = {};
    culling.sType = REMIXAPI_STRUCT_TYPE_INSTANCE_INFO_CAMERA_CULLING_EXT;
    culling.flags = cullEnabled & ~((noCull ? uint32_t(REMIXAPI_INSTANCE_CAMERA_CULL_BACK_FACES_EXT) : 0u) |
                                    (skybox ? uint32_t(REMIXAPI_INSTANCE_CAMERA_CULL_VISIBILITY_EXT) : 0u));
    ++cullStats.instances;
    cullStats.twoSided += noCull;
    cullStats.skybox += skybox;
    cullStats.backFaces += (culling.flags & REMIXAPI_INSTANCE_CAMERA_CULL_BACK_FACES_EXT) != 0;
    cullStats.visibility += (culling.flags & REMIXAPI_INSTANCE_CAMERA_CULL_VISIBILITY_EXT) != 0;
    if (!culling.flags)
      return;
    culling.pNext = info.pNext;
    info.pNext = &culling;
  };
  const bool record = beginRecording && endRecording && replayBatch && frame - g_world.stableSince >= 30 &&
                      g_world.batchVersion != g_world.submitVersion &&
                      beginRecording() == REMIXAPI_ERROR_CODE_SUCCESS;
  // Second layers of displacements: decal sheets over the first layer, their
  // coverage the vertex alpha alone (the texture's own alpha is not opacity).
  for (auto &[key, group] : g_world.layerGroups) {
    if (!group.mesh)
      continue;
    remixapi_InstanceInfoBlendEXT blend = {};
    blend.sType = REMIXAPI_STRUCT_TYPE_INSTANCE_INFO_BLEND_EXT;
    blend.alphaTestCompareOp = 7;
    blend.alphaBlendEnabled = 1;
    blend.srcColorBlendFactor = blend.srcAlphaBlendFactor = 6; // SRC_ALPHA
    blend.dstColorBlendFactor = blend.dstAlphaBlendFactor = 7; // ONE_MINUS_SRC_ALPHA
    blend.writeMask = 15;
    blend.textureAlphaOperation = 1; // select argument 1: the vertex alpha
    blend.textureAlphaArg1Source = 2;
    // Rasterized, the second layer is drawn before the overlays on it (2
    // below): by the depth of their meshes' centres the two changed places
    // as the camera turned, the sand over the paper on it and under it.
    remixapi_InstanceInfoRasterOrderEXT order{REMIXAPI_STRUCT_TYPE_INSTANCE_INFO_RASTER_ORDER_EXT, &blend, 1};
    remixapi_InstanceInfo info = {};
    info.sType = REMIXAPI_STRUCT_TYPE_INSTANCE_INFO;
    remixapi_InstanceIdentityEXT identity = {};
    identity.sType = REMIXAPI_STRUCT_TYPE_INSTANCE_IDENTITY_EXT;
    identity.pNext = &order;
    identity.instanceId = group.id;
    identity.classification = REMIXAPI_INSTANCE_STATIC_EXT;
    identity.rasterVisible = 1;
    info.pNext = &identity;
    info.mesh = group.mesh;
    info.categoryFlags = REMIXAPI_INSTANCE_CATEGORY_BIT_DECAL_STATIC |
                         REMIXAPI_INSTANCE_CATEGORY_BIT_TERRAIN |
                         (group.sky ? REMIXAPI_INSTANCE_CATEGORY_BIT_SKY : 0);
    info.transform.matrix[0][0] = info.transform.matrix[1][1] = info.transform.matrix[2][2] = 1;
    info.doubleSided = 1;
    // Paint is seen from its face's front only, and where its face is.
    remixapi_InstanceInfoCameraCullingEXT culling;
    cameraCulling(info, culling, group.noCull, group.skybox);
    captureCharts(draw(info), group, true);
  }
  // Overlays: static decals, blended over the surface below.
  for (auto &[key, group] : g_world.overlayGroups) {
    if (!group.mesh)
      continue;
    remixapi_InstanceInfoBlendEXT blend = {};
    blend.sType = REMIXAPI_STRUCT_TYPE_INSTANCE_INFO_BLEND_EXT;
    blend.alphaTestCompareOp = 7;
    blend.alphaBlendEnabled = 1;
    // VkBlendFactor: SRC_ALPHA 6, ONE_MINUS_SRC_ALPHA 7, DST_COLOR 4, SRC_COLOR 2.
    // ONE 1.
    blend.srcColorBlendFactor = group.modulate ? 4 : 6;
    blend.dstColorBlendFactor = group.modulate ? 2 : group.additive ? 1 : 7;
    blend.srcAlphaBlendFactor = blend.srcColorBlendFactor;
    blend.dstAlphaBlendFactor = blend.dstColorBlendFactor;
    blend.writeMask = 15;
    // (Over the second layers of displacements, 1 above.)
    remixapi_InstanceInfoRasterOrderEXT order{REMIXAPI_STRUCT_TYPE_INSTANCE_INFO_RASTER_ORDER_EXT, &blend, 2};
    remixapi_InstanceInfo info = {};
    info.sType = REMIXAPI_STRUCT_TYPE_INSTANCE_INFO;
    remixapi_InstanceIdentityEXT identity = {};
    identity.sType = REMIXAPI_STRUCT_TYPE_INSTANCE_IDENTITY_EXT;
    identity.pNext = &order;
    identity.instanceId = group.additive ? 0 : group.id;
    identity.classification = group.additive ? REMIXAPI_INSTANCE_RASTER_ONLY_EXT : REMIXAPI_INSTANCE_STATIC_EXT;
    identity.rasterVisible = 1;
    info.pNext = &identity;
    info.mesh = group.mesh;
    info.categoryFlags = REMIXAPI_INSTANCE_CATEGORY_BIT_DECAL_STATIC | (group.sky ? REMIXAPI_INSTANCE_CATEGORY_BIT_SKY : 0);
    info.transform.matrix[0][0] = info.transform.matrix[1][1] = info.transform.matrix[2][2] = 1;
    info.doubleSided = 1;
    // Paint is seen from its face's front only, and where its face is.
    remixapi_InstanceInfoCameraCullingEXT culling;
    cameraCulling(info, culling, group.noCull, group.skybox);
    draw(info);
  }
  for (auto &[key, group] : g_world.groups) {
    if (!group.mesh)
      continue;
    // The material's alpha state comes from the instance (useDrawCallAlphaState).
    remixapi_InstanceInfoBlendEXT blend = {};
    blend.sType = REMIXAPI_STRUCT_TYPE_INSTANCE_INFO_BLEND_EXT;
    blend.alphaTestEnabled = group.alphaTest;
    blend.alphaTestReferenceValue = group.alphaRef;
    blend.alphaTestCompareOp = group.alphaTest ? 6 : 7; // VK_COMPARE_OP_GREATER_OR_EQUAL : ALWAYS
    remixapi_InstanceIdentityEXT identity = {};
    identity.sType = REMIXAPI_STRUCT_TYPE_INSTANCE_IDENTITY_EXT;
    identity.pNext = &blend;
    identity.instanceId = group.id;
    identity.classification = REMIXAPI_INSTANCE_STATIC_EXT;
    identity.rasterVisible = 1;
    remixapi_InstanceInfo info = {};
    info.sType = REMIXAPI_STRUCT_TYPE_INSTANCE_INFO;
    // 3D skybox geometry is drawn by the sky camera, like the engine's.
    info.pNext = group.sky ? static_cast<void *>(&blend) : static_cast<void *>(&identity);
    info.mesh = group.mesh;
    info.categoryFlags = group.categories | (group.sky ? REMIXAPI_INSTANCE_CATEGORY_BIT_SKY : 0);
    info.transform.matrix[0][0] = info.transform.matrix[1][1] = info.transform.matrix[2][2] = 1;
    info.doubleSided = 1;
    remixapi_InstanceInfoCameraCullingEXT culling;
    cameraCulling(info, culling, group.noCull, group.skybox, group.backdrop);
    const auto retained = draw(info);
    captureCharts(retained, group);
  }
  // Detail props: a kept scene gets them all and hides those beyond the cut
  // (below); a recording leaves them out; else those within it are drawn.
  if (!record)
    for (auto &unit : g_world.detailUnits) {
      unit.scene.clear();
      if (!keep && !unit.shown)
        continue;
      describeDetail(unit, [&](const remixapi_InstanceInfo &info) {
        if (const uint64_t handle = draw(info)) {
          unit.scene.push_back(handle);
          // Not bake content: the distance cut hides units as the camera
          // moves, and the runtime refuses a bake scene holding a hidden
          // instance. Grass and pebbles don't shape the map's lighting.
          if (!g_world.bakeInstances.empty() && g_world.bakeInstances.back() == handle)
            g_world.bakeInstances.pop_back();
        }
      });
    }
  for (const auto &prop : g_world.props) {
    if (prop.skybox || prop.detail)
      continue;
    for (const auto &part : prop.model->parts)
      describePropPart(prop, part, [&](remixapi_InstanceInfo &info, const Material &m) {
        remixapi_InstanceInfoCameraCullingEXT culling;
        cameraCulling(info, culling, m.noCull, prop.skyTraced);
        draw(info);
      });
  }
  if (keep) {
    // Attempted once per version: a refused instance leaves the map to
    // DrawInstance (from the next frame; this one draws what was kept).
    g_world.sceneVersion = g_world.submitVersion;
    g_world.sceneValid = kept;
    ++g_world.recordings;
    showDetail(nullptr);
    drawScene(nullptr);
    g_world.sceneDrawnFrame = frame;
    if (!kept)
      dropSceneInstances();
  }
  if (record) {
    // Attempted once per version: a failed recording is not retried.
    g_world.batchVersion = g_world.submitVersion;
    g_world.batchValid = endRecording(kBatchId) == REMIXAPI_ERROR_CODE_SUCCESS;
    ++g_world.recordings;
    drawDetail();
  }
}

bool waterAt(const float eye[3], float color[3], float &distance, float *fogEnd) {
  if (!g_active || g_world.leafWater.empty())
    return false;
  int index = 0;
  for (int guard = 0; index >= 0 && guard < 4096; ++guard) {
    if (size_t(index) >= g_world.nodes.size() || size_t(g_world.nodes[index].plane) >= g_world.planes.size())
      return false;
    const auto &plane = g_world.planes[g_world.nodes[index].plane];
    index = g_world.nodes[index].children[dot(plane.normal, eye) - plane.dist >= 0 ? 0 : 1];
  }
  const int leaf = index < 0 ? -1 - index : -1;
  if (leaf < 0 || size_t(leaf) >= g_world.leafWater.size() || g_world.leafWater[size_t(leaf)] < 0)
    return false;
  const Material &m = g_world.materials[size_t(g_world.leafWater[size_t(leaf)])];
  std::memcpy(color, m.waterColor, sizeof(m.waterColor));
  distance = m.waterDistance;
  if (fogEnd)
    *fogEnd = m.waterFogEnd;
  return distance > 0;
}

int areaAt(const float p[3]) {
  int index = 0;
  for (int guard = 0; index >= 0 && guard < 4096; ++guard) {
    if (size_t(index) >= g_world.nodes.size() || size_t(g_world.nodes[index].plane) >= g_world.planes.size())
      return -1;
    const auto &plane = g_world.planes[g_world.nodes[index].plane];
    index = g_world.nodes[index].children[dot(plane.normal, p) - plane.dist >= 0 ? 0 : 1];
  }
  const int leaf = index < 0 ? -1 - index : -1;
  return leaf >= 0 && size_t(leaf) < g_world.leafAreas.size() ? g_world.leafAreas[leaf] : -1;
}

bool isBakedBrushEntity(const float *a, const float *b, const float *c) {
  if (!g_active || g_world.lodCorners.empty())
    return false;
  for (const float *p : {a, b, c})
    if (!g_world.lodCorners.count(cornerKey(p)))
      return false;
  return true;
}

bool takeBrushEntity(const void *entity, int firstFace, int numFaces, const float origin[3], const float angles[3],
                     bool place) {
  // Nothing placed lately (no map, the BSP world off, no scene instances):
  // the engine keeps drawing them.
  if (GetTickCount64() - g_brushPlacedTick.load(std::memory_order_relaxed) > 500)
    return false;
  for (int k = 0; k < 3; ++k)
    if (!std::isfinite(origin[k]) || !std::isfinite(angles[k]))
      return false;
  std::lock_guard<std::mutex> lock(g_brushLock);
  if (!g_brushIndex)
    return false;
  const auto found = g_brushIndex->byFirstFace.find(firstFace);
  if (found == g_brushIndex->byFirstFace.end() || found->second.numFaces != numFaces || !found->second.ready)
    return false;
  const struct {
    const void *entity;
    int64_t model;
  } named = {entity, found->second.model};
  const uint64_t key = XXH3_64bits(&named, sizeof(named));
  if (!place) {
    const auto drawn = g_brushSeen.find(key);
    return drawn != g_brushSeen.end() &&
           g_brushGeneration.load(std::memory_order_relaxed) - drawn->second.generation <= 2;
  }
  BrushSeen &seen = g_brushSeen[key];
  seen.model = found->second.model;
  seen.generation = g_brushGeneration.load(std::memory_order_relaxed);
  BrushPlace &placed = seen.places[seen.generation % std::size(seen.places)];
  placed.generation = seen.generation;
  angleMatrix(angles, origin, placed.transform);
  g_brushTaken.fetch_add(1, std::memory_order_relaxed);
  return true;
}

uint32_t brushViewBegan() { return uint32_t(g_brushGeneration.fetch_add(1, std::memory_order_relaxed) + 1); }
void brushViewReached(uint32_t view) { g_brushReached.store(view, std::memory_order_relaxed); }

bool isStaticProp(const float *modelRows, const float eye[3], bool blended) {
  if (!g_active || g_world.props.empty())
    return false;
  // A view from inside the 3D skybox (its camera's area): the engine draws
  // the skybox's props; a placement it draws there is a skybox prop.
  // The eye's area changes only when the camera moves: one tree walk per view.
  static float lastEye[3] = {NAN, NAN, NAN};
  static bool lastSkyView = false;
  if (std::memcmp(lastEye, eye, sizeof(lastEye)) != 0) {
    std::memcpy(lastEye, eye, sizeof(lastEye));
    lastSkyView = g_world.skyArea >= 0 && areaAt(eye) == g_world.skyArea;
  }
  const bool skyView = lastSkyView;
  // The engine's own draw of a prop of the path-traced skybox, which has it
  // already (or left it out: a stand-in of the map). Not a blended draw of a
  // model with parts left to the engine: that is one of them.
  if (skyView && g_world.skyTraced) {
    for (const auto &placed : g_world.skyPropRows) {
      bool same = true;
      for (int k = 0; k < 12 && same; ++k)
        same = std::fabs(placed.rows[k] - modelRows[k]) < (k % 4 == 3 ? .1f : 2e-3f);
      if (same)
        return !blended || placed.whole;
    }
    return false;
  }
  // A model is drawn as several consecutive draws with the same placement:
  // the last answer stands while placement, view and the props' skybox flags
  // are unchanged.
  static float lastRows[12] = {NAN};
  static bool lastSkyViewForRows = false, lastResult = false;
  static uint64_t lastVersion = ~0ull;
  if (!blended && std::memcmp(lastRows, modelRows, sizeof(lastRows)) == 0 && lastSkyViewForRows == skyView &&
      lastVersion == g_world.submitVersion)
    return lastResult;
  auto remember = [&](bool result) {
    if (blended)
      return result; // (asked by Source Filmmaker alone: the answer is the opaque draws')
    std::memcpy(lastRows, modelRows, sizeof(lastRows));
    lastSkyViewForRows = skyView;
    lastVersion = g_world.submitVersion;
    return lastResult = result;
  };
  const float origin[3] = {modelRows[3], modelRows[7], modelRows[11]};
  // The origin's cell, and its neighbors only within the match tolerance of
  // a cell boundary.
  bool nearEdge = false;
  for (float v : origin) {
    const float f = v / 64 - std::floor(v / 64);
    nearEdge |= f * 64 < .5f || f * 64 > 63.5f;
  }
  uint64_t checked[8];
  int n = 0;
  for (int corner = 0; corner < (nearEdge ? 8 : 1); ++corner) {
    const float probe[3] = {origin[0] + (corner & 1 ? .5f : -.5f), origin[1] + (corner & 2 ? .5f : -.5f),
                            origin[2] + (corner & 4 ? .5f : -.5f)};
    const uint64_t cell = nearEdge ? propCell(probe) : propCell(origin);
    if (std::find(checked, checked + n, cell) != checked + n)
      continue;
    checked[n++] = cell;
    auto it = g_world.propCells.find(cell);
    if (it == g_world.propCells.end())
      continue;
    for (uint32_t index : it->second) {
      const auto &t = g_world.props[index].transform;
      bool same = true;
      for (int r = 0; r < 3 && same; ++r)
        for (int c = 0; c < 4 && same; ++c)
          same = std::fabs(t[r][c] - modelRows[r * 4 + c]) < (c == 3 ? .1f : 2e-3f);
      if (same) {
        if (skyView) {
          if (!g_world.props[index].skybox) {
            g_world.props[index].skybox = true;
            ++g_world.submitVersion;
          }
          return remember(false);
        }
        // A blended draw: of a model built whole here (the engine blends
        // what its material only alpha tests, or fades the prop out), not of
        // one with parts left to the engine (those parts).
        if (blended && g_world.props[index].model && g_world.props[index].model->engineParts)
          return false;
        return remember(!g_world.props[index].skybox);
      }
    }
  }
  return remember(false);
}

int staticPropNear(const float *modelRows) {
  if (!g_active || g_world.props.empty())
    return 0;
  const float origin[3] = {modelRows[3], modelRows[7], modelRows[11]};
  uint64_t checked[8];
  int n = 0, best = 0;
  for (int corner = 0; corner < 8; ++corner) {
    const float probe[3] = {origin[0] + (corner & 1 ? 1.f : -1.f), origin[1] + (corner & 2 ? 1.f : -1.f),
                            origin[2] + (corner & 4 ? 1.f : -1.f)};
    const uint64_t cell = propCell(probe);
    if (std::find(checked, checked + n, cell) != checked + n)
      continue;
    checked[n++] = cell;
    auto it = g_world.propCells.find(cell);
    if (it == g_world.propCells.end())
      continue;
    for (uint32_t index : it->second) {
      const auto &t = g_world.props[index].transform;
      bool at = true, same = true;
      for (int r = 0; r < 3; ++r)
        for (int c = 0; c < 4; ++c) {
          const float d = std::fabs(t[r][c] - modelRows[r * 4 + c]);
          if (c == 3)
            at = at && d < 1.f, same = same && d < .1f;
          else
            same = same && d < 2e-3f;
        }
      if (at && same)
        return g_world.props[index].skybox ? 2 : 1;
      if (at)
        best = 3;
    }
  }
  return best;
}

// Whether a view's camera is inside the 3D skybox (its camera's area); the
// tree walk is done once per camera position.
static bool skyView(const float eye[3]) {
  static float lastEye[3] = {NAN, NAN, NAN};
  static bool last = false;
  if (std::memcmp(lastEye, eye, sizeof(lastEye)) != 0) {
    std::memcpy(lastEye, eye, sizeof(lastEye));
    last = g_world.skyArea >= 0 && areaAt(eye) == g_world.skyArea;
  }
  return last;
}

bool tracedSkyboxView(const float eye[3]) { return g_active && g_world.skyTraced && skyView(eye); }

bool providesDetailSprites(const float eye[3]) {
  // The sky view's sprites are the 3D skybox's, which loadDetail leaves out.
  if (!g_active || !g_world.detailMeshes || skyView(eye))
    return false;
  ++g_world.detail.droppedSprites;
  return true;
}

bool isDetailModel(const float *modelRows, const float eye[3]) {
  if (!g_active || g_world.detailModelCells.empty() || skyView(eye))
    return false;
  // A model is several consecutive draws at one placement.
  static float lastRows[12] = {NAN};
  static bool lastResult = false;
  if (std::memcmp(lastRows, modelRows, sizeof(lastRows)) == 0) {
    g_world.detail.droppedModels += lastResult;
    return lastResult;
  }
  std::memcpy(lastRows, modelRows, sizeof(lastRows));
  lastResult = false;
  const float origin[3] = {modelRows[3], modelRows[7], modelRows[11]};
  uint64_t checked[8];
  int n = 0;
  for (int corner = 0; corner < 8 && !lastResult; ++corner) {
    const float probe[3] = {origin[0] + (corner & 1 ? .5f : -.5f), origin[1] + (corner & 2 ? .5f : -.5f),
                            origin[2] + (corner & 4 ? .5f : -.5f)};
    const uint64_t cell = propCell(probe);
    if (std::find(checked, checked + n, cell) != checked + n)
      continue;
    checked[n++] = cell;
    const auto it = g_world.detailModelCells.find(cell);
    if (it == g_world.detailModelCells.end())
      continue;
    for (uint32_t index : it->second) {
      const auto &t = g_world.props[index].transform;
      bool same = true;
      for (int r = 0; r < 3 && same; ++r)
        for (int c = 0; c < 4 && same; ++c)
          same = std::fabs(t[r][c] - modelRows[r * 4 + c]) < (c == 3 ? .1f : 2e-3f);
      if (same) {
        lastResult = true;
        break;
      }
    }
  }
  g_world.detail.droppedModels += lastResult;
  return lastResult;
}

const Occluders &occluders() {
  static const Occluders none;
  if (!g_active)
    return none;
  auto &o = g_world.occluders;
  if (g_world.occludersBuilt)
    return o;
  g_world.occludersBuilt = true;
  static uint64_t version = 0;
  o = Occluders{};
  o.version = ++version;
  auto add = [&](const float *positions, size_t vertexCount, size_t stride, const std::vector<uint32_t> &indices,
                 const float (*transform)[4]) {
    const uint32_t base = uint32_t(o.positions.size() / 3);
    for (size_t v = 0; v < vertexCount; ++v) {
      const float *p = positions + v * stride;
      if (transform)
        for (int r = 0; r < 3; ++r)
          o.positions.push_back(transform[r][0] * p[0] + transform[r][1] * p[1] + transform[r][2] * p[2] +
                                transform[r][3]);
      else
        o.positions.insert(o.positions.end(), {p[0], p[1], p[2]});
    }
    for (uint32_t i : indices)
      o.indices.push_back(base + i);
  };
  // Opaque surfaces only: alpha-tested ones (fences, foliage) and water let
  // light through.
  auto opaque = [](int material) {
    const auto &m = g_world.materials[size_t(material)];
    return !m.alphaTest && !m.owned;
  };
  static_assert(sizeof(remixapi_HardcodedVertex) % sizeof(float) == 0);
  for (const auto &[key, group] : g_world.groups) {
    // (Backdrop portals and the skybox's pieces behind them block no light.)
    if (group.sky || group.backdrop >= 2)
      continue;
    for (const auto &[material, geometry] : group.surfaces)
      if (opaque(int(material)))
        add(geometry.vertices.front().position, geometry.vertices.size(),
            sizeof(remixapi_HardcodedVertex) / sizeof(float), geometry.indices, nullptr);
  }
  for (const auto &prop : g_world.props) {
    const float origin[3] = {prop.transform[0][3], prop.transform[1][3], prop.transform[2][3]};
    if (prop.skybox || (g_world.skyArea >= 0 && areaAt(origin) == g_world.skyArea))
      continue;
    for (const auto &part : prop.model->parts)
      if (part.material >= 0 && opaque(part.material) && !part.positions.empty())
        add(part.positions.data(), part.positions.size() / 3, 3, part.indices, prop.transform);
  }
  return o;
}

const std::vector<Light> &lights() {
  static const std::vector<Light> none;
  return g_active ? g_world.lights : none;
}

bool providesLight(int type, const float position[3], const float direction[3]) {
  if (!g_active)
    return false;
  for (const auto &l : g_world.lights) {
    // A position is one light whatever the engine calls it: it hands surface
    // (texture) lights to models as points or as spots, and a styled one's
    // colour changes every frame (kept as its own light, that copy was a new
    // light each frame).
    if ((l.type == 2) != (type == 2))
      continue;
    if (type == 2 ? dot(l.direction, direction) > 0.9999f
                  : std::fabs(l.sourcePosition[0] - position[0]) < .01f &&
                        std::fabs(l.sourcePosition[1] - position[1]) < .01f &&
                        std::fabs(l.sourcePosition[2] - position[2]) < .01f)
      return true;
  }
  return false;
}

bool modelStrips(const std::string &path, std::vector<ModelStrip> &out, bool dx90Bones) {
  out.clear();
  std::vector<uint8_t> mdl, vvd, vtx;
  const std::string base = path.substr(0, path.size() - 4);
  if (!fs::read(path, mdl) || !fs::read(base + ".vvd", vvd) ||
      !(dx90Bones ? fs::read(base + ".dx90.vtx", vtx) : readModelStrips(base, vtx)) || mdl.size() < 240 ||
      vvd.size() < 64 || vtx.size() < 36)
    return false;
  // The hardware bone slots' studio bones (dx90Bones), as the strips change them.
  std::array<int16_t, 256> state;
  state.fill(-1);
  // VVD: LOD 0 vertices through the fixup table (as loadPropModel).
  const int32_t numFixups = i32(vvd, 48), fixupStart = i32(vvd, 52), vertexStart = i32(vvd, 56);
  std::vector<uint32_t> vertexMap;
  if (numFixups > 0) {
    for (int f = 0; f < numFixups; ++f) {
      const size_t at = size_t(fixupStart) + size_t(f) * 12;
      const int32_t lod = i32(vvd, at), source = i32(vvd, at + 4), count = i32(vvd, at + 8);
      if (lod >= 0 && source >= 0 && count >= 0)
        for (int32_t v = 0; v < count; ++v)
          vertexMap.push_back(uint32_t(source + v));
    }
  } else {
    for (int32_t v = 0; v < i32(vvd, 16); ++v)
      vertexMap.push_back(uint32_t(v));
  }
  auto position = [&](uint32_t index) -> const uint8_t * {
    if (index >= vertexMap.size())
      return nullptr;
    const size_t at = size_t(vertexStart) + size_t(vertexMap[index]) * 48 + 16;
    return at + 12 <= vvd.size() ? vvd.data() + at : nullptr;
  };
  const int32_t numBodyParts = i32(mdl, 232), bodyPartIndex = i32(mdl, 236);
  const int32_t vtxBodyParts = i32(vtx, 28), vtxBodyPartOffset = i32(vtx, 32);
  for (int b = 0; b < numBodyParts && b < vtxBodyParts; ++b) {
    const size_t bodyPart = size_t(bodyPartIndex) + size_t(b) * 16; // mstudiobodyparts_t
    const int32_t numModels = i32(mdl, bodyPart + 4);
    const size_t vtxBody = size_t(vtxBodyPartOffset) + size_t(b) * 8;
    const int32_t vtxModels = i32(vtx, vtxBody);
    for (int k = 0; k < numModels && k < vtxModels; ++k) {
      const size_t model = bodyPart + i32(mdl, bodyPart + 12) + size_t(k) * 148; // mstudiomodel_t
      const int32_t numMeshes = i32(mdl, model + 72);
      const size_t meshIndex = model + i32(mdl, model + 76);
      const int32_t modelVertex = i32(mdl, model + 84) / 48;
      const size_t vtxModel = vtxBody + i32(vtx, vtxBody + 4) + size_t(k) * 8;
      if (i32(vtx, vtxModel) < 1)
        continue;
      const size_t vtxLod = vtxModel + i32(vtx, vtxModel + 4);
      const int32_t vtxMeshes = i32(vtx, vtxLod);
      const size_t vtxMeshOffset = vtxLod + i32(vtx, vtxLod + 4);
      for (int m = 0; m < numMeshes && m < vtxMeshes; ++m) {
        const int32_t meshVertex = i32(mdl, meshIndex + size_t(m) * 116 + 12);
        const size_t vtxMesh = vtxMeshOffset + size_t(m) * 9;
        const int32_t numGroups = i32(vtx, vtxMesh);
        const size_t groupOffset = vtxMesh + i32(vtx, vtxMesh + 4);
        for (int g = 0; g < numGroups; ++g) {
          const size_t group = groupOffset + size_t(g) * 25;
          const int32_t numVerts = i32(vtx, group), vertOffset = i32(vtx, group + 4),
                        numIndices = i32(vtx, group + 8), indexOffset = i32(vtx, group + 12),
                        numStrips = i32(vtx, group + 16), stripOffset = i32(vtx, group + 20);
          if (numVerts <= 0 || numIndices <= 0)
            continue;
          std::vector<const uint8_t *> positions(static_cast<size_t>(numVerts));
          bool ok = true;
          for (int v = 0; v < numVerts && ok; ++v) {
            uint16_t original = 0;
            ok = get(vtx, group + vertOffset + size_t(v) * 9 + 4, original) &&
                 (positions[v] = position(uint32_t(modelVertex + meshVertex + original))) != nullptr;
          }
          std::vector<uint16_t> indices(static_cast<size_t>(numIndices));
          for (int i = 0; i < numIndices && ok; ++i)
            ok = get(vtx, group + indexOffset + size_t(i) * 2, indices[i]) && indices[i] < numVerts;
          if (!ok)
            continue;
          for (int st = 0; st < numStrips; ++st) {
            const size_t strip = group + stripOffset + size_t(st) * 27;
            const int32_t count = i32(vtx, strip), first = i32(vtx, strip + 4);
            uint8_t flags = 0;
            get(vtx, strip + 18, flags);
            // StripHeader_t: its BoneStateChangeHeader_t (hardware slot, studio bone) list.
            const int32_t changes = i32(vtx, strip + 19), changeOffset = i32(vtx, strip + 23);
            for (int32_t c = 0; dx90Bones && c < changes && c < 256; ++c) {
              const size_t change = strip + size_t(changeOffset) + size_t(c) * 8;
              if (change + 8 > vtx.size())
                break;
              const int32_t slot = i32(vtx, change), bone = i32(vtx, change + 4);
              if (slot >= 0 && slot < 256 && bone >= 0 && bone < 32768)
                state[size_t(slot)] = int16_t(bone);
            }
            if (count < 3 || first < 0 || first + count > numIndices || (flags & 2))
              continue;
            const auto begin = indices.begin() + first, end = begin + count;
            const auto [lo, hi] = std::minmax_element(begin, end);
            const uint16_t low = *lo, high = *hi;
            if (low == high)
              continue;
            // dxvk::geometryHash of the draw (as loadPropModel's).
            std::vector<uint16_t> rebased(begin, end);
            for (auto &i : rebased)
              i = uint16_t(i - low);
            const uint64_t indexHash = XXH3_64bits(rebased.data(), rebased.size() * 2);
            std::vector<uint16_t> referenced(begin, end);
            std::sort(referenced.begin(), referenced.end());
            referenced.erase(std::unique(referenced.begin(), referenced.end()), referenced.end());
            uint64_t positionHash = 0;
            for (uint16_t i : referenced)
              positionHash = XXH3_64bits_withSeed(positions[i], 12, positionHash);
            const uint32_t descriptor[4] = {uint32_t(count), uint32_t(high - low + 1), 3, 0};
            uint64_t descriptorHash = 0;
            for (uint32_t field : descriptor)
              descriptorHash = XXH3_64bits_withSeed(&field, 4, descriptorHash);
            ModelStrip s;
            s.indexCount = uint32_t(count);
            s.vertexCount = uint32_t(high - low + 1);
            std::memcpy(s.first, positions[*begin], 12);
            s.geometry = XXH64(&descriptorHash, 8, XXH64(&indexHash, 8, positionHash));
            if (dx90Bones) {
              size_t used = state.size();
              while (used && state[used - 1] < 0)
                --used;
              s.bones.assign(state.begin(), state.begin() + used);
            }
            out.push_back(std::move(s));
          }
        }
      }
    }
  }
  return !out.empty();
}

bool providesProp(const float *rows) {
  std::shared_ptr<const PropIndex> index;
  {
    std::lock_guard<std::mutex> lock(g_propIndexLock);
    index = g_propIndex;
  }
  if (!index || !rows)
    return false;
  const float origin[3] = {rows[3], rows[7], rows[11]};
  uint64_t checked[8];
  int n = 0;
  for (int corner = 0; corner < 8; ++corner) {
    const float probe[3] = {origin[0] + (corner & 1 ? .5f : -.5f), origin[1] + (corner & 2 ? .5f : -.5f),
                            origin[2] + (corner & 4 ? .5f : -.5f)};
    const uint64_t cell = propCell(probe);
    if (std::find(checked, checked + n, cell) != checked + n)
      continue;
    checked[n++] = cell;
    auto it = index->cells.find(cell);
    if (it == index->cells.end())
      continue;
    for (uint32_t i : it->second) {
      const auto &t = index->transforms[i];
      bool same = true;
      for (int k = 0; k < 12 && same; ++k)
        same = std::fabs(t[k] - rows[k]) < (k % 4 == 3 ? .1f : 2e-3f);
      if (same)
        return true;
    }
  }
  return false;
}

std::string materialName(uint64_t textureHash) {
  for (const auto &m : g_world.materials)
    for (uint64_t h : m.candidates)
      if (h == textureHash)
        return m.name;
  return {};
}

bool mirrorsOn() { return mirrorsEnabled(); }
bool leftToEngine(const char *materialName) {
  return materialName && *materialName && !g_world.liveMaterials.empty() &&
         g_world.liveMaterials.count(lower(materialName)) != 0;
}

bool providesWater(const char *materialName) {
  if (!g_active || !materialName || !*materialName)
    return false;
  const auto it = g_world.materialIndex.find("\x01" + lower(materialName)); // (as the map's faces name it)
  return it != g_world.materialIndex.end() && it->second >= 0 && g_world.materials[size_t(it->second)].waterBody &&
         g_world.materials[size_t(it->second)].resolved;
}

remixapi_MaterialHandle blackMaterial(const char *shader) {
  if (!shader || !g_world.api || !blackShader(lower(shader)))
    return nullptr;
  static const remixapi_MaterialHandle black = createBlack("black shader"); // for the process
  return black;
}

bool waterBottomMaterial(const char *materialName) {
  if (!materialName || !*materialName)
    return false;
  static std::unordered_map<std::string, bool> bottoms;
  const std::string key = lower(materialName);
  const auto it = bottoms.find(key);
  if (it != bottoms.end())
    return it->second;
  KeyValues kv;
  const bool bottom = loadMaterial(key, kv) && kv.values.count("$abovewater") &&
                      std::atoi(kv.values["$abovewater"].c_str()) == 0;
  bottoms.emplace(key, bottom);
  return bottom;
}

bool textureScroll(const char *materialName, const char *variable, float scroll[2]) {
  if (!materialName || !*materialName)
    return false;
  struct Scroll {
    bool found = false;
    float rate[2] = {};
  };
  static std::unordered_map<std::string, Scroll> known;
  const std::string name = lower(materialName);
  const auto [it, added] = known.try_emplace(name + '\n' + variable);
  Scroll &s = it->second;
  KeyValues kv;
  if (added && loadMaterial(name, kv)) {
    const auto &proxies = kv.blocks["proxies"];
    auto proxy = [&](const char *key) {
      const auto value = proxies.find(key);
      return value == proxies.end() ? std::string() : lower(value->second);
    };
    if (proxy("texturescroll.texturescrollvar") == variable) {
      const float rate = float(std::atof(proxy("texturescroll.texturescrollrate").c_str()));
      const float angle = float(std::atof(proxy("texturescroll.texturescrollangle").c_str())) * 3.14159265f / 180;
      s.found = std::isfinite(rate) && std::isfinite(angle);
      if (s.found) {
        s.rate[0] = rate * std::cos(angle);
        s.rate[1] = rate * std::sin(angle);
      }
    }
  }
  std::copy_n(s.rate, 2, scroll);
  return s.found;
}

remixapi_MaterialHandle mirrorMaterial(const char *materialName) {
  if (!materialName || !mirrorsEnabled())
    return nullptr;
  // By name for the process (the materials outlive maps; a handful at most).
  static std::unordered_map<std::string, remixapi_MaterialHandle> mirrors;
  const std::string key = lower(materialName);
  const auto it = mirrors.find(key);
  if (it != mirrors.end())
    return it->second;
  KeyValues kv;
  remixapi_MaterialHandle handle = nullptr;
  if (g_world.api && loadMaterial(key, kv) && kv.shader == "lightmappedreflective") {
    handle = createMirror(kv, "mirror:" + key);
    g_world.mirrorDraws += handle != nullptr;
  }
  // Without the API (no map read yet) the next draw asks again.
  if (g_world.api)
    mirrors.emplace(key, handle);
  return handle;
}

remixapi_MaterialHandle refractMaterial(const char *materialName) {
  if (!materialName || !materialName[0] || !g_world.api)
    return nullptr;
  // The map's materials, by name: made once a map, as a brush's would be.
  const int slot = materialByName(materialName, false);
  if (slot < 0 || size_t(slot) >= g_world.materials.size())
    return nullptr;
  const Material &material = g_world.materials[size_t(slot)];
  return material.requiresOwned && material.owned && material.resolved ? material.ref.handle : nullptr;
}

void dumpStatistics(FILE *out) {
  if (g_partition.result >= 0 || g_partition.clusters)
    fprintf(out, "   visibility partition: %u nodes, %u leaves, %u clusters -> %d\n", g_partition.nodes,
            g_partition.leaves, g_partition.clusters, g_partition.result);
  if (!g_active) {
    fprintf(out, "   BSP world: inactive (%s)\n", g_inactiveReason.load());
    return;
  }
  uint32_t resolved = 0, meshes = 0;
  for (auto &m : g_world.materials)
    resolved += m.resolved;
  for (auto &[key, group] : g_world.groups)
    meshes += group.mesh != nullptr;
  uint32_t propModelsLeft = 0;
  for (const auto &[key, model] : g_world.propModels)
    propModelsLeft += model.parts.empty() && model.engineParts;
  fprintf(out, "   lamps behind glass ($localrefract): %u model parts set back behind a sheet\n", g_world.lampFaces);
  fprintf(out, "   BSP materials mapped by their texture's own size, not the map's record: %u\n",
          g_world.resizedMappings);
  fprintf(out,
          "   BSP world %s: faces %u displacements %u (sky %u) triangles %u | materials %u/%zu resolved | groups %zu "
          "(meshes %u) | left to the engine: translucent %u, ignored %u | rtx.conf-ignored brush materials kept %u | sky camera %d | corners with smoothed normals %u\n"
          "   BSP static props: %zu placements (%u in the 3D skybox, %u of them told by their leaves), %zu models (%u failed, %u whole left to the engine), %u parts | overlays %u "
          "(%u triangles, %zu groups) | func_lod brushes %u (%u faces; left to the engine %u) | water materials %u | surface normal textures %u (animated %u; "
          "water optional via OPENREMIX_PROXY_WATER_NORMALS), water downward faces left out %u%s%s | mirrors (reflective glass) %u, of brush entities %u%s\n",

          g_world.map.c_str(), g_world.faces, g_world.displacements, g_world.skyFaces, g_world.triangles, resolved,
          g_world.materials.size(), g_world.groups.size(), meshes, g_world.skippedTranslucent, g_world.skippedIgnored, g_world.keptIgnored,
          int(g_world.skyCamera), g_world.smoothNormals, g_world.props.size(), g_world.skyProps, g_world.skyPropsByLeaf, g_world.propModels.size(),
          g_world.propModelsFailed, propModelsLeft, g_world.propParts, g_world.overlays, g_world.overlayTriangles,
          g_world.overlayGroups.size(), g_world.lodEntities, g_world.lodFaces, g_world.lodLeft, g_world.waterMaterials, g_world.surfaceNormalCount, g_world.surfaceNormalAnimated,

          g_world.waterDownFaces,
          g_world.surfaceNormalFailure.empty() ? "" : " | not loaded: ", g_world.surfaceNormalFailure.c_str(),
          g_world.mirrorMaterials, g_world.mirrorDraws, mirrorsEnabled() ? "" : " (off: OPENREMIX_PROXY_MIRRORS=0)");
  fprintf(out, "   Refract sheets with an animated tint: %zu, frames shown since the last dump %u\n",
          g_world.animatedTints.size(), g_tintUpdates);
  g_tintUpdates = 0;
  {
    // The engine's draws dropped since the last dump, per frame submitted.
    auto &d = g_world.detail;
    static uint64_t lastFrames = 0;
    const double frames = g_world.frames > lastFrames ? double(g_world.frames - lastFrames) : 1.0;
    lastFrames = g_world.frames;
    const bool waiting = d.material >= 0 && !g_world.materials[size_t(d.material)].resolved;
    fprintf(out,
            "   BSP detail props (dprp v%u, OPENREMIX_PROXY_BSP_DETAIL): %s | %u objects: sprites %u (%u screen-aligned, "
            "as crossed quads), shape cross %u, shape tri %u, models %u | left out: 3D skybox %u, unknown type %u, "
            "invalid %u, models not loaded or partly translucent %u | %u triangles (both faces) in %zu groups, %u "
            "meshes built%s | texture aspect %.2f | engine draws dropped per frame: detail sprite draws %.1f, detail "
            "model draws %.1f\n"
            "   BSP detail distance cut: %.0f units (cl_detaildist %.0f, cl_detailfade %.0f%s; OPENREMIX_PROXY_DETAIL_DIST "
            "/ _FADE) | units (sprite cells and models) %zu, shown %u | shown/hidden changes %llu in %llu of %.0f "
            "frames | change calls refused %llu\n",
            d.version, d.state, d.objects, d.sprites, d.screenAligned, d.crosses, d.tris, d.models, d.skippedSky,
            d.skippedType, d.skippedInvalid, d.skippedModels, d.triangles, g_world.detailGroups.size(),
            g_world.detailMeshes, waiting ? " (waiting for the sprite texture)" : "", d.textureRatio,
            double(d.droppedSprites) / frames, double(d.droppedModels) / frames, d.cut, d.dist, d.fade,
            d.controller ? ", lowered by env_detail_controller" : "", g_world.detailUnits.size(), d.shown,
            (unsigned long long)d.changes, (unsigned long long)d.changeFrames, frames, (unsigned long long)d.refused);
    d.droppedSprites = d.droppedModels = d.changes = d.changeFrames = 0;
  }
  {
    const auto &l = g_world.layers;
    uint32_t meshes = 0, waiting = 0;
    for (auto &[key, group] : g_world.layerGroups)
      meshes += group.mesh != nullptr;
    uint32_t dropped = 0;
    for (auto &[base, layer] : g_world.secondLayers) {
      waiting += layer.material >= 0 && !g_world.materials[layer.material].resolved;
      dropped += layer.material >= 0 && g_world.materials[layer.material].blendDropped;
    }
    fprintf(out,
            "   BSP second layers ($basetexture2): %u materials (%u with a PBR conversion) on %u displacements (alpha %.0f..%.0f) | layered %u: "
            "triangles first texture %u, second texture %u, blended (decal sheet, vertex alpha) %u in %zu groups (%u "
            "meshes) | not layered: alpha 0 everywhere %u, second texture without a hash %u (%u materials) | second "
            "textures not uploaded yet %u | $blendmodulatetexture: %u read (%u per texel, OPENREMIX_PROXY_BLEND_MODULATION; "
            "masks never uploaded %u), %u not read | 4-way "
            "blend materials (layers 3-4 not drawn) %u | on %u faces without a displacement (first texture only)\n%s",
            l.materials, l.converted, l.displacements, l.displacements ? l.alphaMin : 0.0f, l.alphaMax, l.layered, l.baseTriangles,
            l.secondTriangles, l.blendedTriangles, g_world.layerGroups.size(), meshes, l.flat, l.withoutTexture,
            l.noHash, waiting, l.modulated, l.perTexel, dropped, l.modulateUnread, l.fourWay, l.brushFaces, l.names.c_str());
  }
  fprintf(out, "   BSP materials with a PBR conversion:\n%s", g_world.pbrNames.c_str());
  {
    const auto &c = g_world.cull;
    fprintf(out,
            "   BSP camera culling (camera rays only; OPENREMIX_PROXY_BSP_CULL_BACKFACES / _PVS): instances %u: back "
            "faces hidden %u, unseen clusters hidden %u | two-sided ($nocull) %u, 3D skybox (always seen) %u\n"
            "   BSP orientation: faces wound clockwise seen from their plane's front %u, counter-clockwise (emitted "
            "reversed) %u, without area %u | faces with dface_t::side set (normal no longer flipped) %u | fan slivers "
            "wound against their face (kept) %u | displacement triangles clockwise from the base's front %u, overhangs "
            "%u | overlay polygons wound like their face %u, re-wound %u, facing behind their face %u | static prop "
            "triangles clockwise seen from their normals %u, counter-clockwise %u (strips mostly counter-clockwise %u)\n",
            c.instances, c.backFaces, c.visibility, c.twoSided, c.skybox, c.clockwise, c.counterClockwise, c.degenerate,
            c.sideFaces, c.slivers, c.dispClockwise, c.dispCounterClockwise, c.overlayKept, c.overlayRewound,
            c.overlayBehind, c.propAgainst, c.propAlong, c.propPartsAlong);
    // The runtime's view of it (last traced frame).
    static auto get = reinterpret_cast<PFN_remixapi_GetCameraCullingStatisticsEXT>(
        GetProcAddress(game::runtimeModule(), "remixapi_GetCameraCullingStatisticsEXT"));
    remixapi_CameraCullingStatisticsEXT r = {};
    r.structSize = sizeof(r);
    if (get && get(&r) == REMIXAPI_ERROR_CODE_SUCCESS)
      fprintf(out,
              "   runtime camera culling: requested %u, active %u (1 back faces, 2 visibility) | partition %u | camera "
              "cluster %d (previous frame %d)%s | visible clusters %u of %u, leaves %u of %u | visible-set changes %llu\n",
              r.requested, r.active, r.partition, r.cameraCluster, r.previousCluster,
              r.outside ? ", OUTSIDE the world: everything is seen" : "", r.visibleClusters, r.clusterCount,
              r.visibleLeaves, r.leafCount, (unsigned long long)r.updates);
    else
      fprintf(out, "   runtime camera culling: not available (remixapi_GetCameraCullingStatisticsEXT missing)\n");
  }
  if (g_world.skyTraced)
    fprintf(out, "   3D skybox path traced: %u triangles, %u clipped at the map, %u props (in playable space: %u "
            "triangles, %u props; pieces on world faces %u, moved behind world faces %u), %zu clipped prop models, reach %.0f | backdrop %s: %u sky faces as portals, %u pieces inside the map kept behind them\n",
            g_world.skyTracedTriangles, g_world.skyClippedTriangles, g_world.skyTracedProps,
            g_world.skyStandInTriangles, g_world.skyStandInProps, g_world.skyCoplanarPieces,
            g_world.skyPiecesBehind, g_world.clippedSkyModels.size(), g_world.skyReach,
            g_world.backdrop ? "on" : "off", g_world.skyPortalFaces, g_world.skyBehindPieces);
  {
    // Unresolved materials: no predictable texture hash (VTF missing or its
    // format not modelled) vs. a hash the engine never uploaded.
    uint32_t noCandidates = 0, notUploaded = 0;
    std::string examples;
    for (const auto &m : g_world.materials) {
      if (m.resolved)
        continue;
      ++(m.candidates.empty() ? noCandidates : notUploaded);
      if (examples.size() < 600) {
        KeyValues kv;
        std::string base = loadMaterial(m.name, kv) && kv.values.count("$basetexture") ? kv.values["$basetexture"] : "-";
        std::vector<uint8_t> header;
        int32_t format = -1;
        if (base != "-" && fs::read(vtfPath(base), header, 0, 64) && header.size() >= 56)

          std::memcpy(&format, header.data() + 52, 4);
        examples += "      " + m.name + " (" + kv.shader + ", $basetexture " + base + ", vtf format " +
                    std::to_string(format) + (m.candidates.empty() ? ", no hash" : ", not uploaded") + ")\n";
      }
    }
    if (noCandidates + notUploaded)
      fprintf(out, "   BSP materials unresolved: %u without a texture hash, %u not uploaded\n%s", noCandidates,
              notUploaded, examples.c_str());
  }
  {
    using engine_materials::Shading;
    uint32_t modes[5] = {}, luminous = 0, waiting = 0, dropped = 0;
    std::string examples;
    for (const auto &m : g_world.materials) {
      if (m.shading.mode == Shading::Lit)
        continue;
      ++modes[m.shading.mode];
      luminous += m.shading.luminous;
      waiting += !m.resolved;
      dropped += m.maskDropped;
      if (m.shading.mode != Shading::Unlit && examples.size() < 700) {
        char line[320];
        std::snprintf(line, sizeof(line), "      %s: %s%s%s, tint %.2f %.2f %.2f x %.2f%s\n", m.name.c_str(),
                      m.shading.mode == Shading::SelfIllumBaseAlpha ? "base alpha"
                      : m.shading.mode == Shading::SelfIllumMask    ? "mask "
                                                                    : "envmap mask alpha ",
                      m.shading.mask.c_str(), m.maskCandidates.empty() && !m.shading.mask.empty() ? " (no texture hash)" : "",
                      m.shading.tint[0], m.shading.tint[1], m.shading.tint[2], m.shading.maskScale,
                      m.maskDropped ? " -> lit (mask not uploaded)" : m.resolved ? "" : " (texture not uploaded yet)");
        examples += line;
      }
    }
    fprintf(out,
            "   BSP emissive materials: unlit %u (%u marked $selfillum: lighting the scene), self-illuminated: base "
            "alpha %u, $selfillummask %u, envmap mask alpha %u | waiting for textures %u, mask never uploaded (lit) "
            "%u\n%s",
            modes[Shading::Unlit], luminous, modes[Shading::SelfIllumBaseAlpha], modes[Shading::SelfIllumMask],
            modes[Shading::SelfIllumMaskAlpha], waiting, dropped, examples.c_str());
  }
  fprintf(out, "   BSP world batch: %u recordings, valid %d (scene instances %zu), replayed frames %llu of %llu\n",
          g_world.recordings, int(g_world.batchValid || g_world.sceneValid), g_world.sceneInstances.size(), (unsigned long long)g_world.replayedFrames, (unsigned long long)g_world.frames);
  fprintf(out, "   BSP bake inputs: %s; status %d, %zu authored instances, %zu surface charts\n",
          g_world.bakeReason, g_world.bakeStatus, g_world.bakeInstances.size(), g_world.bakeCharts.size());
  fprintf(out, "   BSP lights: %zu static, %u of them styled, %u surface (texture) lights (left to the engine: styled %u, 3D skybox %u, other types %u); keyed as Half-Life 2 RTX's %u\n",
          g_world.lights.size(), g_world.styleDrivenLights, g_world.surfaceLights, g_world.styledLights,
          g_world.skyboxLights, g_world.otherLights, g_world.hl2rtxLightKeys);
  fprintf(out, "   BSP lights sealed inside static props: %u moved out, %u kept (%s)\n", g_world.unsealedLights,
          g_world.sealedLights, g_world.unsealExamples.c_str());
  fprintf(out,
          "   BSP brush entities (OPENREMIX_PROXY_BSP_BRUSH_ENTITIES): %zu models built (%u faces, %u triangles; "
          "translucent faces left to the engine %u) | models left to the engine: 3D skybox %u, displacement or water %u, a monitor's screen %u; no opaque faces (triggers, clips, translucent) %u "
          "| entities placed %zu, shown %u (%u of them kept while the camera cannot see their place) | engine draws taken %llu | instances added %llu, moved or shown %llu, "
          "hidden %llu, removed %llu, refused %llu | views the engine was ahead of the draws %u\n",
          g_world.brushModels.size(), g_world.brushFaces, g_world.brushTriangles, g_world.brushTranslucentFaces,
          g_world.brushLeftSky, g_world.brushLeftOther, g_world.brushLeftScreen, g_world.brushNothing, g_world.brushInstances.size(), g_world.brushShown,
          g_world.brushKeptUnseen,
          (unsigned long long)g_brushTaken.exchange(0), (unsigned long long)std::exchange(g_world.brushAdded, 0),
          (unsigned long long)std::exchange(g_world.brushChanged, 0),
          (unsigned long long)std::exchange(g_world.brushHidden, 0),
          (unsigned long long)std::exchange(g_world.brushRemoved, 0),
          (unsigned long long)std::exchange(g_world.brushRefused, 0), g_brushAhead);
  fprintf(out, "   BSP authored reflection seeds: %zu (validated playable env_cubemap positions)\n",
          g_world.reflectionSeeds.size());
  size_t captureReferences = 0, authoredMatches = 0;
  for (const auto &material : g_world.materials) {
    if (!material.captureReference) continue;
    ++captureReferences;
    if (const auto document = g_cubemapOverrides.accepted();
        document && cubemaps::uniqueVolume(*material.captureReference, *document)) ++authoredMatches;
  }
  fprintf(out, "   BSP explicit material capture references: %zu; unique accepted-sidecar matches: %zu (binding opt-in)\n",
          captureReferences, authoredMatches);
  for (const auto &[key, model] : g_world.propModels)
    if (model.engineParts)
      fprintf(out, "     deferred prop transport: %s; %u additive camera-only parts; missing occluders %u\n",
              key.first.c_str(), model.additiveEngineParts, unsigned(model.missingBakeOccluders));
  for (const auto &[key, model] : g_world.propModels)
    for (const auto &material : model.engineMaterials)
      fprintf(out, "     prop material left to the engine: %s (%s)\n", material.c_str(), key.first.c_str());
  for (auto &path : g_world.failedModels)
    fprintf(out, "     prop model left to the engine: %s\n", path.c_str());
  for (auto &m : g_world.materials)
    if (!m.resolved)
      fprintf(out, "     unresolved material %s (%zu texture hashes): %s\n", m.name.c_str(), m.candidates.size(),
              m.importFailure.c_str());
}

} // namespace proxy::bsp
