#include "workshop_content.h"
#include "d3d_hooks.h"
#include "diag.h"
#include <bcrypt.h>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <thread>
#include <utility>

namespace fs = std::filesystem;
using namespace proxy::workshop;

namespace proxy::diag {
void stage(const char *, ...) {}
}
namespace proxy::d3d {
void *patchModuleImport(HMODULE, const char *, const char *, void *) { return nullptr; }
}

namespace {
void require(bool ok, const char *what) {
  if (!ok) {
    std::fprintf(stderr, "Workshop: %s\n", what);
    std::exit(1);
  }
}

void write(const fs::path &file, const std::string &data) {
  fs::create_directories(file.parent_path());
  require(bool(std::ofstream(file, std::ios::binary).write(data.data(), std::streamsize(data.size()))), "write");
}
std::string contents(const fs::path &file) {
  std::ifstream in(file, std::ios::binary);
  return {std::istreambuf_iterator<char>(in), {}};
}

std::string sha(const std::string &text) {
  BCRYPT_ALG_HANDLE alg = nullptr;
  BCRYPT_HASH_HANDLE hash = nullptr;
  BYTE digest[32];
  require(!BCryptOpenAlgorithmProvider(&alg, BCRYPT_SHA256_ALGORITHM, nullptr, 0) &&
              !BCryptCreateHash(alg, &hash, nullptr, 0, nullptr, 0, 0) &&
              !BCryptHashData(hash, (PUCHAR)text.data(), ULONG(text.size()), 0) &&
              !BCryptFinishHash(hash, digest, sizeof(digest), 0), "SHA-256");
  BCryptDestroyHash(hash);
  BCryptCloseAlgorithmProvider(alg, 0);
  std::string out;
  for (auto byte : digest) {
    out += "0123456789abcdef"[byte >> 4];
    out += "0123456789abcdef"[byte & 15];
  }
  return out;
}
std::string number(uint64_t value, int bytes) {
  std::string out;
  while (bytes--) {
    out += char(value);
    value >>= 8;
  }
  return out;
}
std::string zip(const std::string &name, const std::string &payload) {
  const auto size = number(payload.size(), 4);
  const auto fields = number(20, 2) + std::string(12, 0) + size + size + number(name.size(), 2);
  const auto local = "PK\3\4" + fields + number(5, 2) + name + "extra" + payload;
  const auto directory = "PK\1\2" + number(20, 2) + fields + std::string(16, 0) + name;
  return local + directory + "PK\5\6" + number(0, 4) + number(1, 2) + number(1, 2) +
         number(directory.size(), 4) + number(local.size(), 4) + number(3, 2) + "end";
}

const std::string layer = "rtx-remix/mods/test/";
const std::string first = "DDS " + std::string(160, 'a'), second = "DDS " + std::string(160, 'b');
const std::string inside = "DDS " + std::string(400, 'x');
std::string archive(const std::string &dds, bool bad = false, bool createOnly = false) {
  std::string manifest = R"({"schema":1,"id":"test","version":"1.0.0","kinds":["root-files","lua-addon"],)"
                         R"("root_files":[{"path":"rtx-remix/mods/test","policy":")";
  manifest += createOnly ? "create-only" : "replace-owned";
  manifest += R"("},{"path":"garrysmod/addons/test"}],"requires_remix":true,"files":{)";
  std::vector<std::pair<std::string, std::string>> files = {
      {layer + "mod.usda", dds == first ? "stage 1" : "stage 2"},
      {layer + "maps/wall.dds", dds}, {layer + "textures-1.usdz", zip("maps/inside.dds", inside)},
      {layer + "textures-2.usdz", zip("../outside.dds", inside)},
      {layer + "other.usdz", "stage"}, {"garrysmod/addons/test/lua/client.lua", "lua"}};
  for (auto &[name, data] : files) {
    name = "native/root/" + name;
    manifest += "\"" + name + "\":{\"size\":" + std::to_string(data.size()) + ",\"sha256\":\"" + sha(data) + "\"},";
  }
  manifest.pop_back();
  files.emplace_back("native/manifest.json", manifest + "}}");
  if (bad)
    files[1].second.back() ^= 1;
  std::string index = "GMAD\3" + std::string(24, 0), data;
  unsigned n = 0;
  for (auto &[name, contents] : files) {
    index += number(++n, 4) + name + '\0' + number(contents.size(), 8) + number(0, 4);
    data += contents;
  }
  return index + number(0, 4) + data + number(0, 4);
}

TextureReader reader{};
int accept(const TextureReader *r) {
  require(r->structSize == sizeof(reader) && r->version == 1 && r->read, "reader ABI");
  reader = *r;
  return 0;
}
uint64_t read(const fs::path &file, uint64_t at = 0, void *out = nullptr, uint64_t n = 0) {
  return reader.read(reader.userData, file.generic_u8string().c_str(), at, out, n);
}
} // namespace

int main(int argc, char **argv) {
  require(argc == 2, "fixture directory");
  const auto root = fs::absolute(argv[1]) / ("workshop-" + std::to_string(GetCurrentProcessId()));
  require(fs::create_directories(root), "new fixture directory");
  const auto game = root / L"game-\u03b1", apps = root / "steamapps", mod = game / "mods/test";
  const auto record = game / "state.txt", gma = apps / "workshop/content/4000/123/test.gma";
  const auto acf = apps / "workshop/appworkshop_4000.acf", disabled = game / "garrysmod/cfg/addonnomount.txt";
  const auto wall = mod / "maps/wall.dds", nested = mod / "maps/inside.dds", stage = mod / "mod.usda";
  const auto addon = game / "garrysmod/addons/test/lua/client.lua";
  const std::string subscribed = R"("AppWorkshop" { "WorkshopItemDetails" { "123" { "subscribedby" "42" } } })";
  fs::create_directories(game);
  Options o{game.wstring(), mod.parent_path().wstring(), record.wstring(), apps.wstring(), {}};
  write(acf, subscribed);
  write(gma, archive(first));
  deploy(o);
  require(contents(wall) == first && fs::exists(mod / "textures-1.usdz"), "legacy layout");
  o.setTextureReader = accept;
  const HANDLE lock = CreateFileW((record.wstring() + L".lock").c_str(), GENERIC_WRITE | DELETE, 0, nullptr,
                                  OPEN_ALWAYS, FILE_FLAG_DELETE_ON_CLOSE, nullptr);
  require(lock != INVALID_HANDLE_VALUE, "hold deployment lock");
  std::thread firstClient([&] {
    std::this_thread::sleep_for(std::chrono::milliseconds(250));
    CloseHandle(lock);
  });
  deploy(o);
  firstClient.join();
  require(!fs::exists(wall) && !fs::exists(mod / "textures-1.usdz"), "upgrade retires known copies");
  require(contents(stage) == "stage 1" && contents(addon) == "lua" && fs::exists(mod / "other.usdz") &&
              fs::exists(mod / "textures-2.usdz"), "stages, Lua and unsupported packages stay loose");
  require(!read(mod.parent_path() / "outside.dds") && !read(addon) && !read(stage), "no unrelated paths");
  require(read(mod / "MAPS/Wall.DDS") == first.size() && read(nested) == inside.size(), "case and nested lookup");
  const auto extended = "\\\\?\\" + wall.u8string();
  require(reader.read(reader.userData, extended.c_str(), 0, nullptr, 0) == first.size(), "extended lookup");
  char data[8]{};
  require(!read(wall, first.size() - 1, data, 2) && !read(nested, UINT64_MAX, data, 4) &&
              !read(wall, 1, data, UINT64_MAX), "range boundaries");
  fs::rename(gma, gma.parent_path() / "previous");
  write(gma, archive(second));
  const auto check = [&](fs::path path, char c) {
    for (int i = 0; i < 1000; ++i) {
      char bytes[16]{};
      require(read(path, 4 + i % 140, bytes, 16) == 16 && std::string(bytes, 16) == std::string(16, c),
              "concurrent reads from original handle");
    }
  };
  std::thread a(check, wall, 'a'), b(check, nested, 'x');
  a.join();
  b.join();
  shutdown();
  require(!read(wall), "shutdown releases the archive");
  deploy(o);
  require(contents(stage) == "stage 2" && read(wall, 4, data, 1) == 1 && data[0] == 'b', "next start updates");
  shutdown();
  const auto warm = contents(record);
  deploy(o);
  require(read(wall) && contents(record) == warm, "warm deployment");
  shutdown();
  o.setTextureReader = [](const TextureReader *) { return 1; };
  deploy(o);
  require(contents(wall) == second && fs::exists(mod / "textures-1.usdz"), "declined reader restores loose files");
  const auto stamp = fs::last_write_time(wall);
  write(wall, first);
  fs::last_write_time(wall, stamp);
  o.setTextureReader = accept;
  write(gma, archive(first, true));
  deploy(o);
  require(contents(stage) == "stage 2" && contents(wall) == first && fs::exists(mod / "textures-1.usdz") &&
              !read(nested), "no partial migration on failed hash");
  shutdown();
  write(gma, archive(second));
  const auto edited = zip("maps/inside.dds", second);
  write(mod / "textures-1.usdz", edited);
  deploy(o);
  require(contents(wall) == first && read(wall) == second.size(), "same-size loose edit wins");
  require(read(nested) == second.size() && read(nested, 4, data, 1) == 1 && data[0] == 'b', "edited USDZ wins");
  shutdown();
  deploy(o);
  require(read(nested) == second.size(), "unowned loose container still wins on next start");
  shutdown();
  o.setTextureReader = nullptr;
  deploy(o);
  deploy(o);
  require(contents(wall) == first && contents(mod / "textures-1.usdz") == edited,
          "keep loose edits on downgrade and subsequent starts");
  o.setTextureReader = accept;
  write(disabled, R"("addonnomount" { "1" "123" })");
  deploy(o);
  require(contents(wall) == first && contents(mod / "textures-1.usdz") == edited && !read(wall) &&
              !fs::exists(stage) && !fs::exists(addon), "disable keeps edits");
  fs::remove(disabled);
  fs::remove(wall);
  fs::remove(mod / "textures-1.usdz");
  write(gma, archive(first, false, true));
  deploy(o);
  require(contents(wall) == first && !read(wall), "create-only stays loose");
  write(acf, R"("AppWorkshop" { "WorkshopItemDetails" { "123" {} } })");
  deploy(o);
  require(!fs::exists(wall) && !fs::exists(stage) && !read(nested), "no subscriber");
  write(wall, "mine");
  write(acf, subscribed);
  write(gma, archive(second));
  deploy(o);
  require(contents(wall) == "mine" && !read(wall) && !fs::exists(stage), "unmanaged mod not claimed");
  shutdown();
  fs::remove(wall);
  o.modsDir = L"\\\\?\\" + mod.parent_path().wstring();
  o.setTextureReader = nullptr;
  deploy(o);
  const HANDLE busy = CreateFileW(wall.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, 0, nullptr);
  require(busy != INVALID_HANDLE_VALUE, "locked texture");
  o.setTextureReader = accept;
  deploy(o);
  require(fs::exists(wall) && read(wall) == second.size() && read(nested) == inside.size() &&
              !fs::exists(mod / "textures-1.usdz"), "extended root and locked duplicate");
  shutdown();
  CloseHandle(busy);
  deploy(o);
  require(!fs::exists(wall) && read(wall) == second.size(), "retirement retried after unlock");
  shutdown();
  fs::remove_all(root);
  return 0;
}
