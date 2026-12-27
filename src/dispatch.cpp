// The all-in-one build (meson -Dgame=all): every variant of this architecture
// is linked into the DLL, each in its own namespace and with its C symbols
// prefixed by its name (tools/rename_variant.py), and this file holds the
// DLL's real entry points and exports. When the DLL is loaded it finds which
// game it is in, and from then on DllMain, CreateInterface and the openremix_*
// exports are that variant's. The others stay unused: their code runs nothing
// but the initializers of their globals.
//
// The game is found by the executable (Garry's Mod, Left 4 Dead 2, Portal 2,
// INFRA, Source Filmmaker)
// and, among the games started by hl2.exe, by the engine build beside the
// proxy: where its shader API keeps the bound material (IShaderAPI::Bind, as
// engine_materials.cpp checks it) and how its material system's variable
// getters ask for the call queue. OPENREMIX_PROXY_GAME=<variant> overrides it
// (the meson names: sdk2013sp-x32, fof, ...). The choice is left in the
// environment as OPENREMIX_PROXY_VARIANT.
#include <windows.h>

#include <cstdint>
#include <cstring>
#include <string>
#include <vector>

#include "proxy_variants.h" // PROXY_VARIANT_LIST: V(<variant>) for each one built

#define PROXY_EXPORTS(X)                                                                                              \
  X(openremix_ui_set_callback)                                                                                        \
  X(openremix_ui_append)                                                                                              \
  X(openremix_set_legacy_variable)                                                                                    \
  X(openremix_proxy_load_map)                                                                                         \
  X(openremix_proxy_provides_prop)                                                                                    \
  X(openremix_proxy_world_lists)                                                                                      \
  X(openremix_proxy_overlays)

extern "C" {
// Each variant's entry points. The exports are only jumped to, whatever
// their parameters: declared without any.
#define V(variant)                                                                                                    \
  BOOL WINAPI variant##_DllMain(HINSTANCE, DWORD, LPVOID);                                                            \
  void *variant##_CreateInterface(const char *, int *);                                                               \
  void variant##_openremix_ui_set_callback();                                                                         \
  void variant##_openremix_ui_append();                                                                               \
  void variant##_openremix_set_legacy_variable();                                                                     \
  void variant##_openremix_proxy_load_map();                                                                          \
  void variant##_openremix_proxy_provides_prop();                                                                     \
  void variant##_openremix_proxy_world_lists();                                                                       \
  void variant##_openremix_proxy_overlays();
PROXY_VARIANT_LIST
#undef V

// Marker for other modules: the original shader API is shaderapidx9_orig.dll.
__declspec(dllexport) int openremix_shaderapi_proxy = 1;

// The chosen variant's exports, which the exported names jump to.
#define X(name) void *openremix_dispatch_##name = nullptr;
PROXY_EXPORTS(X)
#undef X
}

// The exported functions: a jump to the chosen variant's, so that the
// arguments, the return value and the calling convention are untouched.
#ifdef _WIN64
#define X(name)                                                                                                       \
  asm(".text\n.globl " #name "\n" #name ":\n  jmp *openremix_dispatch_" #name "(%rip)\n");
#else
#define X(name)                                                                                                       \
  asm(".text\n.globl _" #name "\n_" #name ":\n  jmp *_openremix_dispatch_" #name "\n");
#endif
PROXY_EXPORTS(X)
#undef X

namespace {

struct Variant {
  const char *name; // as the symbols have it: sdk2013sp_x32
  BOOL(WINAPI *dllMain)(HINSTANCE, DWORD, LPVOID);
  void *(*createInterface)(const char *, int *);
  void (*uiSetCallback)(), (*uiAppend)(), (*setLegacyVariable)(), (*loadMap)(), (*providesProp)(), (*worldLists)(),
      (*overlays)();
};

const Variant kVariants[] = {
#define V(variant)                                                                                                    \
  {#variant,                                                                                                          \
   &variant##_DllMain,                                                                                                \
   &variant##_CreateInterface,                                                                                        \
   &variant##_openremix_ui_set_callback,                                                                              \
   &variant##_openremix_ui_append,                                                                                    \
   &variant##_openremix_set_legacy_variable,                                                                          \
   &variant##_openremix_proxy_load_map,                                                                               \
   &variant##_openremix_proxy_provides_prop,                                                                          \
   &variant##_openremix_proxy_world_lists,                                                                            \
   &variant##_openremix_proxy_overlays},
    PROXY_VARIANT_LIST
#undef V
};

const Variant *g_variant = nullptr;

const Variant *find(const char *name) {
  for (const Variant &variant : kVariants) {
    // "sdk2013sp-x32" names sdk2013sp_x32.
    size_t i = 0;
    for (; name[i] && variant.name[i]; ++i) {
      const char c = name[i];
      if ((c == '-' ? '_' : c >= 'A' && c <= 'Z' ? char(c + 32) : c) != variant.name[i])
        break;
    }
    if (!name[i] && !variant.name[i])
      return &variant;
  }
  return nullptr;
}

std::wstring lower(std::wstring text) {
  if (!text.empty())
    CharLowerBuffW(text.data(), DWORD(text.size()));
  return text;
}

std::vector<uint8_t> readFile(const std::wstring &path) {
  std::vector<uint8_t> bytes;
  HANDLE file = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                            OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
  if (file == INVALID_HANDLE_VALUE)
    return bytes;
  LARGE_INTEGER size = {};
  if (GetFileSizeEx(file, &size) && size.QuadPart > 0 && size.QuadPart < (64ll << 20)) {
    bytes.resize(size_t(size.QuadPart));
    DWORD read = 0;
    if (!ReadFile(file, bytes.data(), DWORD(bytes.size()), &read, nullptr) || read != bytes.size())
      bytes.clear();
  }
  CloseHandle(file);
  return bytes;
}

// Where `pattern` (n bytes) is in `bytes`: the offset after it, or 0.
size_t after(const std::vector<uint8_t> &bytes, const uint8_t *pattern, size_t n) {
  for (size_t at = 0; at + n <= bytes.size(); ++at)
    if (bytes[at] == pattern[0] && std::memcmp(bytes.data() + at, pattern, n) == 0)
      return at + n;
  return 0;
}

// The variant of the game this process is, by name (nullptr: not known).
const char *detect(HINSTANCE self) {
  wchar_t path[MAX_PATH] = {};
  GetModuleFileNameW(nullptr, path, MAX_PATH);
  std::wstring exe = lower(path);
  exe.erase(0, exe.find_last_of(L"\\/") + 1);
#ifdef _WIN64
  // Garry's Mod (gmod.exe in bin/win64, started by gmod_win64.exe); any
  // other 64-bit game is on the Source SDK 2013 Multiplayer engine.
  (void)self;
  return exe.rfind(L"gmod", 0) == 0 ? "gmod" : "sdk2013mp_x64";
#else
  if (exe.find(L"left4dead2") != std::wstring::npos)
    return "l4d2";
  if (exe.find(L"portal2") != std::wstring::npos)
    return "portal2";
  if (exe == L"infra.exe")
    return "infra";
  if (exe == L"sfm.exe")
    return "sfm";
  // hl2.exe: by the engine's modules beside the proxy.
  GetModuleFileNameW(self, path, MAX_PATH);
  std::wstring directory = path;
  directory.erase(directory.find_last_of(L"\\/") + 1);
  const std::vector<uint8_t> shaderApi = readFile(directory + L"shaderapidx9_orig.dll");
  // IShaderAPI::Bind: push ebp; mov ebp,esp; push ebx; mov ebx,ecx; push edi;
  // mov edi,[ebp+8]; mov ecx,[ebx+m_pMaterial]
  static const uint8_t kBind[] = {0x55, 0x8B, 0xEC, 0x53, 0x8B, 0xD9, 0x57, 0x8B, 0x7D, 0x08, 0x8B, 0x8B};
  uint32_t material = 0;
  if (const size_t at = after(shaderApi, kBind, sizeof(kBind)); at && at + 4 <= shaderApi.size())
    std::memcpy(&material, shaderApi.data() + at, 4);
  if (material == 0xde34)
    return "hl2rtx";
  if (material == 0x2c40)
    return "sdk2013mp_x32";
  if (material == 0x2b38) {
    // Source SDK 2013 Singleplayer and Fistful of Frags' older Multiplayer
    // build have this one. CMaterialVar's getters ask CMaterialSystem's slot
    // 143 for the call queue in Fistful of Frags (call [eax+0x23c]; test
    // eax,eax; je; test byte [esi+0x1c],0x80), 138 in the Singleplayer build.
    static const uint8_t kFofGetter[] = {0xFF, 0x90, 0x3C, 0x02, 0x00, 0x00, 0x85, 0xC0, 0x74, 0x2C, 0xF6, 0x46, 0x1C, 0x80};
    return after(readFile(directory + L"materialsystem.dll"), kFofGetter, sizeof(kFofGetter)) ? "fof" : "sdk2013sp_x32";
  }
  return nullptr;
#endif
}

void choose(HINSTANCE self) {
  char forced[64] = {};
  const DWORD n = GetEnvironmentVariableA("OPENREMIX_PROXY_GAME", forced, sizeof(forced));
  if (n && n < sizeof(forced))
    g_variant = find(forced);
  if (!g_variant)
    if (const char *name = detect(self))
      g_variant = find(name);
  // An engine none of the checks knows, or a variant this DLL was built
  // without: the first one, whose own checks then say what does not match.
  if (!g_variant)
    g_variant = &kVariants[0];
  SetEnvironmentVariableA("OPENREMIX_PROXY_VARIANT", g_variant->name);
  openremix_dispatch_openremix_ui_set_callback = reinterpret_cast<void *>(g_variant->uiSetCallback);
  openremix_dispatch_openremix_ui_append = reinterpret_cast<void *>(g_variant->uiAppend);
  openremix_dispatch_openremix_set_legacy_variable = reinterpret_cast<void *>(g_variant->setLegacyVariable);
  openremix_dispatch_openremix_proxy_load_map = reinterpret_cast<void *>(g_variant->loadMap);
  openremix_dispatch_openremix_proxy_provides_prop = reinterpret_cast<void *>(g_variant->providesProp);
  openremix_dispatch_openremix_proxy_world_lists = reinterpret_cast<void *>(g_variant->worldLists);
  openremix_dispatch_openremix_proxy_overlays = reinterpret_cast<void *>(g_variant->overlays);
}

} // namespace

extern "C" __declspec(dllexport) void *CreateInterface(const char *name, int *returnCode) {
  return g_variant->createInterface(name, returnCode);
}

BOOL WINAPI DllMain(HINSTANCE instance, DWORD reason, LPVOID reserved) {
  if (reason == DLL_PROCESS_ATTACH)
    choose(instance);
  return g_variant ? g_variant->dllMain(instance, reason, reserved) : TRUE;
}
