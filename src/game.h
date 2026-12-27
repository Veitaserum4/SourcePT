#pragma once
#include <windows.h>

#include <cstdint>
#include <cstring>
#include <string>

// The engine the proxy is built for, chosen when the build is configured
// (meson option `game`): PROXY_GAME_GMOD, Garry's Mod x64 (bin/win64),
// PROXY_GAME_SDK2013MP_X64, Source SDK 2013 Multiplayer x64 (bin/x64: Source SDK
// Base 2013 Multiplayer and its mods, Team Fortress 2), PROXY_GAME_L4D2, Left
// 4 Dead 2 (x86), PROXY_GAME_HL2RTX, Half-Life 2 RTX (x86, a Mapbase mod on
// NVIDIA's Portal RTX engine build), PROXY_GAME_SDK2013SP_X32, Source SDK 2013
// Singleplayer x86 (Source SDK Base 2013 Singleplayer's "upcoming" branch and
// its mods, Entropy : Zero 2), PROXY_GAME_SDK2013MP_X32, Source SDK 2013
// Multiplayer x86 (bin: Source SDK Base 2013 Multiplayer's 32-bit binaries
// and its mods), PROXY_GAME_PORTAL2, Portal 2 (x86, Valve's
// portal2 engine branch, L4D2's close relative), PROXY_GAME_FOF, Fistful of
// Frags (x86), or PROXY_GAME_SFM, Source Filmmaker (x86, sfm.exe: a 2014 build
// of the same engine branch as Portal 2), or PROXY_GAME_SOURCE_ENGINE, an
// engine built from source (x64), or PROXY_GAME_INFRA, INFRA (x86, Portal 2's
// engine branch). What differs between them is named
// here; the rest of the proxy reads these instead of literals.
#if defined(PROXY_GAME_GMOD) + defined(PROXY_GAME_SDK2013MP_X64) + defined(PROXY_GAME_L4D2) + defined(PROXY_GAME_HL2RTX) + \
        defined(PROXY_GAME_SDK2013SP_X32) + defined(PROXY_GAME_SDK2013MP_X32) + defined(PROXY_GAME_PORTAL2) +      \
        defined(PROXY_GAME_FOF) + defined(PROXY_GAME_SFM) + defined(PROXY_GAME_SOURCE_ENGINE) +                     \
        defined(PROXY_GAME_INFRA) !=                                                                                \
    1
#error "define one of PROXY_GAME_GMOD, PROXY_GAME_SDK2013MP_X64, PROXY_GAME_L4D2, PROXY_GAME_HL2RTX, PROXY_GAME_SDK2013SP_X32, PROXY_GAME_SDK2013MP_X32, PROXY_GAME_PORTAL2, PROXY_GAME_FOF, PROXY_GAME_SFM, PROXY_GAME_SOURCE_ENGINE, PROXY_GAME_INFRA (meson option game)"
#endif
#if defined(PROXY_GAME_GMOD) && !defined(_WIN64)
#error "the Garry's Mod proxy is a 64-bit DLL"
#endif
#if defined(PROXY_GAME_SDK2013MP_X64) && !defined(_WIN64)
#error "the Source SDK 2013 Multiplayer proxy is a 64-bit DLL (hl2_win64.exe, tf_win64.exe)"
#endif
#if defined(PROXY_GAME_SOURCE_ENGINE) && !defined(_WIN64)
#error "the source-built engine's proxy is a 64-bit DLL (hl2_launcher.exe)"
#endif
#if defined(PROXY_GAME_L4D2) && defined(_WIN64)
#error "the Left 4 Dead 2 proxy is a 32-bit DLL"
#endif
#if defined(PROXY_GAME_HL2RTX) && defined(_WIN64)
#error "the Half-Life 2 RTX proxy is a 32-bit DLL"
#endif
#if defined(PROXY_GAME_SDK2013SP_X32) && defined(_WIN64)
#error "the Source SDK 2013 Singleplayer proxy is a 32-bit DLL"
#endif
#if defined(PROXY_GAME_SDK2013MP_X32) && defined(_WIN64)
#error "the Source SDK 2013 Multiplayer x86 proxy is a 32-bit DLL"
#endif
#if defined(PROXY_GAME_PORTAL2) && defined(_WIN64)
#error "the Portal 2 proxy is a 32-bit DLL"
#endif
#if defined(PROXY_GAME_INFRA) && defined(_WIN64)
#error "the INFRA proxy is a 32-bit DLL"
#endif
#if defined(PROXY_GAME_FOF) && defined(_WIN64)
#error "the Fistful of Frags proxy is a 32-bit DLL"
#endif
#if defined(PROXY_GAME_SFM) && defined(_WIN64)
#error "the Source Filmmaker proxy is a 32-bit DLL"
#endif

// The Source SDK 2013 targets and the source-built engine, whose content is the mod's the engine was
// started with (source_fs.cpp reads its gameinfo.txt).
#if defined(PROXY_GAME_SDK2013MP_X64) || defined(PROXY_GAME_SDK2013MP_X32) || defined(PROXY_GAME_SDK2013SP_X32) || \
    defined(PROXY_GAME_SOURCE_ENGINE)
#define PROXY_GAME_SDK2013 1
#endif

// Portal 2's engine as it shipped: Portal 2 and INFRA. One set of calling
// conventions, fields, patterns and shaders; what only Portal 2 has (portals,
// gels, films) stays with PROXY_GAME_PORTAL2.
#if defined(PROXY_GAME_PORTAL2) || defined(PROXY_GAME_INFRA)
#define PROXY_PORTAL2_BRANCH 1
#endif

// The x86 engine side (x86_engine.h): Left 4 Dead 2's engine hooks, which
// Portal 2, INFRA and Source Filmmaker share with their own patterns.
#if defined(PROXY_GAME_L4D2) || defined(PROXY_PORTAL2_BRANCH) || defined(PROXY_GAME_SFM)
#define PROXY_X86_ENGINE 1
#endif

// Portal 2's engine branch (Portal 2, INFRA, Source Filmmaker): IAppSystem has eight
// slots, tier0 exports "CommandLine", and the cursor goes through the input
// stack (bridge_ui.cpp).
#if defined(PROXY_PORTAL2_BRANCH) || defined(PROXY_GAME_SFM)
#define PROXY_INPUT_STACK 1
#endif

// The engine's C++ methods (MSVC ABI), as the proxy hooks and calls them: a
// plain function whose first parameter is `this`. x86 passes `this` in ECX
// and the callee pops its arguments (__thiscall); x64 has one convention.
// Every typed hook on, and every call through, a C++ vtable uses it (the D3D9
// COM interfaces are STDMETHODCALLTYPE).
#ifdef _WIN64
#define PROXY_THISCALL
#else
#define PROXY_THISCALL __thiscall
#endif

namespace proxy::game {

#ifdef PROXY_GAME_GMOD

constexpr bool kGMod = true;
// The engine blends static props whose materials alpha test (remix_output).
constexpr bool kBlendedStaticProps = false;

// Interface versions the proxy wraps (CreateInterface names).
constexpr char kShaderApiInterface[] = "ShaderApi030";
constexpr char kHardwareConfigInterface[] = "MaterialSystemHardwareConfig012";
// IShaderDeviceMgr::Connect(factory) hands out VBAllocTracker001 to the
// shader API; vb_origins hooks it (GMod: Lua meshes are told apart by it).
constexpr bool kHookVBAllocTracker = true;
// The game draws its 3D scene through vertex shaders only: draws without one
// (none in the scene) are not converted from the fixed-function pipeline.
constexpr bool kFixedFunction = false;

// IShaderAPI (ShaderApi030) slots (tools/sdk_vtables64.py).
// void SetLight(int lightNum, const LightDesc_t &desc): SDK 2013 sets the
// model lights one at a time (copies 88 bytes into its light array).
constexpr unsigned kSlotSetLight = 127;
constexpr bool kSetLightsArray = false;
// void Bind(IMaterial *) (engine_materials).
constexpr unsigned kSlotBind = 114;
// void SetPIXMarker(unsigned long color, const char *name).
constexpr unsigned kSlotSetPIXMarker = 216;
// void ReadPixels(Rect_t *src, Rect_t *dst, unsigned char *data, ImageFormat
// format, int stride) (slots 223 and 224, the two ReadPixels SDK 2013 lists,
// are empty stubs in this build).
constexpr unsigned kSlotReadPixels = 158;
// void GetMatrix(MaterialMatrixMode_t, float *dst).
constexpr unsigned kSlotGetMatrix = 12;
// int GetCurrentNumBones() const.
constexpr unsigned kSlotGetCurrentNumBones = 34;
// void LoadBoneMatrix(int boneIndex, const float *m) (IShaderDynamicAPI; a
// matrix3x4_t): watched for a mounted model's bones (main.cpp).
constexpr unsigned kSlotLoadBoneMatrix = 59;
// IShaderDynamicAPI: MaterialFogMode_t GetSceneFogMode(), void
// GetSceneFogColor(unsigned char *rgb); IShaderAPI: void GetFogDistances(float
// *start, float *end, float *fogZ).
constexpr unsigned kSlotGetSceneFogMode = 4, kSlotGetSceneFogColor = 5, kSlotGetFogDistances = 213;
constexpr bool kSceneFogSlots = true;

// Vertex shader c3.x: cFlexScale, 1 while a flex mesh is bound to stream 2
// (the fallback when a shader's constant table does not name it).
constexpr unsigned kRegFlexScale = 3;
// Shader names as the materials report them (the stock ones).
constexpr char kShaderPrefix[] = "";

// The engine hooks (engine_hooks.cpp): markers reach the shader API through
// the thread's render context, IMaterialSystem::GetRenderContext (98, no
// AddRef), then IMatRenderContext::SetPIXMarker (140, jumps to IShaderAPI
// slot 216).
constexpr char kMaterialSystemInterface[] = "VMaterialSystem080";
constexpr unsigned kSlotGetRenderContext = 98, kSlotContextSetPIXMarker = 140;
constexpr bool kRenderContextAddRef = false;

// ISurface (vguimatsurface.dll) SetCursorAlwaysVisible(bool), remix_ui.cpp:
// VGUI_Surface030 slot 52 (stores the flag at +0x3c8, read by slot 53
// IsCursorVisible).
constexpr char kSurfaceInterface[] = "VGUI_Surface030";
constexpr unsigned kSlotSetCursorAlwaysVisible = 52;

// The runtime: OpenRemix in process, bin/win64/openremix/remix.dll (its
// dependencies, SDL3, OpenUSD, DLSS, resolved from that directory).
constexpr wchar_t kRuntimePath[] = L"\\openremix\\remix.dll"; // after the proxy's directory
constexpr char kRuntimeLabel[] = "openremix\\remix.dll";
constexpr wchar_t kRuntimeModule[] = L"remix.dll";
constexpr char kRuntimeName[] = "remix.dll";

#elif defined(PROXY_GAME_SDK2013MP_X64)

constexpr bool kGMod = false;
// The engine blends static props whose materials alpha test (remix_output).
constexpr bool kBlendedStaticProps = false;

// Source SDK 2013 Multiplayer x64, the 64-bit build of 2024 on (bin/x64):
// Team Fortress 2 (tf_win64.exe; Steam app 440), where the slots and code
// below were first read, and Source SDK Base 2013 Multiplayer (hl2_win64.exe;
// Steam app 243750), whose modules of Nov 2026 hold the same (each checked
// there: shaderapidx9, materialsystem, engine, vguimatsurface). The content
// is the mod's the engine was started with (source_fs.cpp). Its shader API has
// GMod's x64 interfaces (ShaderApi030, the same slot order through 253), and
// it loads d3d9.dll itself: d3d_hooks hooks its GetProcAddress.
constexpr char kShaderApiInterface[] = "ShaderApi030";
constexpr char kHardwareConfigInterface[] = "MaterialSystemHardwareConfig012";
// The tracker is wrapped but not hooked (as in L4D2: no Lua meshes).
constexpr bool kHookVBAllocTracker = false;
constexpr bool kFixedFunction = false;

// IShaderAPIDX8 (ShaderApi030, shaderapidx9.dll of Nov 2026): see
// slots_shaderapi_sdk2013mp.h. Each slot below read in its code against GMod's.
// void SetLight(int lightNum, const LightDesc_t &desc), one at a time
// (copies 0x58 bytes into its light array).
constexpr unsigned kSlotSetLight = 127;
constexpr bool kSetLightsArray = false;
// void Bind(IMaterial *) (engine_materials, which checks its code).
constexpr unsigned kSlotBind = 114;
// void SetPIXMarker(unsigned long color, const char *name) (a stub).
constexpr unsigned kSlotSetPIXMarker = 216;
// void GetMatrix(MaterialMatrixMode_t, float *dst) (copies its stack's top
// matrix); int GetCurrentNumBones() const.
constexpr unsigned kSlotGetMatrix = 12;
constexpr unsigned kSlotGetCurrentNumBones = 34;
// GetSceneFogMode 4, GetSceneFogColor 5, GetFogDistances 213, as in GMod.
constexpr unsigned kSlotGetSceneFogMode = 4, kSlotGetSceneFogColor = 5, kSlotGetFogDistances = 213;
constexpr bool kSceneFogSlots = true;

// TF2's vertex shaders (their constant tables: c3 cFlexScale, c8 cViewProj,
// c58 cModel), as GMod's.
constexpr unsigned kRegFlexScale = 3;
// A mod's game_shader_dx9 registers the SDK's shaders as "SDK_<name>": read
// as the stock ones (stockShaderName; a stock name, TF2's, is left as it is).
constexpr char kShaderPrefix[] = "sdk_";

// The engine hooks (engine_hooks.cpp), as GMod's but for TF2's material
// system: VMaterialSystem082 (080 hands out the same object), whose
// GetRenderContext is slot 98 (the thread-local context at +0x2478, else the
// hardware one at +0x2480, returned with a reference: AddRef, its slot 0;
// Release is slot 1) and IMatRenderContext::SetPIXMarker slot 142 (jmp
// [rax+0x6c0]: IShaderAPI slot 216; the queued context's 142 queues the
// string). (Slot 94 only looks like it: add rcx,0x3a0; jmp to a function that
// fills an array the caller passes.)
constexpr char kMaterialSystemInterface[] = "VMaterialSystem082";
constexpr unsigned kSlotGetRenderContext = 98, kSlotContextSetPIXMarker = 142;
constexpr bool kRenderContextAddRef = true;

// ISurface SetCursorAlwaysVisible(bool): VGUI_Surface030 slot 52 (stores the
// flag at +0x3a0).
constexpr char kSurfaceInterface[] = "VGUI_Surface030";
constexpr unsigned kSlotSetCursorAlwaysVisible = 52;

// The runtime: OpenRemix in process, as in GMod: bin/x64/openremix/remix.dll.
constexpr wchar_t kRuntimePath[] = L"\\openremix\\remix.dll";
constexpr char kRuntimeLabel[] = "openremix\\remix.dll";
constexpr wchar_t kRuntimeModule[] = L"remix.dll";
constexpr char kRuntimeName[] = "remix.dll";

#elif defined(PROXY_GAME_SOURCE_ENGINE)

constexpr bool kGMod = false;
constexpr bool kBlendedStaticProps = false;

// An engine built from source, x64 (hl2_launcher.exe, modules in bin): the
// 2018 Team Fortress 2 branch with Half-Life 2's content, whose source and
// debug symbols are at hand, for developing and checking what the other
// targets share. Its slots below are named in its .pdb files, and
// tools/source_engine_check.cpp compares them with a build; its fields are read
// from its code (source_engine_layout.h), as each rebuild is another binary.
// The content is the mod's the engine was started with (source_fs.cpp).
constexpr char kShaderApiInterface[] = "ShaderApi030";
constexpr char kHardwareConfigInterface[] = "MaterialSystemHardwareConfig012";
constexpr bool kHookVBAllocTracker = false;
constexpr bool kFixedFunction = false;

// CShaderAPIDx8 (ShaderApi030): Half-Life 2 RTX's order through 253, without
// the GetPixelFogCombo1 that Team Fortress 2 and Garry's Mod have at 99.
constexpr unsigned kSlotSetLight = 126;
constexpr bool kSetLightsArray = false;
constexpr unsigned kSlotBind = 113;
constexpr unsigned kSlotSetPIXMarker = 215;
constexpr unsigned kSlotGetMatrix = 12;
constexpr unsigned kSlotGetCurrentNumBones = 34;
constexpr unsigned kSlotGetSceneFogMode = 4, kSlotGetSceneFogColor = 5, kSlotGetFogDistances = 212;
constexpr bool kSceneFogSlots = true;

// stdshader_dx9's vertex shaders: SDK 2013's constant tables. A mod's own
// shaders are registered as "SDK_<name>".
constexpr unsigned kRegFlexScale = 3;
constexpr char kShaderPrefix[] = "sdk_";

// CMaterialSystem (VMaterialSystem081): GetRenderContext, returned with a
// reference; the context's SetPIXMarker.
constexpr char kMaterialSystemInterface[] = "VMaterialSystem081";
constexpr unsigned kSlotGetRenderContext = 100, kSlotContextSetPIXMarker = 142;
constexpr bool kRenderContextAddRef = true;

constexpr char kSurfaceInterface[] = "VGUI_Surface030";
constexpr unsigned kSlotSetCursorAlwaysVisible = 52;

// The runtime: OpenRemix in process: bin/openremix/remix.dll.
constexpr wchar_t kRuntimePath[] = L"\\openremix\\remix.dll";
constexpr char kRuntimeLabel[] = "openremix\\remix.dll";
constexpr wchar_t kRuntimeModule[] = L"remix.dll";
constexpr char kRuntimeName[] = "remix.dll";

#elif defined(PROXY_GAME_L4D2)

constexpr bool kGMod = false;
// The engine blends static props whose materials alpha test (remix_output).
constexpr bool kBlendedStaticProps = false;

constexpr char kShaderApiInterface[] = "ShaderApi029";
constexpr char kHardwareConfigInterface[] = "MaterialSystemHardwareConfig013";
// L4D2: the tracker is wrapped but not hooked (vb_origins' slots are not
// verified there, and nothing builds meshes the way GMod's Lua does).
constexpr bool kHookVBAllocTracker = false;
constexpr bool kFixedFunction = false;

// IShaderAPIDX8 (ShaderApi029, shaderapidx9.dll build 10097) slots: see
// slots_shaderapi_l4d2.h.
// void SetLights(int nCount, const LightDesc_t *pDesc): an array (stack 8).
constexpr unsigned kSlotSetLight = 88;
constexpr bool kSetLightsArray = true;
// void Bind(IMaterial *) (engine_materials, which checks its code).
constexpr unsigned kSlotBind = 76;
// void SetPIXMarker(unsigned long color, const char *name) (reached from
// IMatRenderContext slot 137).
constexpr unsigned kSlotSetPIXMarker = 181;
constexpr unsigned kSlotGetMatrix = 40;
constexpr unsigned kSlotGetCurrentNumBones = 9;
// L4D2: GetSceneFogMode 2, GetSceneFogColor 3, GetFogDistances 178 by the
// slot alignment alone (stack sizes, not verified in the binary): not read
// until they are, so no fog is sent.
constexpr unsigned kSlotGetSceneFogMode = 2, kSlotGetSceneFogColor = 3, kSlotGetFogDistances = 178;
constexpr bool kSceneFogSlots = false;

// L4D2's shaders keep cFlexScale at c13 (c3 is a light count there).
constexpr unsigned kRegFlexScale = 13;
constexpr char kShaderPrefix[] = "";

// ISurface (vguimatsurface.dll) SetCursorAlwaysVisible(bool): VGUI_Surface031
// slot 49 (stores the flag at +0x29C).
constexpr char kSurfaceInterface[] = "VGUI_Surface031";
constexpr unsigned kSlotSetCursorAlwaysVisible = 49;

// The runtime: the x86 -> x64 bridge client beside the proxy (bin), which runs
// OpenRemix in its 64-bit host process.
constexpr wchar_t kRuntimePath[] = L"\\remix_bridge.dll";
constexpr char kRuntimeLabel[] = "remix_bridge.dll";
constexpr wchar_t kRuntimeModule[] = L"remix_bridge.dll";
constexpr char kRuntimeName[] = "remix_bridge.dll";

#elif defined(PROXY_GAME_PORTAL2)

constexpr bool kGMod = false;
// The engine blends static props whose materials alpha test (remix_output).
constexpr bool kBlendedStaticProps = false;

// Portal 2 (Steam app 620, shaderapidx9.dll of Jun 2026): L4D2's engine
// branch, its interface versions.
constexpr char kShaderApiInterface[] = "ShaderApi029";
constexpr char kHardwareConfigInterface[] = "MaterialSystemHardwareConfig013";
// The tracker is wrapped but not hooked (as in L4D2).
constexpr bool kHookVBAllocTracker = false;
// Shader-based: vs20/vs30 shaders only (no vs11, SupportsDX8 0).
constexpr bool kFixedFunction = false;

// IShaderAPIDX8 (ShaderApi029, 280 slots): see slots_shaderapi_portal2.h.
// L4D2's order with slots inserted at 14, 41, 55, 61, 98, 148, 181, 190 (and
// two of L4D2's fog setters gone): each slot below checked in its code.
// void SetLights(int nCount, const LightDesc_t *pDesc): an array (count
// clamped to 4, copies count * 0x58 bytes; L4D2's 88).
constexpr unsigned kSlotSetLight = 92;
constexpr bool kSetLightsArray = true;
// void Bind(IMaterial *) (engine_materials, which checks its code;
// CMatRenderContext::Bind calls [vtable+0x140]).
constexpr unsigned kSlotBind = 80;
// void SetPIXMarker(unsigned long color, const char *name): an empty stub
// (ret 8, folded with BeginPIXEvent, 184); IMatRenderContext slot 137 jumps
// to [g_pShaderAPI vtable+0x2e8].
constexpr unsigned kSlotSetPIXMarker = 186;
// void GetMatrix(MaterialMatrixMode_t, float *dst) (copies its stack's top
// matrix); int GetCurrentNumBones() const (what SetNumBoneWeights, 91, stores).
constexpr unsigned kSlotGetMatrix = 42;
constexpr unsigned kSlotGetCurrentNumBones = 9;
// GetSceneFogMode 2 and GetSceneFogColor 3 return what SceneFogMode (142) and
// SceneFogColor3ub (141) store; GetFogDistances 183 what FogStart (138),
// FogEnd (139) and SetFogZ (140) store.
constexpr unsigned kSlotGetSceneFogMode = 2, kSlotGetSceneFogColor = 3, kSlotGetFogDistances = 183;
constexpr bool kSceneFogSlots = true;

// Portal 2's shaders keep L4D2's registers (their constant tables: cFlexScale
// c13, c4 cModelViewProj, c8 cViewProj, c21..c26 the ambient cube, c50/51 the
// iris projection, c58 cModel).
constexpr unsigned kRegFlexScale = 13;
constexpr char kShaderPrefix[] = "";

// The cursor (bridge_ui): Portal 2's ISurface has no SetCursorAlwaysVisible
// (VGUI_Surface031 slot 49, L4D2's, is an empty ret 8), and its own cursor
// state would not hold: the surface, like the client's mouse look, goes
// through the input stack (inputsystem.dll InputStackSystemVersion001,
// CInputStackSystem). The topmost enabled context's cursor (visible, icon)
// and mouse capture apply; the client turns the camera and recentres the
// cursor only while its context is the topmost (client.dll CInput, both mouse
// paths). Slots (IAppSystem has 8 here): 8 InputContextHandle_t
// PushInputContext() (a context on top, enabled, the arrow visible, no
// capture), 10 void EnableInputContext(context, bool), 15 bool
// IsTopmostEnabledContext(context).
constexpr char kInputStackInterface[] = "InputStackSystemVersion001";
constexpr unsigned kSlotPushInputContext = 8, kSlotEnableInputContext = 10, kSlotIsTopmostEnabledContext = 15;

// The runtime: the bridge, as in L4D2.
constexpr wchar_t kRuntimePath[] = L"\\remix_bridge.dll";
constexpr char kRuntimeLabel[] = "remix_bridge.dll";
constexpr wchar_t kRuntimeModule[] = L"remix_bridge.dll";
constexpr char kRuntimeName[] = "remix_bridge.dll";

#elif defined(PROXY_GAME_INFRA)

constexpr bool kGMod = false;
// The engine blends static props whose materials alpha test (remix_output).
constexpr bool kBlendedStaticProps = false;

// INFRA (Steam app 251110, infra.exe; its modules of 2017): Portal 2's engine
// branch, licensed and built by the developer. Portal 2's interface versions,
// shaders and code; a few interfaces have a slot or two less.
constexpr char kShaderApiInterface[] = "ShaderApi029";
constexpr char kHardwareConfigInterface[] = "MaterialSystemHardwareConfig013";
// The tracker is wrapped but not hooked (as in L4D2).
constexpr bool kHookVBAllocTracker = false;
constexpr bool kFixedFunction = false;

// IShaderAPIDX8 (ShaderApi029, 279 slots): see slots_shaderapi_infra.h.
// Portal 2's order without its CopyRenderTargetToTextureEx (165): the same
// slots up to there, one less after. Each slot below read in its code.
// SetLights (an array, count clamped to 4), Bind (m_pMaterial at +0x2c24).
constexpr unsigned kSlotSetLight = 92;
constexpr bool kSetLightsArray = true;
constexpr unsigned kSlotBind = 80;
// SetPIXMarker: an empty stub (ret 8); IMatRenderContext slot 136 jumps to
// [g_pShaderAPI vtable+0x2e4].
constexpr unsigned kSlotSetPIXMarker = 185;
constexpr unsigned kSlotGetMatrix = 42;
constexpr unsigned kSlotGetCurrentNumBones = 9;
constexpr unsigned kSlotGetSceneFogMode = 2, kSlotGetSceneFogColor = 3, kSlotGetFogDistances = 182;
constexpr bool kSceneFogSlots = true;

// Portal 2's shaders (stdshader_dx9 names the same ones, and a parallax
// lightmap shader and FXAA besides).
constexpr unsigned kRegFlexScale = 13;
constexpr char kShaderPrefix[] = "";

// The cursor (bridge_ui): the input stack, as in Portal 2 (the same slots,
// the same code).
constexpr char kInputStackInterface[] = "InputStackSystemVersion001";
constexpr unsigned kSlotPushInputContext = 8, kSlotEnableInputContext = 10, kSlotIsTopmostEnabledContext = 15;

// The runtime: the bridge, as in L4D2.
constexpr wchar_t kRuntimePath[] = L"\\remix_bridge.dll";
constexpr char kRuntimeLabel[] = "remix_bridge.dll";
constexpr wchar_t kRuntimeModule[] = L"remix_bridge.dll";
constexpr char kRuntimeName[] = "remix_bridge.dll";

#elif defined(PROXY_GAME_HL2RTX)

constexpr bool kGMod = false;
// The engine blends static props whose materials alpha test (remix_output).
constexpr bool kBlendedStaticProps = false;

// Half-Life 2 RTX (Steam app 2477290): Valve's Portal engine as NVIDIA built
// it for Portal RTX (materialsystem, shaderapidx9 from "portal-trex"), the
// SDK 2013 interfaces, with Mapbase's client, server and game shaders.
constexpr char kShaderApiInterface[] = "ShaderApi030";
constexpr char kHardwareConfigInterface[] = "MaterialSystemHardwareConfig012";
// The tracker is wrapped but not hooked (as in L4D2).
constexpr bool kHookVBAllocTracker = false;
// NVIDIA's build renders everything through D3D9's fixed-function pipeline
// (made for RTX Remix, which takes its transforms and texture stages), at any
// -dxlevel: the D3D hooks track SetTransform, SetFVF, the texture stage states
// and the lights, and draws with no vertex shader are converted from them
// (fixed_function.h).
constexpr bool kFixedFunction = true;

// IShaderAPIDX8 (ShaderApi030, shaderapidx9.dll of Nov 2026): see
// slots_shaderapi_hl2rtx.h. SDK 2013's IShaderAPI order, one slot less from
// 99 on (no GetPixelFogCombo1): each slot below checked in its code.
// void SetLight(int lightNum, const LightDesc_t &desc), one at a time
// (copies 0x58 bytes into its light array).
constexpr unsigned kSlotSetLight = 126;
constexpr bool kSetLightsArray = false;
// void Bind(IMaterial *) (engine_materials, which checks its code).
constexpr unsigned kSlotBind = 113;
// void SetPIXMarker(unsigned long color, const char *name) (a stub, ret 8).
constexpr unsigned kSlotSetPIXMarker = 215;
// void GetMatrix(MaterialMatrixMode_t, float *dst) (copies its stack's top
// matrix); int GetCurrentNumBones() const.
constexpr unsigned kSlotGetMatrix = 12;
constexpr unsigned kSlotGetCurrentNumBones = 34;
// GetSceneFogMode 4 (returns the mode), GetSceneFogColor 5 (copies 3 bytes),
// GetFogDistances 212 (start, end, fog z); GMod: 4, 5, 213.
constexpr unsigned kSlotGetSceneFogMode = 4, kSlotGetSceneFogColor = 5, kSlotGetFogDistances = 212;
constexpr bool kSceneFogSlots = true;

// stdshader_dx9's and Mapbase's vertex shaders: cFlexScale at c3, as in GMod
// (their constant tables: c4 cModelViewProj, c8 cViewProj, c21..c26 the
// ambient cube, c50/51 the iris projection, c58 cModel).
constexpr unsigned kRegFlexScale = 3;
// Mapbase's game_shader_dx9 registers the stock shaders again as
// "SDK_<name>" (SDK_VertexLitGeneric, ...): a material that binds one is
// read as the stock shader (engine_materials, bsp_world compare lowercase).
constexpr char kShaderPrefix[] = "sdk_";

// ISurface (vguimatsurface.dll) SetCursorAlwaysVisible(bool): VGUI_Surface030
// slot 52 (stores the flag at +0x298, which IsCursorVisible, 53, reads).
constexpr char kSurfaceInterface[] = "VGUI_Surface030";
constexpr unsigned kSlotSetCursorAlwaysVisible = 52;

// The runtime: the bridge, as in L4D2.
constexpr wchar_t kRuntimePath[] = L"\\remix_bridge.dll";
constexpr char kRuntimeLabel[] = "remix_bridge.dll";
constexpr wchar_t kRuntimeModule[] = L"remix_bridge.dll";
constexpr char kRuntimeName[] = "remix_bridge.dll";

#elif defined(PROXY_GAME_SDK2013SP_X32)

constexpr bool kGMod = false;
// The engine blends static props whose materials alpha test (remix_output).
constexpr bool kBlendedStaticProps = false;

// Source SDK 2013 Singleplayer x86 (bin): Entropy : Zero 2 (Steam app
// 1583720; with Mapbase's client, server and game shaders, game_shader_dx9),
// where the slots and code were first read, and Source SDK Base 2013
// Singleplayer (Steam app 243730, its "upcoming" branch), whose modules of
// Nov 2026 hold the same (each checked there: shaderapidx9, materialsystem,
// engine, vguimatsurface, vstdlib). The content is the mod's the engine was
// started with (source_fs.cpp).
constexpr char kShaderApiInterface[] = "ShaderApi030";
constexpr char kHardwareConfigInterface[] = "MaterialSystemHardwareConfig012";
constexpr bool kHookVBAllocTracker = false;
constexpr bool kFixedFunction = false;

// IShaderAPIDX8 (ShaderApi030): SDK 2013 slot order, identical to HL2RTX (slots_shaderapi_hl2rtx.h).
// void SetLight(int lightNum, const LightDesc_t &desc), one at a time.
constexpr unsigned kSlotSetLight = 126;
constexpr bool kSetLightsArray = false;
// void Bind(IMaterial *)
constexpr unsigned kSlotBind = 113;
// void SetPIXMarker(unsigned long color, const char *name) (ret 8 stub).
constexpr unsigned kSlotSetPIXMarker = 215;
constexpr unsigned kSlotGetMatrix = 12;
constexpr unsigned kSlotGetCurrentNumBones = 34;
constexpr unsigned kSlotGetSceneFogMode = 4, kSlotGetSceneFogColor = 5, kSlotGetFogDistances = 212;
constexpr bool kSceneFogSlots = true;

constexpr unsigned kRegFlexScale = 3;
// Mapbase's game_shader_dx9 registers stock shaders with "SDK_<name>"
constexpr char kShaderPrefix[] = "sdk_";

// ISurface (vguimatsurface.dll) SetCursorAlwaysVisible(bool): VGUI_Surface030 slot 52
constexpr char kSurfaceInterface[] = "VGUI_Surface030";
constexpr unsigned kSlotSetCursorAlwaysVisible = 52;

// The runtime: the x86 -> x64 bridge client beside the proxy (bin)
constexpr wchar_t kRuntimePath[] = L"\\remix_bridge.dll";
constexpr char kRuntimeLabel[] = "remix_bridge.dll";
constexpr wchar_t kRuntimeModule[] = L"remix_bridge.dll";
constexpr char kRuntimeName[] = "remix_bridge.dll";

#elif defined(PROXY_GAME_SDK2013MP_X32)

constexpr bool kGMod = false;
// The engine blends static props whose materials alpha test (remix_output).
constexpr bool kBlendedStaticProps = false;

// Source SDK 2013 Multiplayer x86 (bin, hl2.exe): Source SDK Base 2013
// Multiplayer's 32-bit binaries (Steam app 243750; shaderapidx9.dll,
// materialsystem.dll, engine.dll, vguimatsurface.dll and vstdlib.dll of Nov
// 2026), the build of 2024 on. The x64 build's interfaces and slot order
// (PROXY_GAME_SDK2013MP_X64 above), not Fistful of Frags' older ones. It
// loads d3d9.dll itself, as the x64 one: d3d_hooks hooks its GetProcAddress.
constexpr char kShaderApiInterface[] = "ShaderApi030";
constexpr char kHardwareConfigInterface[] = "MaterialSystemHardwareConfig012";
constexpr bool kHookVBAllocTracker = false;
constexpr bool kFixedFunction = false;

// IShaderAPIDX8 (ShaderApi030; CShaderAPIDx8's subobject at +0x220, 294
// slots: slots_shaderapi_sdk2013mp.h), each read in its code:
// void SetLight(int lightNum, const LightDesc_t &desc), one at a time (copies
// 0x58 bytes into its light array).
constexpr unsigned kSlotSetLight = 127;
constexpr bool kSetLightsArray = false;
// void Bind(IMaterial *) (engine_materials, which checks its code).
constexpr unsigned kSlotBind = 114;
// void SetPIXMarker(unsigned long color, const char *name) (ret 8, a stub;
// IMatRenderContext slot 142 jumps to it: jmp [eax+0x360]).
constexpr unsigned kSlotSetPIXMarker = 216;
// void GetMatrix(MaterialMatrixMode_t, float *dst) (copies its stack's top
// matrix); int GetCurrentNumBones() const.
constexpr unsigned kSlotGetMatrix = 12;
constexpr unsigned kSlotGetCurrentNumBones = 34;
// GetSceneFogMode 4 (returns the mode), GetSceneFogColor 5 (copies 3 bytes),
// GetFogDistances 213 (start, end, fog z), as the x64 build.
constexpr unsigned kSlotGetSceneFogMode = 4, kSlotGetSceneFogColor = 5, kSlotGetFogDistances = 213;
constexpr bool kSceneFogSlots = true;

// stdshader_dx9's vertex shaders: cFlexScale at c3, as the x64 build's.
constexpr unsigned kRegFlexScale = 3;
// A mod's game_shader_dx9 registers the SDK's shaders as "SDK_<name>": read
// as the stock ones (stockShaderName; a stock name is left as it is).
constexpr char kShaderPrefix[] = "sdk_";

// ISurface (vguimatsurface.dll) SetCursorAlwaysVisible(bool): VGUI_Surface030
// slot 52 (stores the flag at +0x274, which IsCursorVisible, 53, reads).
constexpr char kSurfaceInterface[] = "VGUI_Surface030";
constexpr unsigned kSlotSetCursorAlwaysVisible = 52;

// The runtime: the x86 -> x64 bridge client beside the proxy (bin).
constexpr wchar_t kRuntimePath[] = L"\\remix_bridge.dll";
constexpr char kRuntimeLabel[] = "remix_bridge.dll";
constexpr wchar_t kRuntimeModule[] = L"remix_bridge.dll";
constexpr char kRuntimeName[] = "remix_bridge.dll";

#elif defined(PROXY_GAME_FOF)

constexpr bool kGMod = false;
// The engine blends static props whose materials alpha test (remix_output).
constexpr bool kBlendedStaticProps = false;

// Fistful of Frags (Steam app 265630): Source SDK 2013 Multiplayer (x86) with
// stock stdshader_dx9 shaders.
constexpr char kShaderApiInterface[] = "ShaderApi030";
constexpr char kHardwareConfigInterface[] = "MaterialSystemHardwareConfig012";
constexpr bool kHookVBAllocTracker = false;
constexpr bool kFixedFunction = false;

// IShaderAPIDX8 (ShaderApi030): SDK 2013 slot order, identical to HL2RTX/EZ2.
constexpr unsigned kSlotSetLight = 126;
constexpr bool kSetLightsArray = false;
constexpr unsigned kSlotBind = 113;
constexpr unsigned kSlotSetPIXMarker = 215;
constexpr unsigned kSlotGetMatrix = 12;
constexpr unsigned kSlotGetCurrentNumBones = 34;
constexpr unsigned kSlotGetSceneFogMode = 4, kSlotGetSceneFogColor = 5, kSlotGetFogDistances = 212;
constexpr bool kSceneFogSlots = true;

constexpr unsigned kRegFlexScale = 3;
// Stock stdshader_dx9 shaders (no SDK_ prefix on world/model shaders).
constexpr char kShaderPrefix[] = "";

// ISurface (vguimatsurface.dll) SetCursorAlwaysVisible(bool): VGUI_Surface030 slot 52
constexpr char kSurfaceInterface[] = "VGUI_Surface030";
constexpr unsigned kSlotSetCursorAlwaysVisible = 52;

// The runtime: the x86 -> x64 bridge client beside the proxy (bin)
constexpr wchar_t kRuntimePath[] = L"\\remix_bridge.dll";
constexpr char kRuntimeLabel[] = "remix_bridge.dll";
constexpr wchar_t kRuntimeModule[] = L"remix_bridge.dll";
constexpr char kRuntimeName[] = "remix_bridge.dll";

#elif defined(PROXY_GAME_SFM)

constexpr bool kGMod = false;
// The engine blends static props whose materials alpha test (remix_output).
constexpr bool kBlendedStaticProps = true;

// Source Filmmaker (Steam app 1840; sfm.exe, game/bin: shaderapidx9.dll,
// materialsystem.dll, vguimatsurface.dll, inputsystem.dll and tier0.dll of Nov
// 2014). Portal 2's engine branch as it was then, under SDK 2013's interface
// name: ShaderApi030 with L4D2's slot order (278 slots; Portal 2 has 280),
// MaterialSystemHardwareConfig013, VGUI_Surface031, the input stack. Its
// shader API imports d3d9!Direct3DCreate9 (no Direct3DCreate9Ex in it).
constexpr char kShaderApiInterface[] = "ShaderApi030";
constexpr char kHardwareConfigInterface[] = "MaterialSystemHardwareConfig013";
// The tracker is wrapped but not hooked (as in L4D2).
constexpr bool kHookVBAllocTracker = false;
// Shader-based: vs20/vs30 shaders only (gameinfo.txt: SupportsDX8 0).
constexpr bool kFixedFunction = false;

// IShaderAPIDX8 (ShaderApi030; CShaderAPIDx8's subobject at +0x2d0, vtable RVA
// 0xfcedc): see slots_shaderapi_sfm.h. Portal 2's order, without some of its
// slots and with others of its own (SDK 2013's FlushBufferedPrimitives among
// them, 84): each slot below read in its code.
// void SetLights(int nCount, const LightDesc_t *pDesc): an array (count
// clamped to 4, copies count * 0x58 bytes; Portal 2's 92).
constexpr unsigned kSlotSetLight = 96;
constexpr bool kSetLightsArray = true;
// void Bind(IMaterial *) (engine_materials, which checks its code).
constexpr unsigned kSlotBind = 83;
// void SetPIXMarker(unsigned long color, const char *name): an empty stub
// (ret 8, folded with BeginPIXEvent, 185); IMatRenderContext slot 138 jumps to
// [g_pShaderAPI vtable+0x2ec].
constexpr unsigned kSlotSetPIXMarker = 187;
// void GetMatrix(MaterialMatrixMode_t, float *dst) (copies its stack's top
// matrix); int GetCurrentNumBones() const (what SetNumBoneWeights, 95, stores).
constexpr unsigned kSlotGetMatrix = 46;
constexpr unsigned kSlotGetCurrentNumBones = 9;
// GetSceneFogMode 2 (returns the mode), GetSceneFogColor 3 (copies 3 bytes),
// GetFogDistances 184 (start, end, fog z).
constexpr unsigned kSlotGetSceneFogMode = 2, kSlotGetSceneFogColor = 3, kSlotGetFogDistances = 184;
constexpr bool kSceneFogSlots = true;

// The fallback only: the vertex shaders' constant tables name cFlexScale, at
// c225 (vertexlit_and_unlit_generic_vs30: c8 cViewProj, c21..c26 the ambient
// cube, c27..c46 cLightInfo, c58..c216 cModel, 53 bones).
constexpr unsigned kRegFlexScale = 225;
constexpr char kShaderPrefix[] = "";

// The cursor (bridge_ui): as in Portal 2. ISurface has no
// SetCursorAlwaysVisible here either (VGUI_Surface031 slots 51 and 52 are
// empty, ret 4), and inputsystem.dll's CInputStackSystem is Portal 2's (the
// same three slots, the same code).
constexpr char kInputStackInterface[] = "InputStackSystemVersion001";
constexpr unsigned kSlotPushInputContext = 8, kSlotEnableInputContext = 10, kSlotIsTopmostEnabledContext = 15;

// The runtime: the bridge, as in L4D2.
constexpr wchar_t kRuntimePath[] = L"\\remix_bridge.dll";
constexpr char kRuntimeLabel[] = "remix_bridge.dll";
constexpr wchar_t kRuntimeModule[] = L"remix_bridge.dll";
constexpr char kRuntimeName[] = "remix_bridge.dll";

#endif

// IShaderDeviceMgr::SetMode and IShaderUtil::RestoreShaderObjects (main.cpp):
// 12 after IAppSystem's Connect .. Shutdown and the seven slots before them;
// Portal 2's IAppSystem has three more (GetDependencies, GetTier and Reconnect
// at 5..7): 15 there, and in Source Filmmaker (each checked in its code).
#ifdef PROXY_INPUT_STACK
constexpr unsigned kSlotDeviceMgrSetMode = 15, kSlotRestoreShaderObjects = 15;
#else
constexpr unsigned kSlotDeviceMgrSetMode = 12, kSlotRestoreShaderObjects = 12;
#endif

// tier0.dll's ICommandLine accessor (main.cpp appendSwitch): exported as
// "CommandLine_Tier0", in Portal 2 and Source Filmmaker as "CommandLine" (the
// same CCommandLine slots there).
#ifdef PROXY_INPUT_STACK
constexpr char kCommandLineExport[] = "CommandLine";
#else
constexpr char kCommandLineExport[] = "CommandLine_Tier0";
#endif
// ICommandLine::AppendParm and FindParm: the source-built engine's has HasParm
// before them.
#ifdef PROXY_GAME_SOURCE_ENGINE
constexpr unsigned kSlotAppendParm = 6, kSlotFindParm = 11;
#else
constexpr unsigned kSlotAppendParm = 5, kSlotFindParm = 10;
#endif

// Whether the engine may draw its flashlight passes (every lit surface again,
// additive, the projected texture's cookie as texture 0; decals too, as
// SRCALPHA/ONE) while engine_lights path traces the projected textures:
// remix_output then drops what looks like one. GMod: its world pass is not the
// iterator engine_lights suppresses. The Source SDK 2013 x86 engines and
// Fistful of Frags: their engine_lights (sdk2013_x32_engine.cpp,
// fof_engine.cpp) reads the projected textures and leaves the engine's passes
// alone, which without this lit every decal in the beam at full brightness.
// Portal 2: never, r_flashlightrender is forced 0 (x86_engine.cpp), so none of
// its additive draws is taken for one. INFRA and the source-built engine have it
// forced 0 too (source_engine.cpp), but still draw the decals in the beam that way.
// L4D2, Half-Life 2 RTX, Source SDK
// 2013 Multiplayer x64 have no projected textures (engine_lights::current()
// is null). Source Filmmaker: its lights are projected textures, read by
// engine_lights (no cvar is forced there: the engine draws its passes).
#if defined(PROXY_GAME_GMOD) || defined(PROXY_GAME_SDK2013SP_X32) || defined(PROXY_GAME_SDK2013MP_X32) || \
    defined(PROXY_GAME_FOF) || defined(PROXY_GAME_SFM) || defined(PROXY_GAME_SOURCE_ENGINE) || defined(PROXY_GAME_INFRA)
constexpr bool kEngineFlashlightPasses = true;
#else
constexpr bool kEngineFlashlightPasses = false;
#endif

// A shader name without kShaderPrefix (matched in any case), for comparisons
// with the stock names ("SDK_VertexLitGeneric": "VertexLitGeneric").
inline std::string stockShaderName(const char *name) {
  constexpr size_t n = sizeof(kShaderPrefix) - 1;
  if (!name)
    return {};
  if (n && std::strlen(name) > n && _strnicmp(name, kShaderPrefix, n) == 0)
    name += n;
  return name;
}

// The loaded runtime module, where the API's extensions (remixapi_*EXT) are
// looked up (nullptr before it is loaded).
inline HMODULE runtimeModule() { return GetModuleHandleW(kRuntimeModule); }

} // namespace proxy::game

// Whether replacement keys follow Half-Life 2 RTX's mod (captured with NVIDIA's
// runtime hashing textures by XXH64: remix_output's meshKeyTextureHash): its
// own build, HL2VR (Half-Life 2 content, whose DXVK stand-in loads with the
// mod's client), or any build with OPENREMIX_PROXY_HL2RTX_HASHES=1 (0: never).
inline bool hl2rtxHashes() {
#if defined(PROXY_GAME_HL2RTX)
  return true;
#else
  static const int forced = [] {
    char v[8] = {};
    return GetEnvironmentVariableA("OPENREMIX_PROXY_HL2RTX_HASHES", v, sizeof(v)) ? (v[0] != '0' ? 1 : 0) : -1;
  }();
  if (forced >= 0)
    return forced != 0;
  static bool hl2vr = false;
  static uint32_t lookups = 0;
  if (!hl2vr && (lookups++ & 1023) == 0) {
    const HMODULE stub = GetModuleHandleA("dxvk_d3d9.dll");
    hl2vr = stub && GetProcAddress(stub, "SourcePT_HL2VREyeTarget");
  }
  return hl2vr;
#endif
}
