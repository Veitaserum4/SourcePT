// Runs the proxy's search of Garry's Mod's engine code (src/gmod_build.cpp)
// on an installation's DLLs without starting the game: what is found and
// where, and which hooks would be off. After a game update:
//
//   gmod-build-check "<...>/GarrysMod"
//
// Exit code: the number of groups not found (0: every hook installs).
#include "gmod_build.h"

#include <windows.h>

#include <cstdio>
#include <string>

namespace {

// Mapped as an image (sections and relocations, no imports, no entry point):
// what the search reads of a loaded module.
HMODULE map(const std::string &root, const char *const *places, const char *file) {
  for (const char *const *place = places; *place; ++place) {
    const std::string path = root + "\\" + *place + "\\" + file;
    if (HMODULE module = LoadLibraryExA(path.c_str(), nullptr, DONT_RESOLVE_DLL_REFERENCES)) {
      std::printf("%s\n", path.c_str());
      return module;
    }
  }
  std::printf("%s: not found\n", file);
  return nullptr;
}

void line(const char *text) { std::printf("%s\n", text); }

} // namespace

int main(int argc, char **argv) {
  if (argc < 2) {
    std::printf("usage: gmod-build-check <Garry's Mod folder>\n");
    return 100;
  }
  const std::string root = argv[1];
  static const char *const kBin[] = {"bin\\win64", nullptr};
  static const char *const kClient[] = {"garrysmod\\bin\\win64", "bin\\win64", nullptr};
  map(root, kBin, "engine.dll");
  map(root, kClient, "client.dll");
  map(root, kBin, "materialsystem.dll");
  // The game's own shader API: under its own name, or the one the proxy's
  // installation renamed.
  HMODULE api = map(root, kBin, "shaderapidx9_orig.dll");
  if (!api)
    api = map(root, kBin, "shaderapidx9.dll");

  using namespace proxy;
  // IShaderAPI::Bind: in the game the function in the interface's slot; here
  // by how it starts.
  const void *bind = nullptr;
  pe::Module shaderApi;
  if (api && shaderApi.open(api)) {
    pe::Pattern entry{"IShaderAPI::Bind", "48 89 74 24 10 57 48 83 EC 20 48 8B F1 48 8B FA 48 8B 89 ? ? ? ? 48 85 C9 74", 0};
    if (entry.find(shaderApi) && entry.count == 1)
      bind = shaderApi.at<void>(entry.rva);
    else
      std::printf("IShaderAPI::Bind: %u candidates in the shader API\n", entry.count);
  }
  const gmod_build::Engine &engine = gmod_build::engine();
  const gmod_build::Client *client = gmod_build::client();
  const gmod_build::Materials &materials = gmod_build::materials(bind);
  if (engine.failure)
    std::printf("%s\n", engine.failure);
  if (!client)
    std::printf("client.dll not readable\n");
  const int failures = gmod_build::report(engine, client, &materials, &gmod_build::transitions(api), &line) + (engine.failure ? 1 : 0) + (client ? 0 : 1);
  std::printf("%d not found\n", failures);
  return failures;
}
