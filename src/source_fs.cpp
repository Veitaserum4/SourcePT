#include "source_fs.h"

#include "game.h"
#include "lzma_source.h"

#include <windows.h>

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <memory>
#include <mutex>
#include <unordered_map>

namespace proxy::fs {
namespace {

std::string normalize(std::string path) {
  for (auto &c : path)
    c = c == '\\' ? '/' : char(std::tolower(static_cast<unsigned char>(c)));
  // Some studio material search directories end in doubled separators.
  // Windows tolerates them; VPK keys require the same canonical spelling.
  path.erase(std::unique(path.begin(), path.end(), [](char a, char b) {
    return a == '/' && b == '/';
  }), path.end());
  while (!path.empty() && path[0] == '/')
    path.erase(0, 1);
  // Older BSP prop dictionaries (Lost Coast, for example) prefix model paths
  // with "./". Loose Windows files tolerate it, VPK entry names do not.
  while (path.rfind("./", 0) == 0)
    path.erase(0, 2);
  return path;
}

std::wstring widen(const std::string &s) {
  std::wstring out(s.size(), L'\0');
  const int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), int(s.size()), out.data(), int(out.size()));
  out.resize(std::max(n, 0));
  return out;
}

// `length` bytes at `offset`, or false.
bool readRange(const std::wstring &path, uint64_t offset, uint8_t *to, size_t length) {
  FILE *f = _wfopen(path.c_str(), L"rb");
  if (!f)
    return false;
  const bool ok = _fseeki64(f, int64_t(offset), SEEK_SET) == 0 && fread(to, 1, length, f) == length;
  fclose(f);
  return ok;
}

bool readFile(const std::wstring &path, std::vector<uint8_t> &out, uint64_t offset, uint64_t length) {
  FILE *f = _wfopen(path.c_str(), L"rb");
  if (!f)
    return false;
  _fseeki64(f, 0, SEEK_END);
  const uint64_t total = uint64_t(_ftelli64(f));
  fclose(f);
  if (offset > total)
    return false;
  out.resize(size_t(std::min(length, total - offset)));
  return readRange(path, offset, out.data(), out.size());
}

// One pak01_dir.vpk (version 1 or 2) and its numbered archives.
struct Vpk {
  struct Entry {
    uint32_t preloadOffset; // in the directory file
    uint32_t offset, length;
    uint16_t preloadBytes, archive;
  };
  std::wstring directory; // "...\pak01_" prefix
  uint32_t dataStart = 0; // archive 0x7fff: data after the tree in the dir file
  std::unordered_map<std::string, Entry> entries;

  bool open(const std::wstring &dirFile) {
    std::vector<uint8_t> data;
    if (!readFile(dirFile, data, 0, ~0ull) || data.size() < 12)
      return false;
    uint32_t signature, version, treeSize;
    std::memcpy(&signature, data.data(), 4);
    std::memcpy(&version, data.data() + 4, 4);
    std::memcpy(&treeSize, data.data() + 8, 4);
    if (signature != 0x55aa1234 || (version != 1 && version != 2))
      return false;
    const size_t header = version == 1 ? 12 : 28;
    dataStart = uint32_t(header + treeSize);
    directory = dirFile.substr(0, dirFile.size() - std::wstring(L"dir.vpk").size());
    size_t at = header;
    const size_t end = std::min(data.size(), header + treeSize);
    auto string = [&](std::string &s) {
      const size_t start = at;
      while (at < end && data[at])
        ++at;
      if (at >= end)
        return false;
      s.assign(reinterpret_cast<const char *>(data.data() + start), at - start);
      ++at;
      return true;
    };
    std::string ext, path, name;
    while (string(ext) && !ext.empty()) {
      while (string(path) && !path.empty()) {
        while (string(name) && !name.empty()) {
          if (at + 18 > end)
            return false;
          Entry e;
          std::memcpy(&e.preloadBytes, data.data() + at + 4, 2);
          std::memcpy(&e.archive, data.data() + at + 6, 2);
          std::memcpy(&e.offset, data.data() + at + 8, 4);
          std::memcpy(&e.length, data.data() + at + 12, 4);
          e.preloadOffset = uint32_t(at + 18);
          at += 18 + e.preloadBytes;
          std::string full = path == " " ? "" : path + "/";
          full += name;
          if (ext != " ")
            full += "." + ext;
          entries.emplace(normalize(full), e);
        }
      }
    }
    return true;
  }

  // Where an entry's data (after its preload bytes) lies.
  void locate(const Entry &e, std::wstring &file, uint64_t &base) const {
    base = e.offset;
    if (e.archive == 0x7fff) {
      file = directory + L"dir.vpk";
      base += dataStart;
    } else {
      wchar_t index[8];
      swprintf(index, 8, L"%03u", unsigned(e.archive));
      file = directory + index + L".vpk";
    }
  }

  bool read(const Entry &e, std::vector<uint8_t> &out, uint64_t offset, uint64_t length) const {
    const uint64_t total = uint64_t(e.preloadBytes) + e.length;
    if (offset > total)
      return false;
    length = std::min(length, total - offset);
    out.resize(size_t(length));
    size_t written = 0;
    if (offset < e.preloadBytes) {
      std::vector<uint8_t> preload;
      const uint64_t n = std::min<uint64_t>(length, e.preloadBytes - offset);
      if (!readFile(directory + L"dir.vpk", preload, e.preloadOffset + offset, n) || preload.size() != n)
        return false;
      std::memcpy(out.data(), preload.data(), size_t(n));
      written = size_t(n);
    }
    if (written < length) {
      const uint64_t inArchive = offset + written - e.preloadBytes;
      std::wstring file;
      uint64_t base;
      locate(e, file, base);
      // Straight into place: a second copy of a large file does not fit in a
      // 32-bit game.
      if (!readRange(file, base + inArchive, out.data() + written, size_t(length - written)))
        return false;
    }
    return true;
  }
};

struct SearchPath {
  std::wstring directory; // with trailing backslash
  std::unique_ptr<Vpk> vpk;
};

// A zip's entries, read from the map file as they are asked for.
struct Pak {
  std::shared_ptr<const File> file;
  uint64_t base = 0, length = 0; // the zip in it
  // An entry: its local header, its stored size, its size, and whether it is
  // LZMA compressed (zip method 14; decoded when first read).
  struct Entry {
    uint32_t local = 0, stored = 0, size = 0;
    bool lzma = false;
  };
  std::unordered_map<std::string, Entry> entries;
  std::unordered_map<std::string, std::vector<uint8_t>> decoded;
  // Where an entry's data starts (after its local header, whose name and
  // extra field have their own lengths). False: not one.
  bool start(const Entry &e, uint64_t &out) const {
    uint8_t header[30];
    if (uint64_t(e.local) + 30 > length || !file->read(base + e.local, header, sizeof(header)) ||
        std::memcmp(header, "PK\3\4", 4) != 0)
      return false;
    out = uint64_t(e.local) + 30 + (header[26] | header[27] << 8) + (header[28] | header[29] << 8);
    return out + e.stored <= length;
  }
  bool read(const Entry &e, std::vector<uint8_t> &out, uint64_t offset, uint64_t count) const {
    uint64_t at;
    return start(e, at) && file->read(base + at + offset, size_t(count), out);
  }
  // A compressed entry's bytes (nullptr: one that does not decode).
  const std::vector<uint8_t> *bytes(const std::string &key, const Entry &e) {
    auto [it, added] = decoded.try_emplace(key);
    std::vector<uint8_t> stored;
    if (added && (!read(e, stored, 0, e.stored) || !lzma::decodeZip(stored.data(), e.stored, e.size, it->second)))
      it->second.clear();
    return it->second.size() == e.size ? &it->second : nullptr;
  }
};

std::mutex g_lock;
std::wstring g_root;
std::vector<SearchPath> g_paths;
bool g_indexed = false;
Pak g_pak;

void addLoose(const std::wstring &directory) {
  g_paths.push_back({directory + L"\\", nullptr});
}

void addVpk(const std::wstring &dirFile) {
  auto vpk = std::make_unique<Vpk>();
  if (vpk->open(dirFile))
    g_paths.push_back({{}, std::move(vpk)});
}

// Standalone hosts lack the engine's mounted-game filesystem. Explicit roots
// provide its loose files and original VPKs without copying or renaming assets.
void addContentMounts() {
  const wchar_t *option = L"OPENREMIX_PROXY_CONTENT_MOUNTS";
  const DWORD size = GetEnvironmentVariableW(option, nullptr, 0);
  if (!size) return;
  std::wstring value(size, L'\0');
  const DWORD length = GetEnvironmentVariableW(option, value.data(), size);
  if (!length || length >= size) return;
  value.resize(length);
  std::vector<std::wstring> mounted;
  for (size_t begin = 0; begin < value.size();) {
    const size_t separator = value.find(L';', begin);
    std::wstring directory = value.substr(begin, separator == std::wstring::npos ? separator : separator - begin);
    begin = separator == std::wstring::npos ? value.size() : separator + 1;
    const auto first = directory.find_first_not_of(L" \t");
    if (first == std::wstring::npos) continue;
    directory = directory.substr(first, directory.find_last_not_of(L" \t") - first + 1);
    std::replace(directory.begin(), directory.end(), L'/', L'\\');
    while (directory.size() > 3 && directory.back() == L'\\') directory.pop_back();
    const bool absolute = (directory.size() >= 3 && directory[1] == L':' && directory[2] == L'\\') ||
                          directory.rfind(L"\\\\", 0) == 0;
    const DWORD attributes = absolute ? GetFileAttributesW(directory.c_str()) : INVALID_FILE_ATTRIBUTES;
    if (attributes == INVALID_FILE_ATTRIBUTES || !(attributes & FILE_ATTRIBUTE_DIRECTORY)) {
      std::fprintf(stderr, "Source content mount skipped (expected an absolute directory): %ls\n", directory.c_str());
      continue;
    }
    if (std::any_of(mounted.begin(), mounted.end(), [&](const auto &previous) {
          return _wcsicmp(previous.c_str(), directory.c_str()) == 0;
        })) continue;
    mounted.push_back(directory);
    addLoose(directory);
    WIN32_FIND_DATAW found;
    HANDLE files = FindFirstFileW((directory + L"\\*_dir.vpk").c_str(), &found);
    std::vector<std::wstring> archives;
    if (files != INVALID_HANDLE_VALUE) {
      do {
        if (!(found.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)) archives.push_back(found.cFileName);
      } while (FindNextFileW(files, &found));
      FindClose(files);
    }
    std::sort(archives.begin(), archives.end());
    for (const auto &archive : archives) addVpk(directory + L"\\" + archive);
  }
}

#if defined(PROXY_GAME_HL2RTX) || defined(PROXY_GAME_FOF) || defined(PROXY_GAME_SDK2013) || defined(PROXY_GAME_SFM)
// A "directory/*" search path: its subdirectories loose and its packages
// (<name>_dir.vpk), in alphabetical order as the engine mounts them.
void addEachIn(const std::wstring &directory) { // an absolute directory
  std::vector<std::pair<std::wstring, bool>> entries; // name, is a directory
  WIN32_FIND_DATAW found;
  HANDLE find = FindFirstFileW((directory + L"\\*").c_str(), &found);
  if (find == INVALID_HANDLE_VALUE)
    return;
  do {
    const std::wstring name = found.cFileName;
    const bool folder = (found.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
    if (folder ? name[0] != L'.'
               : name.size() > 8 && _wcsicmp(name.c_str() + name.size() - 8, L"_dir.vpk") == 0)
      entries.emplace_back(name, folder);
  } while (FindNextFileW(find, &found));
  FindClose(find);
  std::sort(entries.begin(), entries.end(),
            [](const auto &a, const auto &b) { return _wcsicmp(a.first.c_str(), b.first.c_str()) < 0; });
  for (const auto &[name, folder] : entries)
    folder ? addLoose(directory + L"\\" + name) : addVpk(directory + L"\\" + name);
}
#if defined(PROXY_GAME_HL2RTX) || defined(PROXY_GAME_FOF)
void addEach(const std::wstring &directory) { addEachIn(g_root + L"\\" + directory); } // below the game root
#endif
#endif

#if defined(PROXY_GAME_SDK2013) || defined(PROXY_GAME_SFM)
bool isAbsolute(const std::wstring &path) {
  return (path.size() >= 3 && path[1] == L':' && path[2] == L'\\') || path.rfind(L"\\\\", 0) == 0;
}

// The mod the engine was started with: the command line's last "-game <dir>"
// (quoted or not; relative to the game root unless absolute). Without one,
// the mod a game's own launcher is named after (tf_win64.exe: tf), else hl2
// (Source Filmmaker: usermod, the mod sfm.exe starts with).
std::wstring modDirectory() {
  std::vector<std::wstring> arguments;
  bool quoted = false, open = false;
  for (const wchar_t *p = GetCommandLineW(); *p; ++p) {
    if (*p == L'"') {
      quoted = !quoted;
      if (!open)
        arguments.emplace_back();
      open = true;
    } else if (!quoted && (*p == L' ' || *p == L'\t')) {
      open = false;
    } else {
      if (!open)
        arguments.emplace_back();
      open = true;
      arguments.back() += *p;
    }
  }
  std::wstring mod;
  for (size_t i = 0; i + 1 < arguments.size(); ++i)
    if (_wcsicmp(arguments[i].c_str(), L"-game") == 0 && !arguments[i + 1].empty())
      mod = arguments[i + 1];
  if (mod.empty()) {
    wchar_t exe[MAX_PATH] = {};
    GetModuleFileNameW(nullptr, exe, MAX_PATH);
    std::wstring name = exe;
    name.erase(0, name.find_last_of(L"\\/") + 1);
    name.erase(std::min(name.size(), std::min(name.find(L'.'), name.find(L"_win"))));
    const bool named = !name.empty() && GetFileAttributesW((g_root + L"\\" + name + L"\\gameinfo.txt").c_str()) !=
                                            INVALID_FILE_ATTRIBUTES;
#ifdef PROXY_GAME_SFM
    mod = named ? name : L"usermod";
#else
    mod = named ? name : L"hl2";
#endif
  }
  std::replace(mod.begin(), mod.end(), L'/', L'\\');
  while (mod.size() > 3 && mod.back() == L'\\')
    mod.pop_back();
  return isAbsolute(mod) ? mod : g_root + L"\\" + mod;
}

// The mod's gameinfo.txt SearchPaths, in order: the game, mod and platform
// paths (not gamebin, nor game_lv's low violence package). A path is below
// the game root (|all_source_engine_paths| too) or the mod's directory
// (|gameinfo_path|) unless absolute; "<dir>/*" is each of its
// subdirectories and packages, "<name>.vpk" the package <name>_dir.vpk.
bool addGameInfoPaths(const std::wstring &mod) {
  std::vector<uint8_t> bytes;
  if (!readFile(mod + L"\\gameinfo.txt", bytes, 0, ~0ull))
    return false;
  // Tokens: quoted strings, braces, words; "//" comments to the line's end.
  std::vector<std::string> tokens;
  for (size_t i = 0; i < bytes.size();) {
    const char c = char(bytes[i]);
    if (c == ' ' || c == '\t' || c == '\r' || c == '\n') {
      ++i;
    } else if (c == '/' && i + 1 < bytes.size() && bytes[i + 1] == '/') {
      while (i < bytes.size() && bytes[i] != '\n')
        ++i;
    } else if (c == '"') {
      size_t end = ++i;
      while (end < bytes.size() && bytes[end] != '"')
        ++end;
      tokens.emplace_back(bytes.begin() + i, bytes.begin() + end);
      i = end + 1;
    } else if (c == '{' || c == '}') {
      tokens.emplace_back(1, c);
      ++i;
    } else {
      size_t end = i;
      while (end < bytes.size() && !std::strchr(" \t\r\n\"{}", char(bytes[end])))
        ++end;
      tokens.emplace_back(bytes.begin() + i, bytes.begin() + end);
      i = end;
    }
  }
  size_t at = 0;
  while (at < tokens.size() && _stricmp(tokens[at].c_str(), "SearchPaths") != 0)
    ++at;
  if (at + 1 >= tokens.size() || tokens[at + 1] != "{")
    return false;
  std::vector<std::wstring> added;
  for (at += 2; at + 1 < tokens.size() && tokens[at] != "}"; at += 2) {
    bool content = false;
    for (std::string keys = normalize(tokens[at]); !keys.empty();) {
      const size_t plus = keys.find('+');
      const std::string key = keys.substr(0, plus);
      content = content || key == "game" || key == "mod" || key == "platform";
      keys = plus == std::string::npos ? std::string() : keys.substr(plus + 1);
    }
    if (!content)
      continue;
    std::wstring path = widen(tokens[at + 1]), base = g_root;
    auto below = [&](const std::wstring &variable, const std::wstring &directory) {
      if (_wcsnicmp(path.c_str(), variable.c_str(), variable.size()) == 0) {
        path.erase(0, variable.size());
        base = directory;
      }
    };
    below(L"|all_source_engine_paths|", g_root);
    below(L"|gameinfo_path|", mod);
    std::replace(path.begin(), path.end(), L'/', L'\\');
    const bool each = path.size() >= 2 && path.compare(path.size() - 2, 2, L"\\*") == 0;
    if (each)
      path.erase(path.size() - 2);
    while (!path.empty() && (path.back() == L'\\' || path == L"."))
      path.pop_back();
    if (path.empty())
      path = base;
    else if (!isAbsolute(path))
      path = base + L"\\" + path;
    const bool package = !each && path.size() > 4 && _wcsicmp(path.c_str() + path.size() - 4, L".vpk") == 0;
    if (package && (path.size() < 8 || _wcsicmp(path.c_str() + path.size() - 8, L"_dir.vpk") != 0))
      path.insert(path.size() - 4, L"_dir");
    if (std::any_of(added.begin(), added.end(),
                    [&](const std::wstring &previous) { return _wcsicmp(previous.c_str(), path.c_str()) == 0; }))
      continue;
    added.push_back(path);
    each ? addEachIn(path) : package ? addVpk(path) : addLoose(path);
  }
  return !added.empty();
}
#endif

// GMod's own file system (filesystem_stdio IBaseFileSystem, VBaseFileSystem011)
// for what the proxy's index lacks: workshop addons (steamapps/workshop/.gma,
// LZMA legacy archives), mounted games, downloads. Slots: Read 0, Open 2,
// Close 3, Seek 4, Tell 5 (Size's two overloads are not relied on).
// L4D2, Half-Life 2 RTX, TF2, Portal 2: not asked (its slots are not verified
// there); the index is all.
void *engineFileSystem() {
  if (!game::kGMod)
    return nullptr;
  static void *fs = nullptr;
  if (!fs) {
    using CreateInterfaceFn = void *(*)(const char *, int *);
    HMODULE module = GetModuleHandleA("filesystem_stdio.dll");
    auto factory = module ? reinterpret_cast<CreateInterfaceFn>(GetProcAddress(module, "CreateInterface")) : nullptr;
    fs = factory ? factory("VBaseFileSystem011", nullptr) : nullptr;
  }
  return fs;
}

bool engineRead(const std::string &path, std::vector<uint8_t> *out, uint64_t offset, uint64_t length,
                uint64_t *size) {
  void *fs = engineFileSystem();
  if (!fs)
    return false;
  void **vt = *static_cast<void ***>(fs);
  using OpenFn = void *(PROXY_THISCALL *)(void *, const char *, const char *, const char *);
  using CloseFn = void(PROXY_THISCALL *)(void *, void *);
  using SeekFn = void(PROXY_THISCALL *)(void *, void *, long long, int);
  using TellFn = unsigned int(PROXY_THISCALL *)(void *, void *);
  using ReadFn = int(PROXY_THISCALL *)(void *, void *, int, void *);
  void *file = reinterpret_cast<OpenFn>(vt[2])(fs, path.c_str(), "rb", "GAME");
  if (!file)
    return false;
  reinterpret_cast<SeekFn>(vt[4])(fs, file, 0, 2); // FILESYSTEM_SEEK_TAIL
  uint64_t total = reinterpret_cast<TellFn>(vt[5])(fs, file);
  // A file inside a VPK the engine mounted (another game's content: Black
  // Mesa, the episodes) is left one byte short of its end by a seek to the
  // tail. Every offset counted from the end was then off by one, and the
  // texture hashes made from them matched nothing the engine uploaded.
  // What can still be read from there is the rest of the file.
  {
    uint8_t rest[16];
    const int got = reinterpret_cast<ReadFn>(vt[0])(fs, rest, int(sizeof(rest)), file);
    if (got > 0 && got < int(sizeof(rest)))
      total += uint64_t(got);
  }
  bool ok = true;
  if (size)
    *size = total;
  if (out) {
    ok = offset <= total;
    length = ok ? std::min<uint64_t>(length, total - offset) : 0;
    out->resize(size_t(length));
    reinterpret_cast<SeekFn>(vt[4])(fs, file, (long long)offset, 0); // FILESYSTEM_SEEK_HEAD
    for (uint64_t done = 0; ok && done < length;) {
      const int chunk = int(std::min<uint64_t>(length - done, 64u << 20));
      const int got = reinterpret_cast<ReadFn>(vt[0])(fs, out->data() + done, chunk, file);
      ok = got == chunk;
      done += got > 0 ? uint64_t(got) : 0;
    }
  }
  reinterpret_cast<CloseFn>(vt[3])(fs, file);
  return ok;
}

void index() {
  if (g_indexed)
    return;
  g_indexed = true;
#ifdef PROXY_GAME_GMOD
  // garrysmod/gameinfo.txt SearchPaths (GMod x64 layout: the exe sits in the
  // game root). Loose addon folders (not .gma archives) come first.
  WIN32_FIND_DATAW found;
  HANDLE find = FindFirstFileW((g_root + L"\\garrysmod\\addons\\*").c_str(), &found);
  if (find != INVALID_HANDLE_VALUE) {
    do
      if ((found.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) && found.cFileName[0] != L'.')
        addLoose(g_root + L"\\garrysmod\\addons\\" + found.cFileName);
    while (FindNextFileW(find, &found));
    FindClose(find);
  }
  addContentMounts();
  addVpk(g_root + L"\\garrysmod\\garrysmod_dir.vpk");
  for (const wchar_t *vpk : {L"hl2_textures", L"hl2_sound_vo_english", L"hl2_sound_misc", L"hl2_misc"})
    addVpk(g_root + L"\\sourceengine\\" + vpk + L"_dir.vpk");
  addVpk(g_root + L"\\platform\\platform_misc_dir.vpk");
  addLoose(g_root + L"\\garrysmod");
  addLoose(g_root + L"\\sourceengine");
  addLoose(g_root + L"\\platform");
  addLoose(g_root + L"\\garrysmod\\download");
  // Mounted game content (cfg/mount.cfg) as shipped with GMod, then the
  // missing-content fallbacks.
  addVpk(g_root + L"\\sourceengine\\content_hl2_dir.vpk");
  addVpk(g_root + L"\\sourceengine\\content_cstrike_dir.vpk");
  addVpk(g_root + L"\\garrysmod\\fallbacks_dir.vpk");
#elif defined(PROXY_GAME_SDK2013)
  // Source SDK 2013 (Source SDK Base 2013 and its mods, Team Fortress 2,
  // Entropy : Zero 2): the mod's own search paths (its gameinfo.txt); without
  // one, Half-Life 2's and the platform's content.
  if (const std::wstring mod = modDirectory(); !addGameInfoPaths(mod)) {
    addEachIn(mod + L"\\custom");
    addLoose(mod);
    for (const wchar_t *vpk : {L"hl2_textures", L"hl2_sound_vo_english", L"hl2_sound_misc", L"hl2_misc"})
      addVpk(g_root + L"\\hl2\\" + vpk + L"_dir.vpk");
    addVpk(g_root + L"\\platform\\platform_misc_dir.vpk");
    addLoose(g_root + L"\\hl2");
    addLoose(g_root + L"\\platform");
  }
#elif defined(PROXY_GAME_SFM)
  // Source Filmmaker: the mod's own search paths (usermod/gameinfo.txt: the
  // mod, tf_movies, tf, left4dead2_movies, hl2, workshop, and what the user
  // added, all loose files); without a gameinfo.txt, those.
  if (const std::wstring mod = modDirectory(); !addGameInfoPaths(mod)) {
    addLoose(mod);
    for (const wchar_t *dir : {L"tf_movies", L"tf", L"left4dead2_movies", L"hl2", L"workshop"})
      addLoose(g_root + L"\\" + dir);
  }
  addLoose(g_root + L"\\platform");
#elif defined(PROXY_GAME_L4D2)
  // left4dead2/gameinfo.txt SearchPaths: each directory loose, then its
  // pak01_dir.vpk.
  for (const wchar_t *dir : {L"update", L"left4dead2_dlc3", L"left4dead2_dlc2", L"left4dead2_dlc1", L"left4dead2",
                             L"hl2"}) {
    const auto base = g_root + L"\\" + dir;
    addLoose(base);
    addVpk(base + L"\\pak01_dir.vpk");
  }
#elif defined(PROXY_GAME_PORTAL2)
  // portal2/gameinfo.txt has the mod alone ("|gameinfo_path|."); the engine
  // mounts update and the DLC folders before it (the highest first, as L4D2
  // does), platform after it. Each directory loose, then its pak01_dir.vpk.
  for (const wchar_t *dir : {L"update", L"portal2_dlc2", L"portal2_dlc1", L"portal2", L"platform"}) {
    addLoose(g_root + L"\\" + dir);
    addVpk(g_root + L"\\" + std::wstring(dir) + L"\\pak01_dir.vpk");
  }
#elif defined(PROXY_GAME_INFRA)
  // infra/gameinfo.txt has the mod alone, as Portal 2's; loose, then its
  // packages, then platform. The maps are in the packages.
  addLoose(g_root + L"\\infra");
  for (const wchar_t *vpk : {L"pak01", L"pak02"})
    addVpk(g_root + L"\\infra\\" + vpk + L"_dir.vpk");
  addLoose(g_root + L"\\platform");
#elif defined(PROXY_GAME_HL2RTX)
  // hl2rtx/gameinfo.txt SearchPaths (game paths, in order): hl2rtx/custom/*,
  // the mod, Half-Life 2's packages, Mapbase's (mapbase_hl2/*, its shared
  // content), then hl2 and platform loose.
  addEach(L"hl2rtx\\custom");
  addLoose(g_root + L"\\" + L"hl2rtx");
  for (const wchar_t *vpk : {L"hl2_sound_vo_english", L"hl2_pak", L"hl2_textures", L"hl2_sound_misc", L"hl2_misc"})
    addVpk(g_root + L"\\" + std::wstring(L"hl2\\") + vpk + L"_dir.vpk");
  addVpk(g_root + L"\\" + L"platform\\platform_misc_dir.vpk");
  addEach(L"hl2rtx\\mapbase\\mapbase_hl2");
  addVpk(g_root + L"\\" + L"hl2rtx\\mapbase\\mapbase_shared\\shared_content_v7_0_dir.vpk");
  addLoose(g_root + L"\\" + L"hl2");
  addLoose(g_root + L"\\" + L"platform");
#elif defined(PROXY_GAME_FOF)
  // Fistful of Frags: hl2.exe sits in sdk\, while fof\ is beside sdk\ (..\fof).
  addEach(L"..\\fof\\custom");
  addVpk(g_root + L"\\..\\fof\\fof_new_materials_dir.vpk");
  addVpk(g_root + L"\\..\\fof\\fof2_dir.vpk");
  addVpk(g_root + L"\\..\\fof\\fof_dir.vpk");
  addLoose(g_root + L"\\..\\fof");
  for (const wchar_t *vpk : {L"hl2_textures", L"hl2_misc"})
    addVpk(g_root + L"\\" + std::wstring(L"hl2\\") + vpk + L"_dir.vpk");
  addVpk(g_root + L"\\" + L"platform\\platform_misc_dir.vpk");
  addLoose(g_root + L"\\hl2");
  addLoose(g_root + L"\\platform");
#endif
}

} // namespace

void init(const std::wstring &gameRoot) {
  std::lock_guard<std::mutex> lock(g_lock);
  g_root = gameRoot;
}

File::~File() {
  if (m_handle)
    CloseHandle(m_handle);
}

bool File::read(uint64_t offset, void *to, size_t length) const {
  if (offset > m_size || length > m_size - offset)
    return false;
  if (!m_handle) {
    if (length)
      std::memcpy(to, m_bytes.data() + offset, length);
    return true;
  }
  auto *at = static_cast<uint8_t *>(to);
  for (offset += m_base; length;) {
    // The position is the call's own, not the handle's.
    OVERLAPPED place = {};
    place.Offset = DWORD(offset);
    place.OffsetHigh = DWORD(offset >> 32);
    DWORD got = 0;
    if (!ReadFile(m_handle, at, DWORD(std::min<size_t>(length, 16u << 20)), &got, &place) || !got)
      return false;
    at += got, offset += got, length -= got;
  }
  return true;
}

bool File::read(uint64_t offset, size_t length, std::vector<uint8_t> &out) const {
  if (offset > m_size || length > m_size - offset)
    return false;
  out.resize(length);
  return read(offset, out.data(), length);
}

std::shared_ptr<const File> File::range(const std::wstring &path, uint64_t base, uint64_t length) {
  const HANDLE handle = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                                    nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
  if (handle == INVALID_HANDLE_VALUE)
    return nullptr;
  std::shared_ptr<File> file(new File);
  file->m_handle = handle;
  LARGE_INTEGER total;
  if (!GetFileSizeEx(handle, &total) || base > uint64_t(total.QuadPart))
    return nullptr;
  file->m_base = base;
  file->m_size = std::min(length, uint64_t(total.QuadPart) - base);
  return file;
}

std::shared_ptr<const File> File::openLoose(const std::wstring &path) { return range(path, 0, ~0ull); }

std::shared_ptr<const File> File::of(std::vector<uint8_t> bytes) {
  std::shared_ptr<File> file(new File);
  file->m_size = bytes.size();
  file->m_bytes = std::move(bytes);
  return file;
}

std::shared_ptr<const File> File::open(const std::string &path) {
  {
    std::lock_guard<std::mutex> lock(g_lock);
    index();
    const std::string key = normalize(path);
    if (!g_pak.entries.count(key))
      for (const auto &p : g_paths) {
        if (!p.directory.empty())
          if (auto file = openLoose(p.directory + widen(key)))
            return file;
        if (!p.vpk)
          continue;
        const auto it = p.vpk->entries.find(key);
        if (it == p.vpk->entries.end())
          continue;
        if (it->second.preloadBytes)
          break; // in two places: whole, below
        std::wstring archive;
        uint64_t base;
        p.vpk->locate(it->second, archive, base);
        auto file = range(archive, base, it->second.length);
        return file && file->size() == it->second.length ? file : nullptr;
      }
  }
  std::vector<uint8_t> bytes;
  return fs::read(path, bytes) ? of(std::move(bytes)) : nullptr;
}

void setPakfile(std::shared_ptr<const File> map, uint64_t offset, uint64_t length) {
  std::lock_guard<std::mutex> lock(g_lock);
  g_pak = {};
  if (!map || length < 22 || offset > map->size() || length > map->size() - offset)
    return;
  // End of central directory: the last "PK\5\6" (a comment of up to 64 KiB
  // may follow it).
  std::vector<uint8_t> d;
  auto u16 = [&](size_t at) { uint16_t v; std::memcpy(&v, d.data() + at, 2); return uint32_t(v); };
  auto u32 = [&](size_t at) { uint32_t v; std::memcpy(&v, d.data() + at, 4); return v; };
  const uint64_t tail = std::min<uint64_t>(length, 22 + 65535);
  if (!map->read(offset + length - tail, size_t(tail), d))
    return;
  size_t eocd = d.size() - 22;
  while (eocd > 0 && u32(eocd) != 0x06054b50)
    --eocd;
  if (u32(eocd) != 0x06054b50)
    return;
  const uint32_t count = u16(eocd + 10), start = u32(eocd + 16);
  const uint64_t end = length - tail + eocd;
  if (start > end || !map->read(offset + start, size_t(end - start), d))
    return;
  g_pak.file = std::move(map);
  g_pak.base = offset;
  g_pak.length = length;
  size_t at = 0;
  for (uint32_t i = 0; i < count && at + 46 <= d.size() && u32(at) == 0x02014b50; ++i) {
    const uint32_t method = u16(at + 10), stored = u32(at + 20), size = u32(at + 24), nameLength = u16(at + 28),
                   extra = u16(at + 30), comment = u16(at + 32), local = u32(at + 42);
    if (at + 46 + nameLength > d.size())
      break;
    std::string name(reinterpret_cast<const char *>(d.data() + at + 46), nameLength);
    // Stored (0), or LZMA (14: newer maps compress their pakfile).
    if ((method == 0 || method == 14) && uint64_t(local) + 30 + stored <= length)
      g_pak.entries[normalize(name)] = {local, stored, method == 0 ? stored : size, method == 14};
    at += 46 + nameLength + extra + comment;
  }
}

bool size(const std::string &path, uint64_t &out) {
  std::lock_guard<std::mutex> lock(g_lock);
  index();
  const std::string key = normalize(path);
  if (auto it = g_pak.entries.find(key); it != g_pak.entries.end()) {
    out = it->second.size;
    return true;
  }
  for (const auto &p : g_paths) {
    WIN32_FILE_ATTRIBUTE_DATA attributes;
    if (!p.directory.empty() && GetFileAttributesExW((p.directory + widen(key)).c_str(), GetFileExInfoStandard, &attributes) &&
        !(attributes.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)) {
      out = (uint64_t(attributes.nFileSizeHigh) << 32) | attributes.nFileSizeLow;
      return true;
    }
    if (p.vpk)
      if (auto it = p.vpk->entries.find(key); it != p.vpk->entries.end()) {
        out = uint64_t(it->second.preloadBytes) + it->second.length;
        return true;
      }
  }
  return engineRead(key, nullptr, 0, 0, &out);
}

bool read(const std::string &path, std::vector<uint8_t> &out, uint64_t offset, uint64_t length) {
  std::lock_guard<std::mutex> lock(g_lock);
  index();
  const std::string key = normalize(path);
  if (auto it = g_pak.entries.find(key); it != g_pak.entries.end()) {
    const Pak::Entry &e = it->second;
    if (offset > e.size)
      return false;
    length = std::min<uint64_t>(length, e.size - offset);
    if (e.lzma) {
      const auto *bytes = g_pak.bytes(key, e);
      if (!bytes)
        return false;
      out.assign(bytes->begin() + ptrdiff_t(offset), bytes->begin() + ptrdiff_t(offset + length));
      return true;
    }
    return g_pak.read(e, out, offset, length);
  }
  for (const auto &p : g_paths) {
    if (!p.directory.empty() && readFile(p.directory + widen(key), out, offset, length))
      return true;
    if (p.vpk)
      if (auto it = p.vpk->entries.find(key); it != p.vpk->entries.end())
        return p.vpk->read(it->second, out, offset, length);
  }
  return engineRead(key, &out, offset, length, nullptr);
}

// The engine's own answer for a file, whatever the index holds.
bool engineSize(const std::string &path, uint64_t &out) {
  std::lock_guard<std::mutex> lock(g_lock);
  return engineRead(normalize(path), nullptr, 0, 0, &out);
}

bool engineReadFile(const std::string &path, std::vector<uint8_t> &out, uint64_t offset, uint64_t length) {
  std::lock_guard<std::mutex> lock(g_lock);
  return engineRead(normalize(path), &out, offset, length, nullptr);
}

std::wstring locate(const std::string &path) {
  std::lock_guard<std::mutex> lock(g_lock);
  index();
  const std::wstring key = widen(normalize(path));
  for (const auto &p : g_paths)
    if (!p.directory.empty() && GetFileAttributesW((p.directory + key).c_str()) != INVALID_FILE_ATTRIBUTES)
      return p.directory + key;
  return {};
}

} // namespace proxy::fs
