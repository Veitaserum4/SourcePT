// Garry's Mod (x64): the engine code the proxy uses, found in the running
// build (gmod_build.h).
#include "gmod_build.h"

#include <cstdio>
#include <cstring>
#include <mutex>
#include <string>

namespace proxy::gmod_build {
namespace {

using pe::Module;

uintptr_t vtableOf(const Module &m, const char *typeName) {
  void **vtable = pe::rttiVtable(m, typeName);
  return vtable ? reinterpret_cast<uintptr_t>(vtable) - m.base : 0;
}

// The function in a vtable's slot, when it is this module's code.
uintptr_t slotFunction(const Module &m, uintptr_t vtable, unsigned slot) {
  const uintptr_t entry = vtable + slot * sizeof(void *);
  if (!vtable || !m.has(entry, sizeof(void *)))
    return 0;
  const void *function = *m.at<const void *>(entry);
  return m.inCode(function) ? reinterpret_cast<uintptr_t>(function) - m.base : 0;
}

// The one match in [begin, end); 0 when there is none or more than one.
uintptr_t only(const Module &m, uintptr_t begin, uintptr_t end, const char *bytes) {
  const uintptr_t first = pe::findNext(m, begin, end, bytes);
  return first && !pe::findNext(m, first + 1, end, bytes) ? first : 0;
}
uintptr_t onlyInCode(const Module &m, const char *bytes) { return only(m, m.codeBegin, m.codeEnd, bytes); }
bool any(const Module &m, uintptr_t begin, uintptr_t end, const char *bytes) {
  return pe::findNext(m, begin, end, bytes) != 0;
}

int32_t int32At(const Module &m, uintptr_t rva) {
  int32_t value = 0;
  if (m.has(rva, sizeof(value)))
    std::memcpy(&value, m.at<uint8_t>(rva), sizeof(value));
  return value;
}
// What a rel32 field at `rva` addresses (a call's or jump's target, a
// rip-relative operand ending with the field).
uintptr_t relative(const Module &m, uintptr_t rva) { return rva + 4 + uintptr_t(intptr_t(int32At(m, rva))); }

// Whether a call (E8) of `target` is in [begin, end).
bool calls(const Module &m, uintptr_t begin, uintptr_t end, uintptr_t target) {
  for (uintptr_t at = pe::findNext(m, begin, end, "E8 ? ? ? ?"); at; at = pe::findNext(m, at + 1, end, "E8 ? ? ? ?"))
    if (relative(m, at + 1) == target)
      return true;
  return false;
}

void copy(uint8_t *to, const Module &m, uintptr_t rva, size_t n) { std::memcpy(to, m.at<uint8_t>(rva), n); }

constexpr uint8_t kNop5[] = {0x0F, 0x1F, 0x44, 0x00, 0x00}, kNop6[] = {0x66, 0x0F, 0x1F, 0x44, 0x00, 0x00};

// ---- engine.dll ----

// IVRenderView: 0 DrawBrushModel, 5 GetBlend, 7 GetColorModulation, 12
// BuildWorldLists, 51 DrawBrushModelEx. IVEngineClient: 33 CullBox, 44
// LightStyleValue, 51 GetLevelName, 58 DoesBoxTouchAreaFrustum, 69
// IsOccluded. IVEfx: 6 CL_GetActiveDLights. IShadowMgr: 0 CreateShadow, 1
// DestroyShadow, 3 ProjectShadow, 5 GetInfo, 7 AddShadowToBrushModel, 10
// AddShadowToModel, 15 SetFalloffBias, 16 UpdateFlashlightState, 19
// CreateShadowEx, 23 GMOD_StartFlashLight. A slot whose function does not
// start as below is another function: the interface changed.

const char *worldLists(Engine &e) {
  const Module &m = e.module;
  if (!e.renderViewVtable)
    return "CVRenderView not found (RTTI)";
  // mov rcx,[g_EngineRenderer]; movzx eax,byte [rsp+0x30] (bShadowDepth, the
  // 6th argument); mov [rsp+0x30],al; mov r10,[rcx]; jmp [r10+0x38]
  const uintptr_t function = slotFunction(m, e.renderViewVtable, 12);
  if (!function || !pe::bytesAt(m, function, "48 8B 0D ? ? ? ? 0F B6 44 24 30 88 44 24 30 4C 8B 11 49 FF 62 38"))
    return "IVRenderView slot 12 is not BuildWorldLists";
  e.buildWorldLists = function;
  return nullptr;
}

// The first of DrawOpaqueBrushModel's plane tests: comiss xmm2,xmm6; jae
// facing; mov rax,[rdx-8]; mov byte [rbp+rcx+0x290],1
constexpr char kPlaneTest1[] = "0F 2F D6 73 0E 48 8B 42 F8 C6 84 0D 90 02 00 00 01";

const char *brushDraw(Engine &e) {
  const Module &m = e.module;
  if (!e.renderViewVtable)
    return "CVRenderView not found (RTTI)";
  const uintptr_t draw = slotFunction(m, e.renderViewVtable, 0), drawEx = slotFunction(m, e.renderViewVtable, 51),
                  blend = slotFunction(m, e.renderViewVtable, 5), color = slotFunction(m, e.renderViewVtable, 7);
  // R_DrawBrushModel(entity, model, origin, angles, depthMode, bDrawOpaque, bDrawTranslucent)
  const uintptr_t rDraw = onlyInCode(m, "48 89 6C 24 20 57 41 54 41 57 48 83 EC 40");
  if (!rDraw)
    return "R_DrawBrushModel not found";
  // DrawBrushModel: depthMode 0, both passes; call R_DrawBrushModel
  if (!draw || !any(m, draw, draw + 0x40, "C6 44 24 30 01 4C 8B 4C 24 70") || !calls(m, draw, draw + 0x40, rDraw))
    return "IVRenderView slot 0 is not DrawBrushModel";
  // DrawBrushModelEx: bDrawOpaque = mode != 1, bDrawTranslucent = mode != 2
  if (!drawEx || !any(m, drawEx, drawEx + 0x60, "83 7C 24 78 01") || !any(m, drawEx, drawEx + 0x60, "83 7C 24 78 02") ||
      !calls(m, drawEx, drawEx + 0x60, rDraw))
    return "IVRenderView slot 51 is not DrawBrushModelEx";
  // movss xmm0,[r_blend]; ret
  if (!blend || !pe::bytesAt(m, blend, "F3 0F 10 05 ? ? ? ? C3"))
    return "IVRenderView slot 5 is not GetBlend";
  // three floats out
  if (!color || !pe::bytesAt(m, color, "F3 0F 10 05 ? ? ? ? F3 0F 11 02"))
    return "IVRenderView slot 7 is not GetColorModulation";
  // DrawOpaqueBrushModel reads model->brush.firstmodelsurface at +0x68
  // (movsxd rax,[rbx+0x68]) before its plane tests.
  const uintptr_t plane = onlyInCode(m, kPlaneTest1);
  if (!plane || !any(m, plane - 0x300, plane, "48 63 43 68"))
    return "model_t's firstmodelsurface is not read at +0x68";
  e.drawBrushModel = draw;
  e.drawBrushModelEx = drawEx;
  e.getBlend = blend;
  e.getColorModulation = color;
  e.rDrawBrushModel = rDraw;
  return nullptr;
}

void engineClient(Engine &e) {
  const Module &m = e.module;
  const char *const none = "CEngineClient not found (RTTI)";
  if (!e.engineClientVtable) {
    e.cullBoxFailure = e.areaFrustumFailure = e.isOccludedFailure = e.lightStylesFailure = none;
    return;
  }
  // mov rax,r8; mov rcx,rdx; mov rdx,rax; lea r8,[g_Frustum]; jmp R_CullBox
  uintptr_t function = slotFunction(m, e.engineClientVtable, 33);
  if (function && pe::bytesAt(m, function, "49 8B C0 48 8B CA 48 8B D0 4C 8D 05 ? ? ? ? E9")) {
    e.cullBox = function;
    e.cullBoxFailure = nullptr;
  } else {
    e.cullBoxFailure = "IVEngineClient slot 33 is not CullBox";
  }
  // mov ecx,r9d (area); call GetAreaFrustum; ...; call R_CullBox; test al,al; sete al
  function = slotFunction(m, e.engineClientVtable, 58);
  if (function && pe::bytesAt(m, function,
                              "48 89 5C 24 08 57 48 83 EC 20 41 8B C9 49 8B D8 48 8B FA E8 ? ? ? ? 4C 8B C0 48 8B D3 48 "
                              "8B CF E8 ? ? ? ? 48 8B 5C 24 30 84 C0 0F 94 C0 48 83 C4 20 5F C3")) {
    e.doesBoxTouchAreaFrustum = function;
    e.areaFrustumFailure = nullptr;
  } else {
    e.areaFrustumFailure = "IVEngineClient slot 58 is not DoesBoxTouchAreaFrustum";
  }
  // call OcclusionSystem(); ...; jmp [r9+0x10] (IOcclusionSystem::IsOccluded)
  function = slotFunction(m, e.engineClientVtable, 69);
  if (function && pe::bytesAt(m, function,
                              "48 89 5C 24 08 57 48 83 EC 20 49 8B D8 48 8B FA E8 ? ? ? ? 4C 8B C3 48 8B D7 48 8B C8 4C "
                              "8B 08 48 8B 5C 24 30 48 83 C4 20 5F 49 FF 61 10")) {
    e.isOccluded = function;
    e.isOccludedFailure = nullptr;
  } else {
    e.isOccludedFailure = "IVEngineClient slot 69 is not IsOccluded";
  }
  // cmp edx,0x7f; ja; movsxd rax,edx; lea rcx,[d_lightstylevalue]; movd xmm0,[rcx+rax*4]; cvtdq2ps; mulss
  function = slotFunction(m, e.engineClientVtable, 44);
  if (function &&
      pe::bytesAt(m, function, "83 FA 7F 77 1B 48 63 C2 48 8D 0D ? ? ? ? 66 0F 6E 04 81 0F 5B C0 F3 0F 59 05")) {
    e.lightStyleValue = function;
    e.lightStylesFailure = nullptr;
  } else {
    e.lightStylesFailure = "IVEngineClient slot 44 is not LightStyleValue";
  }
  // cmp byte [...],0; je; lea rax,[...]; ret
  function = slotFunction(m, e.engineClientVtable, 51);
  if (function && pe::bytesAt(m, function, "80 3D ? ? ? ? 00 74 08 48 8D 05 ? ? ? ? C3"))
    e.getLevelName = function;
}

const char *worldFrustum(Engine &e) {
  const Module &m = e.module;
  // R_CullNode(frustum, node, &clipMask): rex push rbx; cmp byte
  // [g_bViewerInSolidSpace],0; ...; jne frustum; movsx r10,word [rdx+0x10]
  // (node->area); test r10w,r10w; jle frustum
  const uintptr_t cullNode =
      onlyInCode(m, "40 53 80 3D ? ? ? ? 00 4D 8B D8 48 8B DA 75 56 4C 0F BF 52 10 66 45 85 D2 7E 4B");
  if (!cullNode)
    return "R_CullNode not found";
  // lea rcx,[g_RenderAreaBits]; test [rax+rcx],r8b; jne +4; mov al,1; pop rbx; ret
  const uintptr_t areaTest = only(m, cullNode, cullNode + 0x80, "48 8D 0D ? ? ? ? 44 84 04 08 75 04 B0 01 5B C3");
  if (!areaTest)
    return "R_CullNode's area test not found";
  e.renderAreaBits = relative(m, areaTest + 3);
  // mov r8,rcx; mov rdx,r11; mov rcx,rbx; pop rbx; jmp the frustum test
  const uintptr_t tail = only(m, cullNode, cullNode + 0x100, "4C 8B C1 49 8B D3 48 8B CB 5B E9 ? ? ? ?");
  if (!tail)
    return "R_CullNode's tail call not found";
  const uintptr_t test = relative(m, tail + 11);
  // mov r9d,[rdx]; xorps xmm3,xmm3; mov eax,r9d; and eax,0x80000000
  if (!m.inCode(m.at<uint8_t>(test)) || !pe::bytesAt(m, test, "44 8B 0A 0F 57 DB 41 8B C1 25 00 00 00 80"))
    return "the frustum test R_CullNode ends in is other code";
  // RecursiveWorldNode, both variants: lea rcx,[g_Frustum]; call R_CullNode; test al,al; jne
  constexpr char kCaller[] = "48 8D 0D ? ? ? ? E8 ? ? ? ? 84 C0 0F 85";
  unsigned callers = 0;
  for (uintptr_t at = pe::findNext(m, 0, m.codeEnd, kCaller); at; at = pe::findNext(m, at + 1, m.codeEnd, kCaller))
    callers += relative(m, at + 8) == cullNode;
  if (callers < 2)
    return "RecursiveWorldNode's calls of R_CullNode not found";
  // mov r9d,[rdx] -> xor al,al; ret
  e.worldFrustum = {test, 3, {0x44, 0x8B, 0x0A}, {0x32, 0xC0, 0xC3}};
  return nullptr;
}

const char *areaFlow(Engine &e) {
  const Module &m = e.module;
  const uintptr_t flow = onlyInCode(
      m, "48 89 5C 24 10 48 89 6C 24 18 48 89 74 24 20 57 41 54 41 55 41 56 41 57 48 81 EC 90 03 00 00");
  if (!flow)
    return "R_FlowThroughArea not found";
  const uintptr_t end = flow + 0x400;
  // movzx eax,byte [r15+rcx+bits]; bts eax,r13d; mov [r15+rcx+bits],al:
  // g_RenderAreaBits (the area is visible), then g_AreaStack (it is on the
  // stack). The displacements are RVAs.
  constexpr char kMark[] = "41 0F B6 84 0F ? ? ? ? 44 0F AB E8 41 88 84 0F ? ? ? ?";
  const uintptr_t visible = pe::findNext(m, flow, end, kMark);
  const uintptr_t stacked = visible ? pe::findNext(m, visible + 1, end, kMark) : 0;
  if (!stacked || pe::findNext(m, stacked + 1, end, kMark) || int32At(m, visible + 5) != int32At(m, visible + 17) ||
      int32At(m, stacked + 5) != int32At(m, stacked + 17))
    return "R_FlowThroughArea does not mark the area visible, then on the stack";
  const uintptr_t renderBits = uint32_t(int32At(m, visible + 5)), areaStack = uint32_t(int32At(m, stacked + 5));
  if (renderBits == areaStack || !m.has(renderBits, 0x20) || !m.has(areaStack, 0x20) ||
      (e.renderAreaBits && e.renderAreaBits != renderBits))
    return "g_RenderAreaBits and g_AreaStack not told apart";
  // test [r10+rax+g_AreaStack],r9b; jne next
  const uintptr_t stackTest = only(m, flow, end, "45 84 8C 02 ? ? ? ? 0F 85");
  if (!stackTest || uint32_t(int32At(m, stackTest + 4)) != areaStack)
    return "the area-on-the-stack test not found";
  // test [r8+rax+cl.m_chAreaPortalBits],dl; je next
  if (!only(m, flow, end, "41 84 94 00 ? ? ? ? 0F 84"))
    return "the portal-open test not found";
  // comiss xmm2,xmm7 (-0.1); jb next
  const uintptr_t side = only(m, flow, end, "0F 2F D7 0F 82 ? ? ? ?");
  if (!side)
    return "the portal side test not found";
  // test [r10+rax+cl.m_chAreaBits],r9b; je next
  if (!only(m, flow, end, "45 84 8C 02 ? ? ? ? 0F 84"))
    return "the area-connected test not found";
  // comiss xmm2,xmm0 (tolerance); jbe full rectangle; mov r9,r15
  // (GetPortalScreenExtents follows). There: movaps xmm0,[full rectangle];
  // movups [rsp+0x30],xmm0
  const uintptr_t extents = only(m, flow, end, "0F 2F D0 76 ? 4D 8B CF");
  if (!extents)
    return "the portal extents branch not found";
  const uintptr_t full = extents + 5 + uintptr_t(intptr_t(*m.at<int8_t>(extents + 4)));
  constexpr float kFullRectangle[4] = {-1, 1, 1, -1};
  if (full >= end || !pe::bytesAt(m, full, "0F 28 05 ? ? ? ? 0F 11 44 24 30") ||
      !m.has(relative(m, full + 3), sizeof(kFullRectangle)) ||
      std::memcmp(m.at<uint8_t>(relative(m, full + 3)), kFullRectangle, sizeof(kFullRectangle)) != 0)
    return "the extents branch does not lead to the full rectangle";
  if (!calls(m, flow, end, flow))
    return "R_FlowThroughArea's recursion not found";
  // btr of the area's g_AreaStack bit on the way out
  constexpr char kLeave[] = "48 8D 0D ? ? ? ? 41 0F B6 84 0F ? ? ? ?";
  bool leaves = false;
  for (uintptr_t at = pe::findNext(m, flow, end, kLeave); at && !leaves; at = pe::findNext(m, at + 1, end, kLeave))
    leaves = uint32_t(int32At(m, at + 12)) == areaStack;
  if (!leaves)
    return "the area is not taken off the stack";
  // R_SetupAreaBits (after it): movups [g_RenderAreaBits],xmm0 (both
  // halves), and it calls the flow.
  constexpr char kClear[] = "0F 11 05 ? ? ? ? 0F 11 05 ? ? ? ?";
  uintptr_t clear = 0;
  for (uintptr_t at = pe::findNext(m, flow, flow + 0x1000, kClear); at && !clear;
       at = pe::findNext(m, at + 1, flow + 0x1000, kClear))
    if (relative(m, at + 3) == renderBits && relative(m, at + 10) == renderBits + 0x10)
      clear = at;
  if (!clear || !calls(m, clear, flow + 0x1000, flow))
    return "R_SetupAreaBits not found after R_FlowThroughArea";
  // R_BuildWorldLists: mov ecx,edi; call R_SetupAreaBits (the function the
  // clear is in)
  constexpr char kSetup[] = "8B CF E8 ? ? ? ?";
  bool built = false;
  for (uintptr_t at = pe::findNext(m, 0, m.codeEnd, kSetup); at && !built; at = pe::findNext(m, at + 1, m.codeEnd, kSetup)) {
    const uintptr_t target = relative(m, at + 3);
    built = target > flow && target <= clear && clear - target < 0x200;
  }
  if (!built)
    return "R_BuildWorldLists does not call R_SetupAreaBits";

  e.areaStack = areaStack;
  e.renderAreaBits = renderBits;
  // g_AreaStack -> g_RenderAreaBits in the test's displacement: "do not flow
  // into an area already marked visible"
  Patch &visited = e.areaFlow[0];
  visited.rva = stackTest + 4;
  visited.size = 4;
  const uint32_t stack32 = uint32_t(areaStack), bits32 = uint32_t(renderBits);
  std::memcpy(visited.original, &stack32, 4);
  std::memcpy(visited.patched, &bits32, 4);
  // jb next -> 6-byte nop
  Patch &sideTest = e.areaFlow[1];
  sideTest.rva = side + 3;
  sideTest.size = 6;
  copy(sideTest.original, m, side + 3, 6);
  std::memcpy(sideTest.patched, kNop6, 6);
  // jbe full rectangle -> jmp
  e.areaFlow[2] = {extents + 3, 1, {0x76}, {0xEB}};
  return nullptr;
}

const char *brushFaces(Engine &e) {
  const Module &m = e.module;
  // DrawOpaqueBrushModel's plane tests, unrolled: comiss xmm2,xmm6; jae
  // facing; then planes[i] = 1 (left out) or 0
  static const char *const kPlanes[5] = {
      kPlaneTest1,
      "0F 2F D6 73 0D 48 8B 02 C6 84 0D 91 02 00 00 01",
      "0F 2F D6 73 0E 48 8B 42 08 C6 84 0D 92 02 00 00 01",
      "0F 2F D6 73 04 B0 01 EB 02 33 C0 88 84 0D 93 02 00 00",
      "0F 2F D6 73 04 B0 01 EB 02 33 C0 41 88 00",
  };
  uintptr_t planes[5];
  for (int i = 0; i < 5; ++i) {
    planes[i] = i ? only(m, planes[0], planes[0] + 0x400, kPlanes[i]) : onlyInCode(m, kPlanes[0]);
    if (!planes[i] || (i && planes[i] <= planes[i - 1]))
      return "DrawOpaqueBrushModel's plane tests not found";
  }
  // movss xmm6,[BACKFACE_EPSILON]; ...; test r13d,r13d (shadow depth: no test); jne
  if (!any(m, planes[0] - 0x80, planes[0], "F3 0F 10 35 ? ? ? ?") || !any(m, planes[0] - 0x40, planes[0], "45 85 ED 75"))
    return "DrawOpaqueBrushModel's epsilon and shadow depth test not found";
  // The translucent walk: bt eax,9 (SURFDRAW_NOCULL); jb list; shr eax,6
  // (SURFDRAW_PLANEBACK); and eax,1; cmp eax,<the view's side>; jne next
  const uintptr_t side = onlyInCode(m, "0F BA E0 09 72 0F C1 E8 06 83 E0 01 41 3B ? 0F 85 ? ? ? ?");
  if (!side)
    return "the translucent walk's side test not found";
  // jae facing -> jmp facing
  for (int i = 0; i < 5; ++i)
    e.brushFaces[i] = {planes[i] + 3, 1, {0x73}, {0xEB}};
  // jne next -> 6-byte nop
  Patch &translucent = e.brushFaces[5];
  translucent.rva = side + 15;
  translucent.size = 6;
  copy(translucent.original, m, side + 15, 6);
  std::memcpy(translucent.patched, kNop6, 6);
  return nullptr;
}

const char *dlights(Engine &e) {
  const Module &m = e.module;
  if (!e.effectsVtable)
    return "CVEfx not found (RTTI)";
  // xor r8d,r8d; cmp [...],r8b; je; mov eax,[...]; test al,1
  const uintptr_t function = slotFunction(m, e.effectsVtable, 6);
  if (!function || !pe::bytesAt(m, function, "45 33 C0 44 38 05 ? ? ? ? 0F 84 ? ? ? ? 8B 05 ? ? ? ? A8 01"))
    return "IVEfx slot 6 is not CL_GetActiveDLights";
  e.getActiveDLights = function;
  return nullptr;
}

const char *projected(Engine &e) {
  const Module &m = e.module;
  if (!e.shadowMgrVtable)
    return "CShadowMgr not found (RTTI)";
  // ...; push r14; sub rsp,0x20; movzx r14d,dx (the handle)
  const uintptr_t destroy = slotFunction(m, e.shadowMgrVtable, 1);
  if (!destroy || !pe::bytesAt(m, destroy,
                               "48 89 5C 24 08 48 89 6C 24 10 48 89 74 24 18 48 89 7C 24 20 41 56 48 83 EC 20 44 0F B7 "
                               "F2"))
    return "IShadowMgr slot 1 is not DestroyShadow";
  // mov r10d,0xffff; mov r9,rcx; cmp dx,r10w; jne; lea rcx,[message]; jmp [Warning]; movzx eax,dx
  const uintptr_t update = slotFunction(m, e.shadowMgrVtable, 16);
  if (!update || !pe::bytesAt(m, update,
                              "41 BA FF FF 00 00 4C 8B C9 66 41 3B D2 75 0E 48 8D 0D ? ? ? ? 48 FF 25 ? ? ? ? 0F B7 C2"))
    return "IShadowMgr slot 16 is not UpdateFlashlightState";
  e.destroyShadow = destroy;
  e.updateFlashlightState = update;
  // movzx ebx,word [rcx+...] (the first flashlight); mov edi,0xffff; cmp bx,di; je
  const uintptr_t start = slotFunction(m, e.shadowMgrVtable, 23);
  if (start &&
      pe::bytesAt(m, start, "48 89 5C 24 08 57 48 83 EC 20 0F B7 99 ? ? ? ? BF FF FF 00 00 66 3B DF 74"))
    e.startFlashlight = start;
  return nullptr;
}

const char *shadows(Engine &e) {
  const Module &m = e.module;
  if (!e.shadowMgrVtable)
    return "CShadowMgr not found (RTTI)";
  const uintptr_t vtable = e.shadowMgrVtable;
  // GetInfo: movzx eax,dx; imul rax,rax,0x160; add rax,[rcx+0x10]; ret
  const uintptr_t getInfo = slotFunction(m, vtable, 5);
  if (!getInfo || !pe::bytesAt(m, getInfo, "0F B7 C2 48 69 C0 60 01 00 00 48 03 41 10 C3"))
    return "IShadowMgr slot 5 is not GetInfo (Shadow_t of 0x160 bytes)";
  // SetFalloffBias: ...; mov [rdx+rax+0x5c],r8b; ret
  const uintptr_t setBias = slotFunction(m, vtable, 15);
  if (!setBias || !pe::bytesAt(m, setBias, "0F B7 C2 48 69 D0 60 01 00 00 48 8B 41 10 44 88 44 02 5C C3"))
    return "IShadowMgr slot 15 is not SetFalloffBias";
  // ProjectShadow: mov rax,rsp; sub rsp,0xa8 (so the 7th argument,
  // nLeafCount, is [rsp+0xe0] inside and [rsp+0x38] on entry); imul
  // rdi,r14,0x160; add rdi,[rbp+0x10]; test byte [rdi+0x88],4; jne end; cmp
  // [rsp+0xe0],ebx (0); je end: no leaves, nothing projected
  const uintptr_t project = slotFunction(m, vtable, 3);
  if (!project || !pe::bytesAt(m, project, "48 8B C4 48 81 EC A8 00 00 00") ||
      !only(m, project, project + 0x200, "49 69 FE 60 01 00 00 48 03 7D 10 F6 87 88 00 00 00 04 0F 85") ||
      !only(m, project, project + 0x400, "39 9C 24 E0 00 00 00 0F 84"))
    return "IShadowMgr slot 3 is not ProjectShadow as read";
  // CreateShadowEx: mov eax,[rsp+0x80] (5th argument: creation flags); mov
  // [r14+0x88],ax; test al,2; je (not a flashlight)
  const uintptr_t createEx = slotFunction(m, vtable, 19);
  if (!createEx ||
      !pe::bytesAt(m, createEx, "48 89 5C 24 08 48 89 6C 24 10 48 89 74 24 18 57 41 54 41 55 41 56 41 57") ||
      !any(m, createEx, createEx + 0x280, "8B 84 24 80 00 00 00") ||
      !only(m, createEx, createEx + 0x280, "66 41 89 86 88 00 00 00") ||
      !any(m, createEx, createEx + 0x280, "A8 02 0F 84"))
    return "IShadowMgr slot 19 is not CreateShadowEx as read";
  // CreateShadow (slot 0): mov r10,[rcx]; jmp [r10+0x98] (slot 19)
  const uintptr_t create = slotFunction(m, vtable, 0);
  if (!create || !pe::bytesAt(m, create, "4C 8B 11 49 FF A2 98 00 00 00"))
    return "IShadowMgr slot 0 does not forward to CreateShadowEx";
  // AddShadowToBrushModel: movzx r14d,byte [r15+rbx+0x88]; shr r14b,1; and r14b,1
  const uintptr_t toBrush = slotFunction(m, vtable, 7);
  if (!toBrush || !pe::bytesAt(m, toBrush, "40 55 56 41 54 48 83 EC 70 48 8B 05 ? ? ? ? 48 8B E9") ||
      !only(m, toBrush, toBrush + 0x100, "45 0F B6 B4 1F 88 00 00 00 41 D0 EE 41 80 E6 01"))
    return "IShadowMgr slot 7 is not AddShadowToBrushModel as read";
  // AddShadowToModel(handle, model): mov eax,0xffff; movzx ebx,r8w; movzx edi,dx; mov rsi,rcx
  const uintptr_t toModel = slotFunction(m, vtable, 10);
  if (!toModel || !pe::bytesAt(m, toModel,
                               "48 89 5C 24 08 48 89 74 24 10 57 48 83 EC 20 B8 FF FF 00 00 41 0F B7 D8 0F B7 FA 48 8B "
                               "F1"))
    return "IShadowMgr slot 10 is not AddShadowToModel";
  e.getInfo = getInfo;
  e.setFalloffBias = setBias;
  e.projectShadow = project;
  e.createShadowEx = createEx;
  e.addShadowToBrushModel = toBrush;
  e.addShadowToModel = toModel;
  return nullptr;
}

// ---- client.dll ----

const char *renderables(Client &c) {
  const Module &m = c.module;
  c.leafSystemVtable = vtableOf(m, ".?AVCClientLeafSystem@@");
  if (!c.leafSystemVtable)
    return "CClientLeafSystem not found (RTTI)";
  // BuildRenderablesList(const SetupRenderInfo_t &): movsxd r14,[rax+4]
  // (m_pWorldListInfo->m_LeafCount); test byte [rsi+0x34],2 (translucent
  // objects); it calls CollateRenderablesInLeaf
  const uintptr_t build = slotFunction(m, c.leafSystemVtable, 15);
  if (!build || !pe::bytesAt(m, build, "48 8B C4 48 83 EC 58 48 89 70 20 48 8B F2 48 89") ||
      !any(m, build, build + 0x100, "4C 63 70 04") || !any(m, build, build + 0x100, "F6 46 34 02"))
    return "CClientLeafSystem slot 15 is not BuildRenderablesList as read";
  uintptr_t collate = 0;
  for (uintptr_t at = pe::findNext(m, build, build + 0x100, "E8 ? ? ? ?"); at && !collate;
       at = pe::findNext(m, at + 1, build + 0x100, "E8 ? ? ? ?")) {
    const uintptr_t target = relative(m, at + 1);
    if (m.inCode(m.at<uint8_t>(target)) && pe::bytesAt(m, target, "40 55 41 54 41 55 41 56 41 57 48 81 EC 90 00 00 00"))
      collate = target;
  }
  if (!collate)
    return "BuildRenderablesList does not call CollateRenderablesInLeaf";
  const uintptr_t end = collate + 0x500;
  // mov rax,[rcx]; call [rax+0x1d0] (slot 58); test al,al; je next
  if (!any(m, collate, end, "F6 45 34 02") || !only(m, collate, end, "48 8B 01 FF 90 D0 01 00 00 84 C0 0F 84"))
    return "CollateRenderablesInLeaf does not ask DoesBoxTouchAreaFrustum";
  // mov rcx,[engine]; lea r8,[rsp+0x30]; lea rdx,[rsp+0x40]; mov rax,[rcx];
  // call [rax+0x108] (slot 33); test al,al; jne next
  const uintptr_t cull = only(
      m, collate, end, "48 8B 0D ? ? ? ? 4C 8D 44 24 30 48 8D 54 24 40 48 8B 01 FF 90 08 01 00 00 84 C0 0F 85");
  if (!cull)
    return "CollateRenderablesInLeaf does not ask CullBox";
  // mov rax,[rcx]; call [rax+0x228] (slot 69); test al,al; jne next
  if (!only(m, collate, end, "48 8B 01 FF 90 28 02 00 00 84 C0 0F 85"))
    return "CollateRenderablesInLeaf does not ask IsOccluded";
  // movsxd rax,[rdx+0x380010] (the group's count: CClientRenderablesList)
  if (!any(m, collate, end, "48 63 82 10 00 38 00"))
    return "CClientRenderablesList's counts are not at 0x380010";
  const uintptr_t pointer = relative(m, cull + 3);
  if (!m.has(pointer, sizeof(void *)))
    return "the client's engine pointer not found";
  c.buildRenderablesList = build;
  c.enginePointer = pointer;
  return nullptr;
}

const char *mirrors(Client &c) {
  const Module &m = c.module;
  // CViewRender::ViewDrawScene, the refraction view of reflective glass: mov
  // [r12+0x143],al; mov rax,[rcx]; call [rax] (AddViewToScene); mov rax,[...]
  const uintptr_t site = onlyInCode(m, "41 88 84 24 43 01 00 00 48 8B 01 FF 10 48 8B 05 ? ? ? ?");
  if (!site)
    return "the refraction view's AddViewToScene call not found";
  // Before it: lea rax,[CRefractiveGlassView vtable]; mov [r12],rax (the
  // view the call draws)
  const uintptr_t vtable = vtableOf(m, ".?AVCRefractiveGlassView@@");
  constexpr char kConstruct[] = "48 8D 05 ? ? ? ? 49 89 04 24";
  bool refractive = false;
  for (uintptr_t at = pe::findNext(m, site - 0x200, site, kConstruct); at && !refractive;
       at = pe::findNext(m, at + 1, site, kConstruct))
    refractive = vtable && relative(m, at + 3) == vtable;
  if (!refractive)
    return "the view drawn there is not a CRefractiveGlassView";
  // and the reflection's AddViewToScene; new CRefractiveGlassView (0x148 bytes)
  const uintptr_t reflectionSite = pe::findNext(m, site - 0x280, site, "48 8B 01 FF 10 B9 48 01 00 00");
  if (!reflectionSite)
    return "the reflection view's AddViewToScene call not found";
  Patch &reflPatch = c.reflectionView;
  reflPatch.rva = reflectionSite;
  reflPatch.size = 5;
  copy(reflPatch.original, m, reflectionSite, 5);
  std::memcpy(reflPatch.patched, kNop5, 5);
  Patch &patch = c.refractionView;
  patch.rva = site + 8;
  patch.size = 5;
  copy(patch.original, m, site + 8, 5);
  std::memcpy(patch.patched, kNop5, 5);
  return nullptr;
}

// ---- materialsystem.dll, the shader API ----

const char *materialSystem(Materials &s, const void *bindFunction) {
  const Module &m = s.module, &api = s.shaderApi;
  // IShaderAPI::Bind: mov rsi,rcx; mov rdi,rdx; mov rcx,[rcx+0x2d10]
  // (m_pMaterial); ... InMaterialPage on both; then mov rax,[rsi]; mov
  // rcx,rsi; call [rax+0x398] (FlushBufferedPrimitives, slot 115); mov
  // [rsi+0x2d10],rdi
  const uintptr_t bind = api.inCode(bindFunction) ? reinterpret_cast<uintptr_t>(bindFunction) - api.base : 0;
  if (!bind ||
      !pe::bytesAt(api, bind,
                   "48 89 74 24 10 57 48 83 EC 20 48 8B F1 48 8B FA 48 8B 89 10 2D 00 00 48 85 C9 74 47 48 85 D2 74 42 "
                   "48 8B 01 FF 50 38") ||
      !only(api, bind, bind + 0x100, "48 8B 06 48 8B CE FF 90 98 03 00 00 48 89 BE 10 2D 00 00"))
    return "IShaderAPI::Bind is not as read (the slot holds other code)";
  const uintptr_t material = vtableOf(m, ".?AVCMaterial@@"), var = vtableOf(m, ".?AVCMaterialVar@@");
  if (!material)
    return "CMaterial not found (RTTI)";
  if (!var)
    return "CMaterialVar not found (RTTI)";
  // CMaterial: 0 GetName (add rcx,0x28; jmp CUtlSymbol::String), 40
  // ShaderParamCount, 41 GetShaderParams, 49 GetShaderName (PrecacheVars;
  // mov rcx,[rbx+0x20]; ... jmp [rax] / "shader not loaded")
  const uintptr_t getName = slotFunction(m, material, 0), shaderName = slotFunction(m, material, 49);
  if (!getName || !pe::bytesAt(m, getName, "48 83 C1 28 E9"))
    return "CMaterial slot 0 is not GetName";
  if (!pe::bytesAt(m, slotFunction(m, material, 40), "0F B6 41 32 C3") || !slotFunction(m, material, 40))
    return "CMaterial slot 40 is not ShaderParamCount";
  if (!pe::bytesAt(m, slotFunction(m, material, 41), "48 8B 41 38 C3") || !slotFunction(m, material, 41))
    return "CMaterial slot 41 is not GetShaderParams";
  if (!shaderName ||
      !pe::bytesAt(m, shaderName,
                   "40 53 48 83 EC 30 48 8B 01 45 33 C9 45 33 C0 C7 44 24 20 00 00 00 00 33 D2 48 8B D9 FF 90 00 02 00 "
                   "00 48 8B 4B 20 48 85 C9 74 0B 48 8B 01 48 83 C4 30 5B 48 FF 20"))
    return "CMaterial slot 49 is not GetShaderName";
  // CMaterialVar: 1 GetName (movzx ebx, word [rcx+0x26]: the name symbol;
  // 0xffff: none), 6 GetStringValue, 17 IsDefined, 26 GetIntValueInternal
  // (mov eax,[rbx+0x10]), 27 GetFloatValueInternal (movss xmm0,[rbx+0x14]),
  // 29 GetVecValueInternal (lea rax,[rbx+0x14])
  const uintptr_t varName = slotFunction(m, var, 1), varString = slotFunction(m, var, 6),
                  varDefined = slotFunction(m, var, 17), varInt = slotFunction(m, var, 26),
                  varFloat = slotFunction(m, var, 27), varVec = slotFunction(m, var, 29);
  if (!varName || !pe::bytesAt(m, varName, "40 53 48 83 EC 20 0F B7 59 26 B8 FF FF 00 00 66 3B D8"))
    return "CMaterialVar slot 1 is not GetName";
  if (!varDefined || !pe::bytesAt(m, varDefined, "0F B6 41 24 24 0F 3C 06 0F 95 C0 C3"))
    return "CMaterialVar slot 17 is not IsDefined";
  if (!varInt || !pe::bytesAt(m, varInt,
                              "40 53 48 83 EC 20 48 8B D9 48 8B 0D ? ? ? ? 48 8B 01 FF 90 70 04 00 00 48 85 C0 74 18 48 "
                              "8B 4B 29 48 85 C9 74 0F 48 8B 01 48 83 C4 20 5B 48 FF A0 D0 00 00 00 8B 43 10 48 83 C4 "
                              "20 5B C3"))
    return "CMaterialVar slot 26 is not GetIntValueInternal";
  if (!varFloat || !pe::bytesAt(m, varFloat,
                                "40 53 48 83 EC 20 48 8B D9 48 8B 0D ? ? ? ? 48 8B 01 FF 90 70 04 00 00 48 85 C0 74 18 "
                                "48 8B 4B 29 48 85 C9 74 0F 48 8B 01 48 83 C4 20 5B 48 FF A0 D8 00 00 00 F3 0F 10 43 14 "
                                "48 83 C4 20 5B C3"))
    return "CMaterialVar slot 27 is not GetFloatValueInternal";
  if (!varVec || !pe::bytesAt(m, varVec,
                              "40 53 48 83 EC 20 48 8B D9 48 8B 0D ? ? ? ? 48 8B 01 FF 90 70 04 00 00 48 85 C0 74 18 48 "
                              "8B 4B 29 48 85 C9 74 0F 48 8B 01 48 83 C4 20 5B 48 FF A0 E8 00 00 00 48 8D 43 14 48 83 "
                              "C4 20 5B C3"))
    return "CMaterialVar slot 29 is not GetVecValueInternal";
  if (!varString || !pe::bytesAt(m, varString, "41 56 48 83 EC 30 4C 8B F1"))
    return "CMaterialVar slot 6 is not GetStringValue";
  // Its texture case (type 3, an entry of its jump table, RVAs): mov
  // rcx,[r14+0x39] (the var's ITexture); cmp rcx,-1; jne +0x12; ...; mov
  // rax,[rcx]; call [rax] (ITexture::GetName)
  const uintptr_t texture = only(m, varString, varString + 0x300, "49 8B 4E 39 48 83 F9 FF 75 12");
  bool listed = false;
  for (uintptr_t at = (varString + 3) & ~uintptr_t(3); texture && !listed && at < varString + 0x400; at += 4)
    listed = uint32_t(int32At(m, at)) == texture;
  if (!listed || !any(m, texture, texture + 0x40, "48 8B 01 FF 10"))
    return "CMaterialVar::GetStringValue's texture case is not as read";

  s.bind = bind;
  s.materialVtable = material;
  s.varVtable = var;
  s.getName = getName;
  s.shaderName = shaderName;
  s.varName = varName;
  s.varString = varString;
  s.varInt = varInt;
  s.varFloat = varFloat;
  s.varVec = varVec;
  // CMaterialSubRect (optional): 0 GetName (add rcx,0x14; jmp
  // CUtlSymbol::String), 7 InMaterialPage (mov al,1), 10 GetMaterialPage
  // (mov rax,[rcx+8])
  if (const uintptr_t subRect = vtableOf(m, ".?AVCMaterialSubRect@@")) {
    const uintptr_t name = slotFunction(m, subRect, 0), inPage = slotFunction(m, subRect, 7),
                    page = slotFunction(m, subRect, 10);
    if (name && inPage && page && pe::bytesAt(m, name, "48 83 C1 14 E9") && pe::bytesAt(m, inPage, "B0 01 C3") &&
        pe::bytesAt(m, page, "48 8B 41 08 C3")) {
      s.subRectVtable = subRect;
      s.subRectName = name;
    }
  }
  return nullptr;
}

// ---- shaderapidx9_orig.dll: CTransitionTable ----

const char *transitionSearch(Transitions &t) {
  const Module &m = t.module;
  // mov ebp,[rsi+0x2a0] (the lists' count); test ebp,ebp; jle none; mov
  // r15,[rsi+0x2c0] (the operations); mov rdx,[rsi+0x290] (the lists); mov
  // r8d,r13d (the new list's offset); add r8,r15; mov [rsp+0x60],r8
  const uintptr_t search = onlyInCode(m, "8B AE A0 02 00 00 85 ED 0F 8E ? ? ? ? 4C 8B BE C0 02 00 00 48 8B 96 90 02 00 00 "
                                         "45 8B C5 4D 03 C7 4C 89 44 24 60");
  if (!search)
    return "CTransitionTable's search for a repeated list not found";
  // none: mov ecx,[r14]; and ecx,0xff000000; movzx edi,di (the new list's
  // length); mov eax,r13d; mov rdx,r14; and eax,0xffffff; or eax,ecx; lea
  // rcx,[rsi+0x290]
  const uintptr_t none = relative(m, search + 10);
  if (!pe::bytesAt(m, none, "41 8B 0E 81 E1 00 00 00 FF 0F B7 FF 41 8B C5 49 8B D6 25 FF FF FF 00 0B C1 48 8D 8E 90 02 00 00"))
    return "CTransitionTable does not keep a new list as read";
  // result: mov ecx,[r14]; and ecx,0xff000000; movzx edi,di; cmp
  // ebx,0xffffff; je none+0xc; and ebx,0xffffff; or ebx,ecx; mov [r14],ebx;
  // mov eax,[rsi+0x2d0] (the operations' count)
  const uintptr_t result = only(m, none, none + 0x100, "41 8B 0E 81 E1 00 00 00 FF 0F B7 FF 81 FB FF FF FF 00 74 ? "
                                                       "81 E3 FF FF FF 00 0B D9 41 89 1E 8B 86 D0 02 00 00");
  if (!result || result + 20 + uintptr_t(intptr_t(int8_t(*m.at<uint8_t>(result + 19)))) != none + 12)
    return "CTransitionTable does not reuse a repeated list as read";
  t.search = search;
  t.result = result;
  return nullptr;
}

std::mutex g_lock;
Transitions g_transitions;
bool g_transitionsFound = false;
Engine g_engine;
Client g_client;
Materials g_materials;
bool g_engineFound = false, g_clientFound = false, g_materialsFound = false;

} // namespace

const Engine &engine() {
  std::lock_guard<std::mutex> lock(g_lock);
  if (g_engineFound)
    return g_engine;
  Engine &e = g_engine;
  if (!e.module.open("engine.dll"))
    return e; // not loaded yet: asked again
  g_engineFound = true;
  e.failure = nullptr;
  e.renderViewVtable = vtableOf(e.module, ".?AVCVRenderView@@");
  e.engineClientVtable = vtableOf(e.module, ".?AVCEngineClient@@");
  e.effectsVtable = vtableOf(e.module, ".?AVCVEfx@@");
  e.shadowMgrVtable = vtableOf(e.module, ".?AVCShadowMgr@@");
  e.worldListsFailure = worldLists(e);
  e.brushDrawFailure = brushDraw(e);
  engineClient(e);
  e.worldFrustumFailure = worldFrustum(e);
  e.areaFlowFailure = areaFlow(e);
  e.brushFacesFailure = brushFaces(e);
  e.dlightsFailure = dlights(e);
  e.projectedFailure = projected(e);
  e.shadowsFailure = shadows(e);
  // To see what a build that changed looks like (the warning, the hooks
  // staying off): dynamic lights as not found.
  if (pe::envFlag("BUILD_WARNING_TEST", false))
    e.dlightsFailure = "off for a test (OPENREMIX_PROXY_BUILD_WARNING_TEST)";
  return e;
}

const Client *client() {
  std::lock_guard<std::mutex> lock(g_lock);
  if (g_clientFound)
    return &g_client;
  Client &c = g_client;
  if (!c.module.open("client.dll"))
    return nullptr;
  g_clientFound = true;
  c.failure = nullptr;
  c.renderablesFailure = renderables(c);
  c.mirrorsFailure = mirrors(c);
  return &c;
}

const Materials &materials(const void *bindFunction) {
  std::lock_guard<std::mutex> lock(g_lock);
  if (g_materialsFound)
    return g_materials;
  Materials &s = g_materials;
  if (!s.module.open("materialsystem.dll"))
    return s;
  HMODULE api = nullptr;
  if (!bindFunction ||
      !GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                          reinterpret_cast<LPCWSTR>(bindFunction), &api) ||
      !s.shaderApi.open(api)) {
    s.failure = "IShaderAPI::Bind is not in a module (the slot holds other code)";
    g_materialsFound = true;
    return s;
  }
  g_materialsFound = true;
  s.failure = materialSystem(s, bindFunction);
  return s;
}

const Transitions &transitions(HMODULE shaderApi) {
  std::lock_guard<std::mutex> lock(g_lock);
  if (!g_transitionsFound && g_transitions.module.open(shaderApi)) {
    g_transitionsFound = true;
    g_transitions.failure = transitionSearch(g_transitions);
  }
  return g_transitions;
}

namespace {
constexpr size_t kMostGroups = 20;
struct Group {
  const char *name;      // as the warning names it
  const char *failure;   // null: found
  const char *module;
  uintptr_t rva;         // something of it, for the report
};
// "not looked for" is not a failure of the build.
bool failed(const char *failure) { return failure && std::strcmp(failure, "not looked for") != 0; }

size_t groups(const Engine *e, const Client *c, const Materials *s, const Transitions *t, Group *out) {
  size_t n = 0;
  if (t)
    out[n++] = {"state transitions", t->failure, "shaderapi", t->search};
  if (e && !e->failure) {
    out[n++] = {"world lists", e->worldListsFailure, "engine", e->buildWorldLists};
    out[n++] = {"brush entities", e->brushDrawFailure, "engine", e->drawBrushModel};
    out[n++] = {"entity culling (CullBox)", e->cullBoxFailure, "engine", e->cullBox};
    out[n++] = {"entity culling (area portals)", e->areaFrustumFailure, "engine", e->doesBoxTouchAreaFrustum};
    out[n++] = {"entity culling (occlusion)", e->isOccludedFailure, "engine", e->isOccluded};
    out[n++] = {"world frustum culling", e->worldFrustumFailure, "engine", e->worldFrustum.rva};
    out[n++] = {"area portal culling", e->areaFlowFailure, "engine", e->areaFlow[0].rva};
    out[n++] = {"light styles", e->lightStylesFailure, "engine", e->lightStyleValue};
    out[n++] = {"dynamic lights", e->dlightsFailure, "engine", e->getActiveDLights};
    out[n++] = {"projected textures", e->projectedFailure, "engine", e->updateFlashlightState};
    out[n++] = {"entity shadows", e->shadowsFailure, "engine", e->projectShadow};
  }
  if (c && !c->failure) {
    out[n++] = {"entity lists", c->renderablesFailure, "client", c->buildRenderablesList};
    out[n++] = {"mirrors", c->mirrorsFailure, "client", c->refractionView.rva};
  }
  if (s && s->failure != nullptr && std::strcmp(s->failure, "materialsystem.dll not readable") == 0)
    return n;
  if (s)
    out[n++] = {"material reads", s->failure, "materialsystem", s->materialVtable};
  return n;
}
} // namespace

int report(const Engine &e, const Client *c, const Materials *s, const Transitions *t,
           void (*line)(const char *text)) {
  char text[512];
  int failures = 0;
  auto item = [&](const char *name, const char *module, uintptr_t rva) {
    std::snprintf(text, sizeof(text), "   %s %s+0x%llX", name, module, static_cast<unsigned long long>(rva));
    line(text);
  };
  Group list[kMostGroups];
  const size_t n = groups(&e, c, s, t, list);
  for (size_t i = 0; i < n; ++i) {
    std::snprintf(text, sizeof(text), "%s: %s", list[i].name, list[i].failure ? list[i].failure : "found");
    line(text);
    failures += failed(list[i].failure);
  }
  if (!e.failure) {
    std::snprintf(text, sizeof(text), "brush entity back faces (optional): %s",
                  e.brushFacesFailure ? e.brushFacesFailure : "found");
    line(text);
    item("CVRenderView vtable", "engine", e.renderViewVtable);
    item("BuildWorldLists", "engine", e.buildWorldLists);
    item("DrawBrushModel", "engine", e.drawBrushModel);
    item("DrawBrushModelEx", "engine", e.drawBrushModelEx);
    item("GetBlend", "engine", e.getBlend);
    item("GetColorModulation", "engine", e.getColorModulation);
    item("R_DrawBrushModel", "engine", e.rDrawBrushModel);
    item("CEngineClient vtable", "engine", e.engineClientVtable);
    item("CullBox", "engine", e.cullBox);
    item("DoesBoxTouchAreaFrustum", "engine", e.doesBoxTouchAreaFrustum);
    item("IsOccluded", "engine", e.isOccluded);
    item("LightStyleValue", "engine", e.lightStyleValue);
    item("GetLevelName", "engine", e.getLevelName);
    item("WorldFrustum patch", "engine", e.worldFrustum.rva);
    item("AreaFlowVisited patch", "engine", e.areaFlow[0].rva);
    item("AreaFlowSide patch", "engine", e.areaFlow[1].rva);
    item("AreaFlowExtents patch", "engine", e.areaFlow[2].rva);
    item("g_RenderAreaBits", "engine", e.renderAreaBits);
    item("g_AreaStack", "engine", e.areaStack);
    for (const Patch &patch : e.brushFaces)
      item("brush face patch", "engine", patch.rva);
    item("CVEfx vtable", "engine", e.effectsVtable);
    item("CL_GetActiveDLights", "engine", e.getActiveDLights);
    item("CShadowMgr vtable", "engine", e.shadowMgrVtable);
    item("DestroyShadow", "engine", e.destroyShadow);
    item("UpdateFlashlightState", "engine", e.updateFlashlightState);
    item("GMOD_StartFlashLight", "engine", e.startFlashlight);
    item("ProjectShadow", "engine", e.projectShadow);
    item("GetInfo", "engine", e.getInfo);
    item("AddShadowToBrushModel", "engine", e.addShadowToBrushModel);
    item("AddShadowToModel", "engine", e.addShadowToModel);
    item("SetFalloffBias", "engine", e.setFalloffBias);
    item("CreateShadowEx", "engine", e.createShadowEx);
  }
  if (c && !c->failure) {
    item("CClientLeafSystem vtable", "client", c->leafSystemVtable);
    item("BuildRenderablesList", "client", c->buildRenderablesList);
    item("engine pointer", "client", c->enginePointer);
    item("refraction view patch", "client", c->refractionView.rva);
  }
  if (s && !s->failure) {
    item("IShaderAPI::Bind", "shaderapi", s->bind);
    item("CMaterial vtable", "materialsystem", s->materialVtable);
    item("CMaterial::GetName", "materialsystem", s->getName);
    item("CMaterial::GetShaderName", "materialsystem", s->shaderName);
    item("CMaterialVar vtable", "materialsystem", s->varVtable);
    item("CMaterialVar::GetName", "materialsystem", s->varName);
    item("CMaterialVar::GetStringValue", "materialsystem", s->varString);
    item("CMaterialVar::GetIntValueInternal", "materialsystem", s->varInt);
    item("CMaterialVar::GetFloatValueInternal", "materialsystem", s->varFloat);
    item("CMaterialVar::GetVecValueInternal", "materialsystem", s->varVec);
    item("CMaterialSubRect vtable", "materialsystem", s->subRectVtable);
    item("CMaterialSubRect::GetName", "materialsystem", s->subRectName);
  }
  if (t && !t->failure) {
    item("CTransitionTable search", "shaderapi", t->search);
    item("CTransitionTable result", "shaderapi", t->result);
  }
  return failures;
}

const char *failedSummary() {
  static std::string summary; // rebuilt under the lock; read by one thread (the frame's)
  std::lock_guard<std::mutex> lock(g_lock);
  Group list[kMostGroups];
  const size_t n = groups(g_engineFound ? &g_engine : nullptr, g_clientFound ? &g_client : nullptr,
                          g_materialsFound ? &g_materials : nullptr, g_transitionsFound ? &g_transitions : nullptr, list);
  std::string text;
  for (size_t i = 0; i < n; ++i)
    if (failed(list[i].failure)) {
      if (!text.empty())
        text += ", ";
      text += list[i].name;
    }
  summary = text;
  return summary.c_str();
}

} // namespace proxy::gmod_build
