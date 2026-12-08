#pragma once
#include "remix_output.h"
#include <cstddef>
#include <cstdint>

// Replacement keys as dxvk-remix computes them, so USD mods captured with the
// compatibility mod's dxvk-remix path (mat_<hash>, mesh_<hash>) apply here.
namespace proxy::dxvk {

// Texture hash: XXH3_64bits of mip 0 as the game wrote it, rows packed at a
// 4-byte aligned pitch (d3d9_common_texture.cpp SetupForRtxFrom).
uint64_t textureHash(const uint8_t *packedMip0, size_t size);
// The same with rtx.useObsoleteHashOnTextureUpload (XXH64, seed 0), which the
// Garry's Mod compatibility mod's configuration set: its mods and generated
// material files (~gmod_topbr) key by this hash.
uint64_t legacyTextureHash(const uint8_t *packedMip0, size_t size);
// Not a replacement key: XXH3 of `rows` rows of `rowBytes` bytes, `pitch`
// apart, as the game wrote them (a cheap identity of an upload's contents).
uint64_t rowsHash(const uint8_t *data, uint32_t pitch, uint32_t rowBytes, uint32_t rows);

// Geometry asset hash for rtx.geometryAssetHashRuleString =
// positions,indices,geometrydescriptor (d3d9_rtx_geometry.cpp, rtx_hashing):
//   XXH64(&descriptor, 8, XXH64(&indices, 8, positions)).
// The mesh replacement key is this XOR the base texture's hash. 0 if the draw
// cannot be hashed (non-indexed, degenerate, unknown data).
uint64_t geometryHash(const remix::Draw &d);
// The same, with its parts (dev aid): positions, indices, descriptor hashes
// and the descriptor's index count and vertex range.
uint64_t geometryHash(const remix::Draw &d, uint64_t parts[5]);

} // namespace proxy::dxvk
