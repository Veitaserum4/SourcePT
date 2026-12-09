// IShaderAPIDX8 (ShaderApi030) slot names for Source Filmmaker (shaderapidx9.dll
// of Nov 2014, 278 slots). CShaderAPIDx8's IShaderAPIDX8 subobject is at +0x2d0
// of the complete object, vtable RVA 0xfcedc by its RTTI. The interface is
// named as SDK 2013's but ordered as L4D2's and Portal 2's (Portal 2's engine
// branch three years before the table in slots_shaderapi_portal2.h).
// Derived from Portal 2's table aligned to this binary by code: each slot's
// function (an adjustor or jump thunk followed) up to its first ret, absolute
// addresses and immediates masked, compared with Portal 2's (difflib ratio,
// callee-popped bytes and referenced strings), and a global alignment over
// both vtables. "= Portal 2 n": the same code as Portal 2's slot n (ratio >=
// 0.8), "~ Portal 2 n" similar (>= 0.5), "Portal 2 n by position" only where
// the alignment puts it. "code": read in the disassembly (every slot game.h
// uses and their neighbours). The names from 242 on are IShaderAPIDX8's own
// (no public header).
#pragma once
namespace proxy::slots {
inline const char *const kShaderApi[278] = {
    "CurrentTime", // 0 = Portal 2 0
    "GetLightmapDimensions", // 1 = Portal 2 1
    "GetSceneFogMode", // 2 code: returns the fog mode ([this+0x2e40])
    "GetSceneFogColor", // 3 code: copies 3 bytes ([this+0x2e3c])
    "SetVertexShaderConstant", // 4 ~ Portal 2 4
    "SetPixelShaderConstant", // 5 ~ Portal 2 5
    "SetDefaultState", // 6 ~ Portal 2 6
    "GetWorldSpaceCameraPosition", // 7 = Portal 2 7
    "GetWorldSpaceCameraDirection", // 8 = Portal 2 8
    "GetCurrentNumBones", // 9 code: returns what SetNumBoneWeights (95) stores ([this+0x170c])
    "GetCurrentFogType", // 10 = Portal 2 10
    "SetVertexShaderIndex", // 11 = Portal 2 11
    "SetPixelShaderIndex", // 12 = Portal 2 12
    "GetBackBufferDimensions", // 13 ~ Portal 2 13
    "GetCurrentRenderTargetDimensions", // 14 = Portal 2 15
    "GetCurrentViewport", // 15 = Portal 2 16
    "SetPixelShaderFogParams", // 16 ~ Portal 2 17
    "InFlashlightMode", // 17 = Portal 2 18
    "GetFlashlightState", // 18 = Portal 2 19
    "InEditorMode", // 19 = Portal 2 20
    "BindStandardTexture", // 20 Portal 2 21 by position (other code, pops 8; Portal 2's 12)
    "GetRenderTargetEx", // 21 = Portal 2 22
    "SetToneMappingScaleLinear", // 22 ~ Portal 2 23
    "GetToneMappingScaleLinear", // 23 = Portal 2 24
    "SetAmbientLightColor", // 24 new: reads mat_ambient_light_r/g/b_forced (the Portal 2 SDK header's 24, which Portal 2's binary lacks)
    "SetFloatRenderingParameter", // 25 = Portal 2 25
    "SetIntRenderingParameter", // 26 = Portal 2 26
    "SetVectorRenderingParameter", // 27 = Portal 2 27
    "GetFloatRenderingParameter", // 28 = Portal 2 28
    "GetIntRenderingParameter", // 29 = Portal 2 29
    "GetVectorRenderingParameter", // 30 ~ Portal 2 30
    "GetFlashlightStateEx", // 31 = Portal 2 31
    "-", // 32 not in Portal 2 (pops 4)
    "-", // 33 not in Portal 2 (pops 12)
    "-", // 34 not in Portal 2 (pops 4)
    "-", // 35 not in Portal 2 (pops 12)
    "GetDX9LightState", // 36 = Portal 2 32
    "GetPixelFogCombo", // 37 = Portal 2 33
    "BindStandardVertexTexture", // 38 = Portal 2 34
    "IsHWMorphingEnabled", // 39 = Portal 2 35
    "GetStandardTextureDimensions", // 40 ~ Portal 2 36
    "SetBooleanVertexShaderConstant", // 41 ~ Portal 2 37
    "SetIntegerVertexShaderConstant", // 42 ~ Portal 2 38
    "SetBooleanPixelShaderConstant", // 43 ~ Portal 2 39
    "SetIntegerPixelShaderConstant", // 44 ~ Portal 2 40
    "ShouldWriteDepthToDestAlpha", // 45 = Portal 2 41
    "GetMatrix", // 46 code: copies the top of the mode's matrix stack (64 bytes)
    "PushDeformation", // 47 = Portal 2 43
    "PopDeformation", // 48 = Portal 2 44
    "GetNumActiveDeformations", // 49 = Portal 2 45
    "GetPackedDeformationInformation", // 50 = Portal 2 46
    "MarkUnusedVertexFields", // 51 = Portal 2 47
    "ExecuteCommandBuffer", // 52 ~ Portal 2 48
    "GetCurrentColorCorrection", // 53 = Portal 2 49
    "GetTextureRenderingParameter", // 54 = Portal 2 50
    "SetScreenSizeForVPOS", // 55 ~ Portal 2 51
    "SetVSNearAndFarZ", // 56 = Portal 2 52
    "-", // 57 not in Portal 2 (pops 4)
    "GetFarZ", // 58 = Portal 2 53
    "SinglePassFlashlightModeEnabled", // 59 = Portal 2 54
    "SetDepthFeatheringPixelShaderConstant", // 60 ~ Portal 2 56
    "-", // 61 not in Portal 2 (pops 12; where Portal 2 has GetFlashlightShaderInfo, 57, pops 8)
    "GetFlashlightAmbientOcclusion", // 62 = Portal 2 58
    "-", // 63 not in Portal 2 (pops 0)
    "SetTextureFilterMode", // 64 ~ Portal 2 59
    "GetTessellationMode", // 65 = Portal 2 60
    "GetSubDHeight", // 66 Portal 2 62 by position
    "SetViewports", // 67 ~ Portal 2 64
    "GetViewports", // 68 = Portal 2 65
    "ClearBuffers", // 69 ~ Portal 2 66
    "ClearColor3ub", // 70 = Portal 2 67
    "ClearColor4ub", // 71 = Portal 2 68
    "BindVertexShader", // 72 = Portal 2 69
    "BindGeometryShader", // 73 = Portal 2 70
    "BindPixelShader", // 74 = Portal 2 71
    "SetRasterState", // 75 = Portal 2 72
    "SetMode", // 76 ~ Portal 2 73
    "ChangeVideoMode", // 77 = Portal 2 74
    "TakeSnapshot", // 78 ~ Portal 2 75
    "TexMinFilter", // 79 = Portal 2 76
    "TexMagFilter", // 80 = Portal 2 77
    "TexWrap", // 81 = Portal 2 78
    "CopyRenderTargetToTexture", // 82 = Portal 2 79
    "Bind", // 83 code: flushes (84) and stores m_pMaterial [this+0x2c20]
    "FlushBufferedPrimitives", // 84 code: Bind, SetNumBoneWeights and SetLights call it ([vtable+0x150]); not in Portal 2
    "GetDynamicMesh", // 85 = Portal 2 81
    "GetDynamicMeshEx", // 86 = Portal 2 82
    "IsTranslucent", // 87 ~ Portal 2 83
    "IsAlphaTested", // 88 = Portal 2 84
    "UsesVertexAndPixelShaders", // 89 = Portal 2 85
    "IsDepthWriteEnabled", // 90 = Portal 2 86
    "ComputeVertexFormat", // 91 ~ Portal 2 87
    "ComputeVertexUsage", // 92 ~ Portal 2 88
    "BeginPass", // 93 = Portal 2 89
    "RenderPass", // 94 ~ Portal 2 90
    "SetNumBoneWeights", // 95 code
    "SetLights", // 96 code: count clamped to 4, copies count * 0x58 bytes
    "SetLightingOrigin", // 97 Portal 2 93 by position
    "SetLightingState", // 98 = Portal 2 94
    "SetAmbientLightCube", // 99 = Portal 2 95
    "ShadeMode", // 100 Portal 2 96 by position
    "CullMode", // 101 = Portal 2 97
    "FlipCullMode", // 102 ~ Portal 2 98
    "ForceDepthFuncEquals", // 103 = Portal 2 99
    "OverrideDepthEnable", // 104 Portal 2 100 by position (pops 8; Portal 2's 12)
    "SetHeightClipZ", // 105 Portal 2 101 by position
    "SetHeightClipMode", // 106 Portal 2 102 by position
    "SetClipPlane", // 107 ~ Portal 2 103
    "EnableClipPlane", // 108 Portal 2 104 by position
    "GetNearestSupportedFormat", // 109 = Portal 2 105
    "GetNearestRenderTargetFormat", // 110 = Portal 2 106
    "DoRenderTargetsNeedSeparateDepthBuffer", // 111 = Portal 2 107
    "CreateTexture", // 112 = Portal 2 108
    "DeleteTexture", // 113 = Portal 2 109
    "CreateDepthTexture", // 114 ~ Portal 2 110
    "IsTexture", // 115 = Portal 2 111
    "IsTextureResident", // 116 = Portal 2 112
    "ModifyTexture", // 117 = Portal 2 113
    "TexImage2D", // 118 ~ Portal 2 114
    "TexSubImage2D", // 119 ~ Portal 2 115
    "TexLock", // 120 = Portal 2 116
    "TexUnlock", // 121 = Portal 2 117
    "UpdateTexture", // 122 ~ Portal 2 118
    "LockTex", // 123 = Portal 2 119
    "UnlockTex", // 124 = Portal 2 120
    "TexSetPriority", // 125 = Portal 2 121
    "BindTexture", // 126 Portal 2 122 by position (pops 8; Portal 2's 12)
    "SetRenderTarget", // 127 = Portal 2 123
    "ClearBuffersObeyStencil", // 128 = Portal 2 124
    "ReadPixels", // 129 ~ Portal 2 125
    "ReadPixels", // 130 = Portal 2 126
    "FlushHardware", // 131 Portal 2 127 by position
    "BeginFrame", // 132 ~ Portal 2 128
    "EndFrame", // 133 = Portal 2 129
    "SelectionMode", // 134 = Portal 2 130
    "SelectionBuffer", // 135 = Portal 2 131
    "ClearSelectionNames", // 136 = Portal 2 132
    "LoadSelectionName", // 137 = Portal 2 133
    "PushSelectionName", // 138 = Portal 2 134
    "PopSelectionName", // 139 = Portal 2 135
    "ForceHardwareSync", // 140 = Portal 2 136
    "ClearSnapshots", // 141 = Portal 2 137
    "FogStart", // 142 ~ Portal 2 138
    "FogEnd", // 143 ~ Portal 2 139
    "SetFogZ", // 144 ~ Portal 2 140
    "SceneFogColor3ub", // 145 Portal 2 141 by position
    "SceneFogMode", // 146 Portal 2 142 by position
    "CanDownloadTextures", // 147 ~ Portal 2 143
    "ResetRenderState", // 148 Portal 2 144 by position
    "GetCurrentDynamicVBSize", // 149 = Portal 2 145
    "DestroyVertexBuffers", // 150 = Portal 2 146
    "SetAnisotropicLevel", // 151 ~ Portal 2 147
    "-", // 152 Portal 2 149 by position
    "SyncToken", // 153 = Portal 2 150
    "SetStandardVertexShaderConstants", // 154 ~ Portal 2 151
    "CreateOcclusionQueryObject", // 155 ~ Portal 2 152
    "DestroyOcclusionQueryObject", // 156 = Portal 2 153
    "BeginOcclusionQueryDrawing", // 157 = Portal 2 154
    "EndOcclusionQueryDrawing", // 158 = Portal 2 155
    "OcclusionQuery_GetNumPixelsRendered", // 159 = Portal 2 156
    "SetFlashlightState", // 160 = Portal 2 157
    "ClearVertexAndPixelShaderRefCounts", // 161 = Portal 2 158
    "PurgeUnusedVertexAndPixelShaders", // 162 = Portal 2 159
    "DXSupportLevelChanged", // 163 = Portal 2 160
    "EnableUserClipTransformOverride", // 164 ~ Portal 2 161
    "UserClipTransform", // 165 Portal 2 162 by position
    "SetRenderTargetEx", // 166 Portal 2 163 by position
    "-", // 167 ~ Portal 2 164
    "HandleDeviceLost", // 168 ~ Portal 2 166
    "EnableLinearColorSpaceFrameBuffer", // 169 Portal 2 167 by position
    "SetFullScreenTextureHandle", // 170 = Portal 2 168
    "SetFastClipPlane", // 171 ~ Portal 2 169
    "EnableFastClip", // 172 Portal 2 170 by position
    "GetMaxToRender", // 173 = Portal 2 171
    "GetMaxVerticesToRender", // 174 = Portal 2 172
    "GetMaxIndicesToRender", // 175 = Portal 2 173
    "SetStencilState", // 176 Portal 2 174 by position (other code, pops 4; Portal 2's 20)
    "ClearStencilBufferRectangle", // 177 Portal 2 175 by position
    "DisableAllLocalLights", // 178 Portal 2 176 by position
    "CompareSnapshots", // 179 = Portal 2 177
    "GetFlexMesh", // 180 = Portal 2 178
    "SetFlashlightStateEx", // 181 ~ Portal 2 179
    "SupportsMSAAMode", // 182 = Portal 2 180
    "OwnGPUResources", // 183 = Portal 2 182
    "GetFogDistances", // 184 code: start, end, fog z
    "BeginPIXEvent", // 185 code: an empty stub (ret 8), folded with 187
    "EndPIXEvent", // 186 code: empty (ret)
    "SetPIXMarker", // 187 code: the empty stub of 185 (ret 8); CMatRenderContext::SetPIXMarker (its slot 138) jumps to [g_pShaderAPI vtable+0x2ec]
    "EnableAlphaToCoverage", // 188 = Portal 2 187
    "DisableAlphaToCoverage", // 189 = Portal 2 188
    "ComputeVertexDescription", // 190 = Portal 2 189
    "SetDisallowAccess", // 191 = Portal 2 191
    "EnableShaderShaderMutex", // 192 = Portal 2 192
    "ShaderLock", // 193 = Portal 2 193
    "ShaderUnlock", // 194 = Portal 2 194
    "SetShadowDepthBiasFactors", // 195 ~ Portal 2 195
    "BindVertexBuffer", // 196 = Portal 2 196
    "BindIndexBuffer", // 197 = Portal 2 197
    "Draw", // 198 = Portal 2 198
    "PerformFullScreenStencilOperation", // 199 ~ Portal 2 199
    "SetScissorRect", // 200 Portal 2 200 by position
    "SupportsCSAAMode", // 201 = Portal 2 201
    "InvalidateDelayedShaderConstants", // 202 = Portal 2 202
    "GammaToLinear_HardwareSpecific", // 203 = Portal 2 203
    "LinearToGamma_HardwareSpecific", // 204 = Portal 2 204
    "SetLinearToGammaConversionTextures", // 205 = Portal 2 205
    "BindVertexTexture", // 206 = Portal 2 206
    "EnableHWMorphing", // 207 Portal 2 207 by position
    "SetFlexWeights", // 208 = Portal 2 208
    "FogMaxDensity", // 209 ~ Portal 2 209
    "CreateTextures", // 210 ~ Portal 2 210
    "AcquireThreadOwnership", // 211 = Portal 2 211
    "ReleaseThreadOwnership", // 212 = Portal 2 212
    "EnableBuffer2FramesAhead", // 213 = Portal 2 213
    "FlipCulling", // 214 Portal 2 214 by position
    "SetTextureRenderingParameter", // 215 = Portal 2 215
    "-", // 216 not in Portal 2 (pops 4)
    "EnableSinglePassFlashlightMode", // 217 Portal 2 216 by position
    "MatrixMode", // 218 = Portal 2 217
    "PushMatrix", // 219 Portal 2 218 by position
    "PopMatrix", // 220 Portal 2 219 by position
    "LoadMatrix", // 221 ~ Portal 2 220
    "MultMatrix", // 222 Portal 2 221 by position
    "MultMatrixLocal", // 223 Portal 2 222 by position
    "LoadIdentity", // 224 ~ Portal 2 223
    "LoadCameraToWorld", // 225 Portal 2 224 by position
    "Ortho", // 226 Portal 2 225 by position
    "PerspectiveX", // 227 Portal 2 226 by position
    "PickMatrix", // 228 Portal 2 227 by position
    "Rotate", // 229 Portal 2 228 by position
    "Translate", // 230 ~ Portal 2 229
    "Scale", // 231 ~ Portal 2 230
    "ScaleXY", // 232 ~ Portal 2 231
    "PerspectiveOffCenterX", // 233 Portal 2 232 by position
    "LoadBoneMatrix", // 234 ~ Portal 2 233
    "SetStandardTextureHandle", // 235 = Portal 2 234
    "DrawInstances", // 236 = Portal 2 235
    "OverrideAlphaWriteEnable", // 237 = Portal 2 236
    "OverrideColorWriteEnable", // 238 = Portal 2 237
    "ClearBuffersObeyStencilEx", // 239 ~ Portal 2 238
    "OnPresent", // 240 Portal 2 239 by position
    "UpdateGameTime", // 241 = Portal 2 240
    "-", // 242 = Portal 2 243
    "-", // 243 = Portal 2 244
    "-", // 244 = Portal 2 245
    "-", // 245 = Portal 2 248
    "-", // 246 ~ Portal 2 249
    "-", // 247 Portal 2 250 by position
    "-", // 248 = Portal 2 251
    "-", // 249 = Portal 2 252
    "-", // 250 = Portal 2 253
    "GetD3DTexture", // 251 = Portal 2 254
    "-", // 252 = Portal 2 255
    "-", // 253 ~ Portal 2 256
    "-", // 254 = Portal 2 257
    "GetBufferedState", // 255 ~ Portal 2 258
    "GetCullMode", // 256 = Portal 2 259
    "ComputeFillRate", // 257 = Portal 2 260
    "IsInSelectionMode", // 258 = Portal 2 261
    "RegisterSelectionHit", // 259 = Portal 2 262
    "GetBoundMaterial", // 260 = Portal 2 263
    "-", // 261 ~ Portal 2 264
    "-", // 262 not in Portal 2 (pops 8)
    "-", // 263 Portal 2 265 by position
    "-", // 264 Portal 2 266 by position
    "-", // 265 = Portal 2 267
    "-", // 266 = Portal 2 268
    "-", // 267 = Portal 2 269
    "-", // 268 = Portal 2 270
    "-", // 269 Portal 2 271 by position
    "-", // 270 = Portal 2 272
    "-", // 271 = Portal 2 273
    "-", // 272 = Portal 2 275
    "-", // 273 = Portal 2 276
    "-", // 274 ~ Portal 2 277
    "-", // 275 Portal 2 278 by position
    "-", // 276 ~ Portal 2 279
    "-", // 277 not in Portal 2 (pops 4)
};
} // namespace proxy::slots
