-- SourcePT NUMOS sky integration:
--   1. Hides the map's env_sun sprite while OpenRemix's NUMOS sky is enabled,
--      and restores it when NUMOS sky is turned off.
--   2. Syncs Garry's Mod's Sun Editor (edit_sun) rotation to the NUMOS sky sun
--      while NUMOS sky is enabled, and hands sun control back to NUMOS time of
--      day when the editor is removed or NUMOS sky is disabled.

AddCSLuaFile()

local kNetMsg = "sourcept_numos_sky"

if SERVER then
  util.AddNetworkString(kNetMsg)

  local numosEnabled = false

  local function applySunSprite(hide)
    for _, sun in ipairs(ents.FindByClass("env_sun")) do
      if IsValid(sun) then
        if hide then
          if not sun._sourceptHidden then
            local wasOn = sun:GetInternalVariable("m_bOn")
            if wasOn ~= false and wasOn ~= 0 then
              sun._sourceptHidden = true
              sun._sourceptSize = sun:GetInternalVariable("size")
              sun._sourceptOverlaySize = sun:GetInternalVariable("overlaysize")
              sun:SetKeyValue("size", "0")
              sun:SetKeyValue("overlaysize", "0")
              sun:Fire("TurnOff")
            end
          end
        elseif sun._sourceptHidden then
          sun._sourceptHidden = nil
          if sun._sourceptSize ~= nil then
            sun:SetKeyValue("size", tostring(sun._sourceptSize))
            sun._sourceptSize = nil
          end
          if sun._sourceptOverlaySize ~= nil then
            sun:SetKeyValue("overlaysize", tostring(sun._sourceptOverlaySize))
            sun._sourceptOverlaySize = nil
          end
          sun:Fire("TurnOn")
        end
      end
    end
  end

  net.Receive(kNetMsg, function(_, ply)
    if not (game.SinglePlayer() or (IsValid(ply) and ply:IsListenServerHost())) then return end
    local enabled = net.ReadBool()
    numosEnabled = enabled
    applySunSprite(enabled)
  end)

  hook.Add("InitPostEntity", "sourcept_numos_sky", function()
    if numosEnabled then applySunSprite(true) end
  end)

  hook.Add("PostCleanupMap", "sourcept_numos_sky", function()
    if numosEnabled then applySunSprite(true) end
  end)

  hook.Add("OnEntityCreated", "sourcept_numos_sky", function(ent)
    if not numosEnabled or not IsValid(ent) or ent:GetClass() ~= "env_sun" then return end
    timer.Simple(0, function()
      if numosEnabled and IsValid(ent) then
        applySunSprite(true)
      end
    end)
  end)

  return
end

-- Client: poll NUMOS sky state and drive the NUMOS sun from edit_sun.

local clientReady = IsValid(LocalPlayer())
local lastSkyEnabled = nil
local lastSunDir = nil
local activeEditor = nil
local editorAngles = {}

hook.Add("InitPostEntity", "sourcept_numos_sky", function()
  clientReady = true
  lastSkyEnabled = nil
end)

local function sendSkyState(enabled)
  net.Start(kNetMsg)
  net.WriteBool(enabled)
  net.SendToServer()
end

local function clearSkySun()
  if lastSunDir == nil then return end
  if sourcept and sourcept.SetSkySun then
    sourcept.SetSkySun(nil)
  end
  lastSunDir = nil
end

hook.Add("Think", "sourcept_numos_sky", function()
  local st = sourcept
  if not st or not st.IsSkyEnabled then return end

  local enabled = st.IsSkyEnabled()
  if (clientReady or IsValid(LocalPlayer())) and enabled ~= lastSkyEnabled then
    if clientReady then
      if lastSkyEnabled ~= nil or enabled then
        sendSkyState(enabled)
      end
      lastSkyEnabled = enabled
    end
    if not enabled then
      clearSkySun()
    end
  end

  if not enabled then
    clearSkySun()
    return
  end

  local editors = ents.FindByClass("edit_sun")
  if #editors == 0 then
    activeEditor = nil
    editorAngles = {}
    clearSkySun()
    return
  end

  local seen = {}
  for _, ent in ipairs(editors) do
    if IsValid(ent) then
      seen[ent] = true
      local ang = ent:GetAngles()
      local prev = editorAngles[ent]
      if prev ~= nil and prev ~= ang then
        activeEditor = ent
      end
      editorAngles[ent] = ang
    end
  end
  for ent in pairs(editorAngles) do
    if not seen[ent] then editorAngles[ent] = nil end
  end
  if not IsValid(activeEditor) or not seen[activeEditor] then
    activeEditor = editors[#editors]
  end

  if not IsValid(activeEditor) then
    clearSkySun()
    return
  end

  local dir = activeEditor:GetAngles():Forward()
  if not lastSunDir or (dir - lastSunDir):LengthSqr() > 1e-8 then
    if st.SetSkySun and st.SetSkySun(dir) then
      lastSunDir = dir
    end
  end
end)