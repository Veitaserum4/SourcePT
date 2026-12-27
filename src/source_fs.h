#pragma once
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

// Read-only content index: embedded map pakfile, loose addons, optional game
// mounts, then the retained GMod search paths. The engine filesystem supplies
// content absent from this index. Paths are relative ("materials/x.vmt"),
// matched case-insensitively with '/' separators.
namespace proxy::fs {

// `gameRoot`: the directory holding GMod's executable. VPK directories are
// indexed on first use and kept for the process lifetime.
// Optional OPENREMIX_PROXY_CONTENT_MOUNTS is a semicolon-separated list of
// absolute game-content directories. In list order, each contributes loose
// files before its *_dir.vpk archives (sorted by filename). All access is read-only.
void init(const std::wstring &gameRoot);

// A file of the index (or a loose one by its absolute path) read in parts: a
// map is up to 270 MiB (INFRA), which a 32-bit game has no free block for.
// What only the engine's file system has is held whole, in memory.
class File {
public:
  static std::shared_ptr<const File> open(const std::string &path);
  static std::shared_ptr<const File> openLoose(const std::wstring &path);
  static std::shared_ptr<const File> of(std::vector<uint8_t> bytes);
  ~File();
  File(const File &) = delete;
  File &operator=(const File &) = delete;
  uint64_t size() const { return m_size; }
  // All of the range, or false. Any thread.
  bool read(uint64_t offset, void *to, size_t length) const;
  bool read(uint64_t offset, size_t length, std::vector<uint8_t> &out) const;

private:
  File() = default;
  static std::shared_ptr<const File> range(const std::wstring &path, uint64_t base, uint64_t length);
  void *m_handle = nullptr;
  uint64_t m_base = 0, m_size = 0;
  std::vector<uint8_t> m_bytes; // without a handle
};

// Files of the loaded map's PAKFILE lump (a zip, `length` bytes at `offset` of
// the map) take precedence; null clears them.
void setPakfile(std::shared_ptr<const File> map, uint64_t offset = 0, uint64_t length = 0);

// File size in bytes.
bool size(const std::string &path, uint64_t &out);

// Reads `length` bytes from `offset` (the rest of the file by default).
bool read(const std::string &path, std::vector<uint8_t> &out, uint64_t offset = 0, uint64_t length = ~0ull);

// The same through the engine's file system alone. A workshop addon can
// replace a stock file: the engine then has another copy than the index
// (which is asked first by size/read; a map addon shipping its own
// gm_construct/grass1.vtf was seen).
bool engineSize(const std::string &path, uint64_t &out);
bool engineReadFile(const std::string &path, std::vector<uint8_t> &out, uint64_t offset = 0, uint64_t length = ~0ull);

// Absolute path of a loose file in the search paths ("maps/x.bsp"), or empty.
std::wstring locate(const std::string &path);

} // namespace proxy::fs
