#include "source_fs.h"
#include <windows.h>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>

static void require(bool value, const char *message) {
  if (!value) {
    std::fprintf(stderr, "%s\n", message);
    std::exit(1);
  }
}

static void modelArchive(const std::filesystem::path &path, const char *name, const std::string &contents) {
  std::filesystem::create_directories(path.parent_path());
  // One inline model entry, no preload or numbered archive.
  std::string tree;
  const auto string = [&](const char *s) { tree.append(s); tree.push_back(0); };
  const auto number = [&](uint32_t n, unsigned bytes) {
    for (unsigned i = 0; i < bytes; ++i) tree.push_back(char(n >> (8 * i)));
  };
  string("mdl"); string("models"); string(name);
  number(0, 4); number(0, 2); number(0x7fff, 2);
  number(0, 4); number(uint32_t(contents.size()), 4); number(0xffff, 2);
  string(""); string(""); string("");
  {
    std::ofstream vpk(path, std::ios::binary);
    const uint32_t header[] = {0x55aa1234, 1, uint32_t(tree.size())};
    vpk.write(reinterpret_cast<const char *>(header), sizeof(header));
    vpk.write(tree.data(), std::streamsize(tree.size()));
    vpk << contents;
  }
}

// A map file with a stored zip in the middle, as a BSP's pakfile lump.
static void pakfile(const std::filesystem::path &path) {
  std::string zip, directory;
  const auto number = [](std::string &to, uint32_t n, unsigned bytes) {
    for (unsigned i = 0; i < bytes; ++i) to.push_back(char(n >> (8 * i)));
  };
  uint32_t count = 0;
  const auto add = [&](const std::string &name, const std::string &contents) {
    const uint32_t local = uint32_t(zip.size()), size = uint32_t(contents.size());
    zip += "PK\3\4";
    number(zip, 10, 2); number(zip, 0, 2); number(zip, 0, 2); number(zip, 0, 4); number(zip, 0, 4);
    number(zip, size, 4); number(zip, size, 4); number(zip, uint32_t(name.size()), 2);
    number(zip, 3, 2); // an extra field in the local header alone
    zip += name + "xyz" + contents;
    directory += "PK\1\2";
    number(directory, 10, 2); number(directory, 10, 2); number(directory, 0, 2); number(directory, 0, 2);
    number(directory, 0, 4); number(directory, 0, 4); number(directory, size, 4); number(directory, size, 4);
    number(directory, uint32_t(name.size()), 2); number(directory, 0, 2); number(directory, 0, 2);
    number(directory, 0, 2); number(directory, 0, 2); number(directory, 0, 4); number(directory, local, 4);
    directory += name;
    ++count;
  };
  add("materials/Map/Embedded.vmt", "embedded material");
  add("models/packed.mdl", "the map's own");
  const uint32_t start = uint32_t(zip.size());
  zip += directory + "PK\5\6";
  number(zip, 0, 4); number(zip, count, 2); number(zip, count, 2); number(zip, uint32_t(directory.size()), 4);
  number(zip, start, 4); number(zip, 7, 2);
  zip += "comment";
  std::ofstream(path, std::ios::binary) << std::string(1000, 'a') << zip << std::string(500, 'b');

  const auto map = proxy::fs::File::openLoose(path.wstring());
  require(map && map->size() == 1500 + zip.size(), "A loose file opens for reading in parts");
  std::vector<uint8_t> bytes;
  require(map->read(998, 4, bytes) && std::string(bytes.begin(), bytes.end()) == "aaPK", "A range is read in place");
  require(!map->read(map->size() - 1, 2, bytes), "A range past the end is refused");
  proxy::fs::setPakfile(map, 1000, zip.size());
  uint64_t size = 0;
  require(proxy::fs::size("materials/map/embedded.vmt", size) && size == 17, "Pakfile entries have their size");
  require(proxy::fs::read("materials/map/embedded.vmt", bytes) &&
              std::string(bytes.begin(), bytes.end()) == "embedded material", "Pakfile entries are read from the map");
  require(proxy::fs::read("materials/map/embedded.vmt", bytes, 9, 100) &&
              std::string(bytes.begin(), bytes.end()) == "material", "So are parts of them");
  require(proxy::fs::read("models/packed.mdl", bytes) && std::string(bytes.begin(), bytes.end()) == "the map's own",
          "The pakfile comes before the game's content");
  const auto entry = proxy::fs::File::open("models/packed.mdl");
  require(entry && entry->size() == 13, "And for reading in parts");
  proxy::fs::setPakfile(nullptr);
  const auto archived = proxy::fs::File::open("models/packed.mdl");
  require(archived && archived->size() == 6 && archived->read(1, 3, bytes) &&
              std::string(bytes.begin(), bytes.end()) == "ack", "A VPK entry is read in parts, without the pakfile");
  require(!proxy::fs::File::open("models/none.mdl"), "A file that is nowhere does not open");
}

int main(int argc, char **argv) {
  require(argc == 2 || (argc == 3 && std::string(argv[2]) == "without-mounts"), "Supply a scratch directory");
  const bool mountsEnabled = argc == 2;
  const auto root = std::filesystem::absolute(argv[1]);
  std::filesystem::create_directories(root / "garrysmod/models");
  std::ofstream(root / "garrysmod/models/loose.mdl", std::ios::binary) << "loose";
  modelArchive(root / "garrysmod/garrysmod_dir.vpk", "packed", "packed");
  const auto first = root / L"mounted game \u03bb", second = root / "second game";
  modelArchive(first / "game_pak_dir.vpk", "external", "external archive");
  modelArchive(first / "other_dir.vpk", "override", "archive value");
  std::filesystem::create_directories(first / "models");
  std::filesystem::create_directories(second / "models");
  std::filesystem::create_directories(root / "garrysmod/addons/custom/models");
  std::ofstream(first / "models/override.mdl") << "loose override";
  std::ofstream(first / "models/ordering.mdl") << "first root";
  std::ofstream(second / "models/ordering.mdl") << "second root";
  std::ofstream(first / "models/priority.mdl") << "mounted root";
  std::ofstream(root / "garrysmod/addons/custom/models/priority.mdl") << "addon";
  const auto mounts = (root / "missing directory").wstring() + L"; ; " + first.wstring() +
                      L";" + second.wstring() + L";" + first.wstring() + L";";
  require(SetEnvironmentVariableW(L"OPENREMIX_PROXY_CONTENT_MOUNTS", mountsEnabled ? mounts.c_str() : nullptr),
          "Configure explicit process-local content roots");
  proxy::fs::init(root.wstring());
  for (const char *name : {"models/packed.mdl", "./MODELS/packed.mdl", ".\\.\\models\\packed.mdl",
                            "models//packed.mdl", "models\\\\packed.mdl", ".//models/\\/packed.mdl"}) {
    uint64_t size = 0;
    std::vector<uint8_t> bytes;
    require(proxy::fs::size(name, size) && size == 6, "Relative model prefix must resolve VPK size");
    require(proxy::fs::read(name, bytes) && std::string(bytes.begin(), bytes.end()) == "packed",
            "Relative model prefix must resolve VPK content");
  }
  require(!proxy::fs::locate("./models/loose.mdl").empty(), "Loose lookup uses the same normalization");
  pakfile(root / "map.bsp");
  if (!mountsEnabled) {
    uint64_t size = 0;
    require(!proxy::fs::size("models/external.mdl", size), "Unset mount list retains the original content roots");
    std::puts("Default Source content roots passed without optional mounts");
    return 0;
  }
  const auto expect = [&](const char *name, const std::string &expected) {
    uint64_t size = 0;
    std::vector<uint8_t> bytes;
    require(proxy::fs::size(name, size) && size == expected.size(), "Mounted file size agrees with its selected source");
    require(proxy::fs::read(name, bytes) && std::string(bytes.begin(), bytes.end()) == expected,
            "Mounted content preserves directory and loose/archive precedence");
  };
  expect("models/external.mdl", "external archive");
  expect("models/override.mdl", "loose override");
  expect("models/ordering.mdl", "first root");
  expect("models/priority.mdl", "addon");
  const auto located = proxy::fs::locate("models/override.mdl");
  require(!located.empty() && std::filesystem::equivalent(located, first / "models/override.mdl"),
          "Loose mounted paths retain spaces and Unicode directory names");
  std::puts("Source loose/VPK paths and explicit mounted-game content passed");
}
