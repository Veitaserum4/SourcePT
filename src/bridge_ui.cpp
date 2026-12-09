// The x86 games: the runtime's own UI (remix_ui.h). OpenRemix runs in the
// bridge's 64-bit host process, its window and SDL input there. The game
// window's keys are forwarded to the host (remix_bridge.dll!
// remixapi_bridge_InjectInputEXT) so that the runtime sees its own shortcuts
// (the UI's: Alt+X unless its settings say otherwise), and the UI state it
// leaves is followed (GetUIState, which the bridge answers from the last
// frame the host executed). While the UI is open the window's input goes to
// the host instead of the game, as l4d2-rtx's imgui.cpp did. Key-ups still
// reach the game (no stuck keys); raw mouse input (WM_INPUT) does not (it
// would turn the camera). The engine shows the OS cursor meanwhile
// (ISurface::SetCursorAlwaysVisible, game.h; Portal 2 and Source Filmmaker:
// an input context of the proxy's on top of the input stack, which also stops
// the mouse look).
// The library loader (remixapi_lib_*) is remix_output's.
#define REMIX_WINAPI_NO_LIBRARY_LOADER
#include "remix_ui.h"

#include "game.h"
#ifdef PROXY_X86_ENGINE
#include "x86_engine.h"
#endif
#include "pe_module.h"

#include <atomic>
#include <cstdio>
#include <cstring>
#include <initializer_list>

namespace proxy::remix_ui {
namespace {

HWND g_window = nullptr;
WNDPROC g_previous = nullptr;
remixapi_Interface *g_api = nullptr;
std::atomic<bool> g_active{false};
char g_status[200] = "not installed";
std::atomic<unsigned> g_toggles{0};
std::atomic<uint64_t> g_forwarded{0};
const char *g_injectState = "not looked up";

// remixapi_bridge_InjectInputEXT(type, code, down, x, y, wheel): type 0 mouse
// move, 1 button (code 1 left, 2 middle, 3 right), 2 wheel (notches), 3 key
// (virtual key), 4 text (UTF-32), 5 focus (down: gained); client pixels.
enum Input : uint32_t { Motion = 0, Button = 1, Wheel = 2, Key = 3, Text = 4, Focus = 5 };
using InjectFn = remixapi_ErrorCode(REMIXAPI_CALL *)(uint32_t, uint32_t, uint32_t, int32_t, int32_t, float);

void inject(Input type, uint32_t code, bool down, int32_t x = 0, int32_t y = 0, float wheel = 0) {
  static const InjectFn fn = [] {
    HMODULE bridge = proxy::game::runtimeModule();
    InjectFn found = nullptr;
    for (const char *name : {"remixapi_bridge_InjectInputEXT", "remixapi_bridge_InjectInputEXT@24",
                             "_remixapi_bridge_InjectInputEXT@24"})
      if (!found && bridge)
        found = reinterpret_cast<InjectFn>(reinterpret_cast<void *>(GetProcAddress(bridge, name)));
    g_injectState = found ? "ok" : "remixapi_bridge_InjectInputEXT not exported";
    return found;
  }();
  if (fn) {
    fn(type, code, down ? 1 : 0, x, y, wheel);
    ++g_forwarded;
  }
}

#ifdef PROXY_INPUT_STACK
// Portal 2, Source Filmmaker (game.h): the proxy's input context, enabled
// while the UI is open.
// Pushed at the first open, when the engine's, the surface's and the client's
// are all there; one pushed since (above it) gets a new context on top (the
// old one stays, disabled). Closing puts the cursor at the window's centre
// first: the client's mouse look reads the cursor's distance from there.
// Main thread (the window's messages).
void *g_inputStack = nullptr;
void *g_context = nullptr;
const char *g_cursorState = "not looked up";
unsigned g_contexts = 0;

bool inputStack() {
  static const bool found = [] {
    using proxy::pe::Module;
    Module input;
    void *stack = proxy::pe::createInterface("inputsystem.dll", proxy::game::kInputStackInterface);
    if (!input.open("inputsystem.dll") || !stack) {
      g_cursorState = "no input stack";
      return false;
    }
    void **vtable = *static_cast<void ***>(stack);
    // The slots' first bytes (CInputStackSystem, inputsystem.dll 0x1230,
    // 0x1190, 0x1070 in the build this was written for; Source Filmmaker's
    // of 2014 has the same code at the same places).
    const struct {
      unsigned slot;
      const char *bytes;
    } expected[] = {
        {proxy::game::kSlotPushInputContext, "53 56 57 6A 08 8B D9 E8"},       // push 8: new InputContext_t
        {proxy::game::kSlotEnableInputContext, "55 8B EC 56 57 8B 7D 08 8B F1 85 FF"},
        {proxy::game::kSlotIsTopmostEnabledContext, "55 8B EC 56 8B 75 08 85 F6 74"},
    };
    for (const auto &e : expected)
      if (!input.inCode(vtable[e.slot]) ||
          !proxy::pe::bytesAt(input, reinterpret_cast<uintptr_t>(vtable[e.slot]) - input.base, e.bytes)) {
        g_cursorState = "input stack differs";
        return false;
      }
    g_inputStack = stack;
    g_cursorState = "ok";
    return true;
  }();
  return found;
}

void setCursorVisible(bool visible) {
  if (!inputStack())
    return;
  void **vtable = *static_cast<void ***>(g_inputStack);
  using PushFn = void *(PROXY_THISCALL *)(void *);
  using EnableFn = void(PROXY_THISCALL *)(void *, void *, bool);
  using TopmostFn = bool(PROXY_THISCALL *)(void *, void *);
  const auto enable = reinterpret_cast<EnableFn>(vtable[proxy::game::kSlotEnableInputContext]);
  if (visible) {
    if (g_context) {
      enable(g_inputStack, g_context, true);
      if (reinterpret_cast<TopmostFn>(vtable[proxy::game::kSlotIsTopmostEnabledContext])(g_inputStack, g_context))
        return;
      enable(g_inputStack, g_context, false); // another context above it
    }
    g_context = reinterpret_cast<PushFn>(vtable[proxy::game::kSlotPushInputContext])(g_inputStack);
    g_contexts += g_context != nullptr;
    return;
  }
  if (!g_context)
    return;
  RECT client;
  bool recentre = g_window != nullptr;
#ifdef PROXY_GAME_SFM
  // The editor's viewport has no mouse look: the cursor stays where it is.
  wchar_t parentClass[32] = {};
  GetClassNameW(GetParent(g_window), parentClass, 32);
  recentre = recentre && !lstrcmpW(parentClass, L"Valve001");
#endif
  if (recentre && GetClientRect(g_window, &client)) {
    POINT centre{(client.right - client.left) / 2, (client.bottom - client.top) / 2};
    if (ClientToScreen(g_window, &centre))
      SetCursorPos(centre.x, centre.y);
  }
  enable(g_inputStack, g_context, false);
}
#else
// ISurface::SetCursorAlwaysVisible(bool) (game.h: L4D2's VGUI_Surface031
// slot 49, Half-Life 2 RTX's VGUI_Surface030 slot 52).
void setCursorVisible(bool visible) {
  static void *surface = proxy::pe::createInterface("vguimatsurface.dll", proxy::game::kSurfaceInterface);
  if (!surface)
    return;
  void **vtable = *static_cast<void ***>(surface);
  reinterpret_cast<void(PROXY_THISCALL *)(void *, bool)>(vtable[proxy::game::kSlotSetCursorAlwaysVisible])(surface,
                                                                                                           visible);
}
#endif

// The UI opened or closed: the window's input and the cursor follow.
void follow(bool active) {
  g_active = active;
  ++g_toggles;
  inject(Focus, 0, active);
  setCursorVisible(active);
}

// A state asked of the runtime (the toggle message, open()): -1 none. The
// answer to GetUIState is a frame or two behind, and is not followed until it
// agrees (or a second has passed: the runtime kept its own).
int g_requested = -1;
DWORD g_requestedAt = 0;

void setActive(bool active) {
  g_api->SetUIState(active ? REMIXAPI_UI_STATE_ADVANCED : REMIXAPI_UI_STATE_NONE);
  g_requested = active;
  g_requestedAt = GetTickCount();
  follow(active);
}

// Follows the UI state the runtime left (its shortcut, its own close button).
void poll() {
  if (!g_api->GetUIState)
    return;
  const bool open = g_api->GetUIState() != REMIXAPI_UI_STATE_NONE;
  if (g_requested >= 0) {
    if (open != (g_requested != 0) && GetTickCount() - g_requestedAt < 1000)
      return;
    g_requested = -1;
  }
  if (open != g_active)
    follow(open);
}

// After a key or a click the host answers within a frame or two: asked again
// for a while, since no message need follow (kPollTimer on the game window).
constexpr UINT_PTR kPollTimer = 0x4f52554b;
constexpr UINT kPollInterval = 30, kPollTicks = 34; // a second
unsigned g_pollTicks = 0;

void pollSoon(HWND window) {
  if (!g_pollTicks)
    SetTimer(window, kPollTimer, kPollInterval, nullptr);
  g_pollTicks = kPollTicks;
}

// True: the message was taken for the UI.
bool forward(UINT message, WPARAM w, LPARAM l) {
  const int32_t x = short(LOWORD(l)), y = short(HIWORD(l));
  switch (message) {
  case WM_MOUSEMOVE: inject(Motion, 0, false, x, y); return true;
  case WM_LBUTTONDOWN: case WM_LBUTTONDBLCLK: inject(Button, 1, true, x, y); return true;
  case WM_LBUTTONUP: inject(Button, 1, false, x, y); return true;
  case WM_MBUTTONDOWN: case WM_MBUTTONDBLCLK: inject(Button, 2, true, x, y); return true;
  case WM_MBUTTONUP: inject(Button, 2, false, x, y); return true;
  case WM_RBUTTONDOWN: case WM_RBUTTONDBLCLK: inject(Button, 3, true, x, y); return true;
  case WM_RBUTTONUP: inject(Button, 3, false, x, y); return true;
  case WM_MOUSEWHEEL: inject(Wheel, 0, false, 0, 0, float(GET_WHEEL_DELTA_WPARAM(w)) / WHEEL_DELTA); return true;
  case WM_KEYDOWN: case WM_SYSKEYDOWN: inject(Key, uint32_t(w), true); return true;
  case WM_KEYUP: case WM_SYSKEYUP: inject(Key, uint32_t(w), false); return false; // the game still sees key-ups
  case WM_CHAR: inject(Text, uint32_t(w), true); return true;
  case WM_SETFOCUS: case WM_KILLFOCUS: inject(Focus, 0, message == WM_SETFOCUS); return false;
  case WM_INPUT: return true; // raw mouse would turn the camera
  default: return false;
  }
}

[[gnu::force_align_arg_pointer]] LRESULT CALLBACK windowProc(HWND window, UINT message, WPARAM w, LPARAM l) {
  if (message == kToggleMessage) {
    setActive(!g_active);
    return 0;
  }
  if (message == WM_TIMER && w == kPollTimer) {
    poll();
    if (!g_pollTicks || !--g_pollTicks)
      KillTimer(window, kPollTimer);
    return 0;
  }
  const bool keyDown = message == WM_KEYDOWN || message == WM_SYSKEYDOWN;
  const bool key = keyDown || message == WM_KEYUP || message == WM_SYSKEYUP;
  const bool click = message == WM_LBUTTONUP || message == WM_RBUTTONUP || message == WM_MBUTTONUP;
  if (key || click) {
    poll();
    pollSoon(window);
  }
  if (!g_active) {
    // The game keeps its keys; the runtime sees them for its shortcuts (a
    // held key's repeats are the game's alone). Without the focus the
    // modifiers the host holds are let go (Alt+Tab: Alt's key-up goes to the
    // next window).
    if (key && !(keyDown && (l & (1 << 30))))
      inject(Key, uint32_t(w), keyDown);
    else if (message == WM_KILLFOCUS || message == WM_SETFOCUS)
      inject(Focus, 0, message == WM_SETFOCUS);
  } else if (forward(message, w, l)) {
    return 0;
  }
  return CallWindowProcW(g_previous, window, message, w, l);
}

#ifdef PROXY_GAME_SFM
// Source Filmmaker: the runtime's window is the proxy's own (remix_output:
// sfmCreateView), a child of the viewport widget or of the engine's window
// that takes neither the keyboard nor the mouse. The input is read where the
// thread takes its messages off the queue instead, whichever window they are
// for: keys for the runtime's shortcuts; while the UI is open, the keys and
// the mouse over the runtime's window (in its client pixels), which the
// window they were for then does not get.
HHOOK g_messageHook = nullptr;
unsigned g_buttonsHeld = 0; // buttons the UI saw go down (bit: 1 left, 2 middle, 4 right)
bool g_modifierDown[3] = {};
const int kModifiers[3] = {VK_MENU, VK_CONTROL, VK_SHIFT};

// A modifier whose key-up went to another window (Alt+Tab) is let go.
void syncModifiers() {
  for (int i = 0; i < 3; ++i)
    if (g_modifierDown[i] && GetKeyState(kModifiers[i]) >= 0) {
      inject(Key, uint32_t(kModifiers[i]), false);
      g_modifierDown[i] = false;
    }
}

void noteModifier(WPARAM key, bool down) {
  for (int i = 0; i < 3; ++i)
    if (int(key) == kModifiers[i])
      g_modifierDown[i] = down;
}

// True: the message is the UI's, and its window does not get it.
bool hooked(const MSG &m) {
  const UINT message = m.message;
  const bool keyDown = message == WM_KEYDOWN || message == WM_SYSKEYDOWN;
  const bool key = keyDown || message == WM_KEYUP || message == WM_SYSKEYUP;
  const bool click = message == WM_LBUTTONUP || message == WM_RBUTTONUP || message == WM_MBUTTONUP;
  if (key || click) {
    poll();
    pollSoon(g_window);
  }
  if (key) {
    syncModifiers();
    noteModifier(m.wParam, keyDown);
  }
  if (!g_active) {
    g_buttonsHeld = 0;
    if (key && !(keyDown && (m.lParam & (1 << 30))))
      inject(Key, uint32_t(m.wParam), keyDown);
    return false;
  }
  switch (message) {
  case WM_KEYDOWN: case WM_SYSKEYDOWN: inject(Key, uint32_t(m.wParam), true); return true;
  case WM_KEYUP: case WM_SYSKEYUP: inject(Key, uint32_t(m.wParam), false); return false;
  case WM_CHAR: inject(Text, uint32_t(m.wParam), true); return true;
  case WM_INPUT: return true;
  default: break;
  }
  const bool mouse = (message >= WM_MOUSEFIRST && message <= WM_MOUSELAST) ||
                     (message >= WM_NCMOUSEMOVE && message <= WM_NCMBUTTONDBLCLK);
  if (!mouse)
    return false;
  POINT p = m.pt;
  RECT client;
  if (!IsWindowVisible(g_window) || !ScreenToClient(g_window, &p) || !GetClientRect(g_window, &client))
    return false;
  if (!PtInRect(&client, p) && !g_buttonsHeld)
    return false;
  unsigned button = 0;
  bool down = false;
  switch (message) {
  case WM_LBUTTONDOWN: case WM_LBUTTONDBLCLK: case WM_NCLBUTTONDOWN: case WM_NCLBUTTONDBLCLK: button = 1; down = true; break;
  case WM_LBUTTONUP: case WM_NCLBUTTONUP: button = 1; break;
  case WM_MBUTTONDOWN: case WM_MBUTTONDBLCLK: case WM_NCMBUTTONDOWN: case WM_NCMBUTTONDBLCLK: button = 2; down = true; break;
  case WM_MBUTTONUP: case WM_NCMBUTTONUP: button = 2; break;
  case WM_RBUTTONDOWN: case WM_RBUTTONDBLCLK: case WM_NCRBUTTONDOWN: case WM_NCRBUTTONDBLCLK: button = 3; down = true; break;
  case WM_RBUTTONUP: case WM_NCRBUTTONUP: button = 3; break;
  case WM_MOUSEWHEEL:
    inject(Wheel, 0, false, 0, 0, float(GET_WHEEL_DELTA_WPARAM(m.wParam)) / WHEEL_DELTA);
    return true;
  case WM_MOUSEMOVE: case WM_NCMOUSEMOVE: inject(Motion, 0, false, p.x, p.y); return true;
  default: return true;
  }
  const unsigned bit = 1u << (button - 1);
  if (!down && !(g_buttonsHeld & bit))
    return false; // went down outside the UI: its window gets the release
  g_buttonsHeld = down ? g_buttonsHeld | bit : g_buttonsHeld & ~bit;
  inject(Motion, 0, false, p.x, p.y);
  inject(Button, button, down, p.x, p.y);
  return true;
}

[[gnu::force_align_arg_pointer]] LRESULT CALLBACK messageHook(int code, WPARAM w, LPARAM l) {
  if (code == HC_ACTION && w == PM_REMOVE && g_api) {
    MSG *m = reinterpret_cast<MSG *>(l);
    if (m->hwnd != g_window && hooked(*m))
      m->message = WM_NULL;
  }
  return CallNextHookEx(g_messageHook, code, w, l);
}
#endif

} // namespace

void install(HWND window, remixapi_Interface *api, WNDPROC) {
#ifdef PROXY_X86_ENGINE
  proxy::x86::setGameWindow(window);
#endif
  if (g_previous || !window || !api || !api->SetUIState)
    return;
  g_window = window;
  g_api = api;
  g_previous =
      reinterpret_cast<WNDPROC>(SetWindowLongPtrW(window, GWLP_WNDPROC, reinterpret_cast<LONG_PTR>(&windowProc)));
  std::snprintf(g_status, sizeof(g_status), "window %p subclassed %d (window thread %lu, startup thread %lu)",
                static_cast<void *>(window), g_previous != nullptr, GetWindowThreadProcessId(window, nullptr),
                GetCurrentThreadId());
#ifdef PROXY_GAME_SFM
  wchar_t name[48] = {};
  GetClassNameW(window, name, 48);
  if (!lstrcmpW(name, L"shaderapi_proxy_sfm_view")) {
    g_messageHook = SetWindowsHookExW(WH_GETMESSAGE, messageHook, nullptr, GetWindowThreadProcessId(window, nullptr));
    std::snprintf(g_status + std::strlen(g_status), sizeof(g_status) - std::strlen(g_status), ", message hook %d",
                  g_messageHook != nullptr);
  }
#endif
}

void uninstall() {
  if (!g_previous)
    return;
  if (GetWindowLongPtrW(g_window, GWLP_WNDPROC) == reinterpret_cast<LONG_PTR>(&windowProc))
    SetWindowLongPtrW(g_window, GWLP_WNDPROC, reinterpret_cast<LONG_PTR>(g_previous));
#ifdef PROXY_GAME_SFM
  if (g_messageHook)
    UnhookWindowsHookEx(g_messageHook);
  g_messageHook = nullptr;
#endif
  if (g_pollTicks)
    KillTimer(g_window, kPollTimer);
  g_pollTicks = 0;
  if (g_active)
    setCursorVisible(false);
  g_active = false;
  std::snprintf(g_status, sizeof(g_status), "uninstalled");
}

bool active() { return g_active; }

void open() {
  if (g_api && !g_active)
    setActive(true);
}

void dumpStatistics(FILE *out) {
  std::fprintf(out, "   Remix UI (the runtime's shortcut, bridge host): %s; open %d, toggles %u, events forwarded %llu, input %s\n",
               g_status, int(g_active.load()), g_toggles.load(),
               static_cast<unsigned long long>(g_forwarded.load()), g_injectState);
#ifdef PROXY_INPUT_STACK
  std::fprintf(out, "   cursor: input stack %s, contexts pushed %u\n", g_cursorState, g_contexts);
#endif
}

} // namespace proxy::remix_ui
