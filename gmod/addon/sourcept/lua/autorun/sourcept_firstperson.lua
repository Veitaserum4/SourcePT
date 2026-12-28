AddCSLuaFile()

if SERVER then return end

local drawCount = 0
local bodyEnt = nil
local bodyModel = nil
local wepEnt = nil
local wepModel = nil

local function removeWep()
  if IsValid(wepEnt) then
    wepEnt:Remove()
  end
  wepEnt = nil
  wepModel = nil
end

local function removeAll()
  removeWep()
  if IsValid(bodyEnt) then
    bodyEnt:Remove()
  end
  bodyEnt = nil
  bodyModel = nil
end

local function ensureBody(ply)
  local mdl = ply:GetModel()
  if not mdl or mdl == "" then
    removeAll()
    return nil
  end

  if not IsValid(bodyEnt) or bodyModel ~= mdl then
    removeAll()
    bodyEnt = ClientsideModel(mdl, RENDERGROUP_OPAQUE)
    if not IsValid(bodyEnt) then return nil end
    bodyEnt:SetNoDraw(true)
    bodyEnt:SetIK(false)
    bodyEnt.GetPlayerColor = function()
      return IsValid(ply) and ply:GetPlayerColor() or Vector(1, 1, 1)
    end
    bodyModel = mdl
  end

  bodyEnt:SetPos(ply:GetPos())
  local ang = ply:GetRenderAngles()
  if not ang then
    ang = Angle(0, ply:EyeAngles().y, 0)
  end
  bodyEnt:SetAngles(ang)

  bodyEnt:SetSequence(ply:GetSequence())
  bodyEnt:SetCycle(ply:GetCycle())
  bodyEnt:SetPlaybackRate(ply:GetPlaybackRate())

  local numPose = ply:GetNumPoseParameters()
  for i = 0, numPose - 1 do
    local name = ply:GetPoseParameterName(i)
    if name then
      local val = ply:GetPoseParameter(name)
      local lo, hi = ply:GetPoseParameterRange(i)
      if lo and hi then
        val = math.Remap(val, 0, 1, lo, hi)
      end
      bodyEnt:SetPoseParameter(name, val)
    end
  end

  bodyEnt:SetSkin(ply:GetSkin())
  bodyEnt:SetColor(ply:GetColor())
  bodyEnt:SetModelScale(ply:GetModelScale(), 0)
  bodyEnt:SetMaterial(ply:GetMaterial())
  local mats = ply:GetMaterials()
  if mats then
    for i = 0, #mats - 1 do
      local sub = ply:GetSubMaterial(i)
      if sub then
        bodyEnt:SetSubMaterial(i, sub)
      end
    end
  end
  local numBG = ply:GetNumBodyGroups()
  for i = 0, numBG - 1 do
    bodyEnt:SetBodygroup(i, ply:GetBodygroup(i))
  end

  bodyEnt:InvalidateBoneCache()
  bodyEnt:SetupBones()
  return bodyEnt
end

local function ensureWeapon(ply, body)
  if ply:InVehicle() and not ply:GetAllowWeaponsInVehicle() then
    removeWep()
    return nil
  end
  local wep = ply:GetActiveWeapon()
  if not IsValid(wep) or wep:GetNoDraw() then
    removeWep()
    return nil
  end

  local wmdl = wep:GetWeaponWorldModel()
  if not wmdl or wmdl == "" then
    removeWep()
    return nil
  end

  if not IsValid(wepEnt) or wepModel ~= wmdl then
    removeWep()
    wepEnt = ClientsideModel(wmdl, RENDERGROUP_OPAQUE)
    if not IsValid(wepEnt) then return nil end
    wepEnt:SetNoDraw(true)
    wepEnt:SetParent(body)
    wepEnt:AddEffects(EF_BONEMERGE)
    wepModel = wmdl
  end

  if wepEnt:GetParent() ~= body then
    wepEnt:SetParent(body)
    wepEnt:AddEffects(EF_BONEMERGE)
  end

  wepEnt:SetSkin(wep:GetSkin())
  wepEnt:SetColor(wep:GetColor())
  wepEnt:SetMaterial(wep:GetMaterial())

  -- Fallback for worldmodels without bonemerge hand bones: snap to right-hand attachment.
  if wepEnt:LookupBone("ValveBiped.Bip01_R_Hand") == nil then
    local attId = body:LookupAttachment("anim_attachment_RH")
    if attId and attId > 0 then
      local att = body:GetAttachment(attId)
      if att then
        wepEnt:SetPos(att.Pos)
        wepEnt:SetAngles(att.Ang)
      end
    end
  end

  wepEnt:InvalidateBoneCache()
  wepEnt:SetupBones()
  return wepEnt
end

hook.Add("ShutDown", "sourcept_firstperson", removeAll)
hook.Add("PostCleanupMap", "sourcept_firstperson", removeAll)

hook.Add("PostDrawOpaqueRenderables", "sourcept_firstperson", function(bDrawingDepth, bDrawingSkybox, isDraw3DSkybox)
  if bDrawingDepth or bDrawingSkybox or isDraw3DSkybox then return end
  if render.GetRenderTarget() ~= nil then return end

  local st = sourcept
  if not st or not st.SetPrimaryHidden then return end

  local ply = LocalPlayer()
  if not IsValid(ply) or not ply:Alive() or ply:GetNoDraw() or ply:GetObserverMode() ~= OBS_MODE_NONE then
    return
  end
  if ply:ShouldDrawLocalPlayer() then return end

  local body = ensureBody(ply)
  if not IsValid(body) then return end
  local wep = ensureWeapon(ply, body)

  drawCount = drawCount + 1
  render.OverrideDepthEnable(true, false)
  st.SetPrimaryHidden(true)

  local ok, err = pcall(function()
    body:DrawModel(STUDIO_RENDER)
    if IsValid(wep) then
      wep:DrawModel(STUDIO_RENDER)
    end
  end)

  st.SetPrimaryHidden(false)
  render.OverrideDepthEnable(false)

  if not ok then
    ErrorNoHaltWithStack(err)
  end
end)