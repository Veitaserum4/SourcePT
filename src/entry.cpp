// The DLL's entry point (meson.build: -e). At process exit Windows has ended
// the other threads and the runtime is on its way out, or gone: the C runtime
// must not destroy this DLL's globals then. A material's deleter looked itself
// up in a table destroyed before it, a crash at every quit. The memory goes
// with the process. An unload while the process lives on is as usual.
#include <windows.h>

extern "C" {
BOOL WINAPI DllMainCRTStartup(HINSTANCE instance, DWORD reason, LPVOID reserved);
BOOL WINAPI DllMain(HINSTANCE instance, DWORD reason, LPVOID reserved);

BOOL WINAPI ProxyEntry(HINSTANCE instance, DWORD reason, LPVOID reserved) {
  if (reason == DLL_PROCESS_DETACH && reserved) // set: the process ends
    return DllMain(instance, reason, reserved);
  return DllMainCRTStartup(instance, reason, reserved);
}
}
