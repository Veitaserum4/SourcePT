#pragma once

#include <algorithm>
#include <cstdint>
#include <cstring>
#include <string>
#include <vector>

namespace proxy::workshop {

// The texture packs used by Workshop remasters are stored, single-disk ZIPs.
// All offsets here are relative to one checked GMAD member, including the
// local header's (possibly padded) extra field. Unsupported layouts stay loose.
template <class Read, class Add> bool storedTextures(uint64_t length, Read read, Add add) {
  if (length < 22 || length >= UINT32_MAX)
    return false;
  auto u16 = [](const uint8_t *p) { return uint32_t(p[0]) | uint32_t(p[1]) << 8; };
  auto u32 = [&](const uint8_t *p) { return u16(p) | u16(p + 2) << 16; };
  std::vector<uint8_t> tail(size_t(std::min<uint64_t>(length, 22 + 65535)));
  if (!read(length - tail.size(), tail.data(), tail.size()))
    return false;
  size_t end = tail.size() - 22;
  while (end && (u32(&tail[end]) != 0x06054b50 || end + 22 + u16(&tail[end + 20]) != tail.size()))
    --end;
  const auto *e = &tail[end];
  const uint32_t count = u16(e + 10), bytes = u32(e + 12), start = u32(e + 16);
  if (u32(e) != 0x06054b50 || end + 22 + u16(e + 20) != tail.size() || u32(e + 4) || !count ||
      count == 65535 || u16(e + 8) != count || bytes > (64u << 20) || bytes < count * 46 ||
      uint64_t(start) + bytes != length - tail.size() + end)
    return false;
  std::vector<uint8_t> directory(bytes);
  if (!read(start, directory.data(), bytes))
    return false;
  size_t at = 0;
  for (uint32_t i = 0; i < count; ++i) {
    if (bytes - at < 46)
      return false;
    const auto *p = &directory[at];
    const uint32_t size = u32(p + 24), names = u16(p + 28), flags = u16(p + 8);
    const uint64_t local = u32(p + 42);
    at += 46 + names + u16(p + 30) + u16(p + 32);
    if (at > bytes || u32(p) != 0x02014b50 || (flags & ~0x800u) || u16(p + 10) || u16(p + 34) ||
        u32(p + 20) != size || !names || names > 1024 || local + 30 + names > start)
      return false;
    std::vector<uint8_t> header(30 + names);
    if (!read(local, header.data(), header.size()) || u32(header.data()) != 0x04034b50 ||
        u16(&header[6]) != flags || u16(&header[8]) || u32(&header[14]) != u32(p + 16) ||
        u32(&header[18]) != size || u32(&header[22]) != size || u16(&header[26]) != names ||
        std::memcmp(&header[30], p + 46, names))
      return false;
    const uint64_t data = local + header.size() + u16(&header[28]);
    if (data + size > start || !add(std::string(reinterpret_cast<const char *>(p + 46), names), data, size))
      return false;
  }
  return at == bytes;
}

} // namespace proxy::workshop
