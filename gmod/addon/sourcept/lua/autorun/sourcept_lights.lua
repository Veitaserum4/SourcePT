-- SourcePT light tools: what the tools (weapons/gmod_tool/stools/
-- sourcept_light_*.lua) and the light entity (entities/sourcept_light.lua)
-- share. The lights are the wrapper's (the `sourcept` Lua table of
-- shaderapidx9.dll): without it the entities are there and light nothing.

sourcept_lights = sourcept_lights or {}
local L = sourcept_lights

AddCSLuaFile()

-- The numbers a light has: the tool's convar and the entity's network
-- variable (Get/Set .. var), and the slider's range.
L.Props = {
  brightness   = { var = "Brightness",   label = "Brightness",             min = 0, max = 5000, decimals = 0 },
  radius       = { var = "Radius",       label = "Radius",                 min = 0.5, max = 64 },
  width        = { var = "Width",        label = "Width",                  min = 1, max = 512 },
  height       = { var = "Height",       label = "Height",                 min = 1, max = 512 },
  length       = { var = "Length",       label = "Length",                 min = 1, max = 1024 },
  angularsize  = { var = "AngularSize",  label = "Angular size (degrees)", min = 0.05, max = 45 },
  coneangle    = { var = "ConeAngle",    label = "Cone angle (180: none)", min = 1, max = 180 },
  conesoftness = { var = "ConeSoftness", label = "Cone softness",          min = 0, max = 1 },
  focus        = { var = "Focus",        label = "Focus",                  min = 0, max = 32 },
  volumetric   = { var = "Volumetric",   label = "Volumetric scale",       min = 0, max = 8 },
  yaw          = { var = "Yaw",          label = "Rotation (degrees)",     min = 0, max = 360, decimals = 0 },
}

-- The kinds of light: the tool's title and help, the properties it has in
-- the order the panel shows them, and their defaults (brightness is the
-- radiance of a white light).
L.Kinds = {
  sphere = {
    title = "Sphere Light", order = 1,
    help = "A ball of light. With a cone it is a spot light.",
    props = { "brightness", "radius", "coneangle", "conesoftness", "focus", "volumetric" },
    defaults = { brightness = 400, radius = 4, coneangle = 180, conesoftness = 0, focus = 0, volumetric = 1 },
  },
  rect = {
    title = "Rect Light", order = 2,
    help = "A glowing rectangle facing away from the surface you place it on.",
    props = { "brightness", "width", "height", "coneangle", "conesoftness", "focus", "volumetric" },
    defaults = { brightness = 40, width = 32, height = 32, coneangle = 180, conesoftness = 0, focus = 0, volumetric = 1 },
  },
  disk = {
    title = "Disk Light", order = 3,
    help = "A glowing disk (or ellipse) facing away from the surface you place it on.",
    props = { "brightness", "width", "height", "coneangle", "conesoftness", "focus", "volumetric" },
    defaults = { brightness = 40, width = 32, height = 32, coneangle = 180, conesoftness = 0, focus = 0, volumetric = 1 },
  },
  cylinder = {
    title = "Cylinder Light", order = 4,
    help = "A glowing tube, laid along the surface you place it on.",
    props = { "brightness", "radius", "length", "volumetric" },
    defaults = { brightness = 150, radius = 2, length = 64, volumetric = 1 },
  },
  distant = {
    title = "Distant Light", order = 5,
    help = "Light from far away (a sun) shining the way you look when you place it.",
    props = { "brightness", "angularsize", "volumetric" },
    defaults = { brightness = 10, angularsize = 0.53, volumetric = 1 },
    max = { brightness = 500 },
  },
  dome = {
    title = "Dome Light", order = 6,
    help = "Light from the whole sky, in place of the map's. One at a time. Optionally a lat-long image.",
    props = { "brightness", "yaw" },
    defaults = { brightness = 1, yaw = 0 },
    max = { brightness = 20 },
    texture = true,
  },
}

-- Every property's value for a kind (the kind's default, else the least).
function L.Default(kind, prop)
  local k = L.Kinds[kind]
  local value = k and k.defaults[prop]
  if value ~= nil then return value end
  if prop == "coneangle" then return 180 end
  if prop == "volumetric" then return 1 end
  return L.Props[prop].min
end

-- A light's colour, each part 0..1 (as the entity keeps it and its property
-- editor edits it; 0..255 from a light saved by the first version).
function L.Color(ent)
  local c = ent:GetLightColor()
  if c.x > 1 or c.y > 1 or c.z > 1 then return c / 255 end
  return c
end

function L.Clamp(kind, prop, value)
  local p, k = L.Props[prop], L.Kinds[kind]
  local max = k and k.max and k.max[prop] or p.max
  return math.Clamp(tonumber(value) or L.Default(kind, prop), p.min, max)
end

if SERVER then
  CreateConVar("sbox_maxsourcept_lights", "50", { FCVAR_ARCHIVE, FCVAR_NOTIFY, FCVAR_REPLICATED },
    "Maximum SourcePT lights a player can make")
end
cleanup.Register("sourcept_lights")

-- A tool for one kind of light (its stool file: sourcept_lights.SetupTool(TOOL, kind)).
function L.SetupTool(TOOL, kind)
  local info = L.Kinds[kind]
  local mode = "sourcept_light_" .. kind

  TOOL.Category = "SourcePT"
  TOOL.Name = info.title
  TOOL.Information = { { name = "left" }, { name = "right" }, { name = "reload" } }
  TOOL.ClientConVar["r"] = "255"
  TOOL.ClientConVar["g"] = "255"
  TOOL.ClientConVar["b"] = "255"
  for _, prop in ipairs(info.props) do
    TOOL.ClientConVar[prop] = tostring(info.defaults[prop])
  end
  if info.texture then TOOL.ClientConVar["texture"] = "" end

  if CLIENT then
    language.Add("tool." .. mode .. ".name", info.title)
    language.Add("tool." .. mode .. ".desc", info.help)
    language.Add("tool." .. mode .. ".left", "Make a light, or apply the settings you changed to the light you aim at")
    language.Add("tool." .. mode .. ".right", "Copy the settings of the light you aim at")
    language.Add("tool." .. mode .. ".reload", "Apply all of the tool's settings to the light you aim at")
    language.Add("Cleanup_sourcept_lights", "SourcePT Lights")
    language.Add("Cleaned_sourcept_lights", "Cleaned up all SourcePT lights")
    language.Add("SBoxLimit_sourcept_lights", "You've hit the SourcePT light limit!")
    language.Add("Undone_sourcept_light", "Undone SourcePT light")
  end

  -- The tool's settings now: its colour (0..255 a part), numbers and image.
  local function settings(tool)
    local now = {
      color = Vector(
        math.Clamp(tool:GetClientNumber("r", 255), 0, 255),
        math.Clamp(tool:GetClientNumber("g", 255), 0, 255),
        math.Clamp(tool:GetClientNumber("b", 255), 0, 255)),
    }
    for _, prop in ipairs(info.props) do
      now[prop] = L.Clamp(kind, prop, tool:GetClientNumber(prop, info.defaults[prop]))
    end
    if info.texture then now.texture = string.sub(tool:GetClientInfo("texture"), 1, 255) end
    return now
  end

  -- Gives a light the tool's settings: all of them, or (changedOnly) those
  -- changed since the tool last made, set or copied a light, so that setting
  -- one light's colour leaves what else was edited on it as it is.
  local function apply(tool, ent, changedOnly)
    local now, before = settings(tool), changedOnly and tool.SourcePTApplied or nil
    if not before or before.color ~= now.color then ent:SetLightColor(now.color / 255) end
    for _, prop in ipairs(info.props) do
      if not before or before[prop] ~= now[prop] then ent["Set" .. L.Props[prop].var](ent, now[prop]) end
    end
    if info.texture and (not before or before.texture ~= now.texture) then ent:SetTexture(now.texture) end
    tool.SourcePTApplied = now
  end

  local function aimed(trace)
    local ent = trace.Entity
    return IsValid(ent) and ent:GetClass() == "sourcept_light" and ent:GetLightType() == kind and ent or nil
  end

  function TOOL:LeftClick(trace)
    if CLIENT then return true end
    local ply = self:GetOwner()
    local ent = aimed(trace)
    if ent then
      apply(self, ent, true)
      return true
    end
    if not trace.Hit or not ply:CheckLimit("sourcept_lights") then return false end
    ent = ents.Create("sourcept_light")
    if not IsValid(ent) then return false end
    ent:SetLightType(kind)
    -- On the surface, facing away from it; a distant light the way the player looks.
    ent:SetPos(trace.HitPos + trace.HitNormal * 6)
    ent:SetAngles(kind == "distant" and ply:EyeAngles() or trace.HitNormal:Angle())
    ent:Spawn()
    ent:Activate()
    for prop in pairs(L.Props) do
      ent["Set" .. L.Props[prop].var](ent, L.Default(kind, prop))
    end
    apply(self, ent)
    local phys = ent:GetPhysicsObject()
    if IsValid(phys) then phys:EnableMotion(false) end
    ply:AddCount("sourcept_lights", ent)
    ply:AddCleanup("sourcept_lights", ent)
    undo.Create("sourcept_light")
    undo.AddEntity(ent)
    undo.SetPlayer(ply)
    undo.Finish()
    return true
  end

  function TOOL:RightClick(trace)
    local ent = aimed(trace)
    if not ent then return false end
    if CLIENT then return true end
    local ply = self:GetOwner()
    local color = L.Color(ent) * 255
    color = Vector(math.Round(color.x), math.Round(color.y), math.Round(color.z))
    -- What the tool will hold once the commands below arrive: the light's.
    local copied = { color = color }
    ply:ConCommand(mode .. "_r " .. color.x)
    ply:ConCommand(mode .. "_g " .. color.y)
    ply:ConCommand(mode .. "_b " .. color.z)
    for _, prop in ipairs(info.props) do
      local text = string.format("%.3f", ent["Get" .. L.Props[prop].var](ent))
      copied[prop] = L.Clamp(kind, prop, tonumber(text))
      ply:ConCommand(mode .. "_" .. prop .. " " .. text)
    end
    if info.texture then
      copied.texture = ent:GetTexture()
      ply:ConCommand(mode .. '_texture "' .. string.gsub(copied.texture, '[";\n]', "") .. '"')
    end
    self.SourcePTApplied = copied
    return true
  end

  function TOOL:Reload(trace)
    local ent = aimed(trace)
    if not ent then return false end
    if SERVER then apply(self, ent) end
    return true
  end

  function TOOL.BuildCPanel(panel)
    panel:AddControl("Header", { Description = info.help })
    if not sourcept then
      panel:Help("SourcePT is not running (or is older than these tools): lights made now show once it is.")
    end
    local cvars = { mode .. "_r", mode .. "_g", mode .. "_b" }
    for _, prop in ipairs(info.props) do cvars[#cvars + 1] = mode .. "_" .. prop end
    if info.texture then cvars[#cvars + 1] = mode .. "_texture" end
    panel:AddControl("ComboBox", { MenuButton = 1, Folder = mode, Options = {}, CVars = cvars })
    panel:AddControl("Color", { Label = "Color", Red = mode .. "_r", Green = mode .. "_g", Blue = mode .. "_b" })
    for _, prop in ipairs(info.props) do
      local p = L.Props[prop]
      panel:NumSlider(p.label, mode .. "_" .. prop, p.min, info.max and info.max[prop] or p.max, p.decimals or 2)
    end
    if info.texture then
      panel:TextEntry("Image", mode .. "_texture")
      panel:ControlHelp("A lat-long image file (DDS, HDR, PNG, JPG): a full path, or one under garrysmod/. Empty: the colour alone.")
    end
    panel:AddControl("ListBox", { Label = "Gizmos", Options = {
      ["Never"] = { sourcept_light_gizmos = "0" },
      ["With the physics gun or tool gun"] = { sourcept_light_gizmos = "1" },
      ["Always"] = { sourcept_light_gizmos = "2" } } })
    panel:Help("A light's gizmo shows its shape and settings; grab it at the square in its middle. Hold C and right-click a light to edit its properties.")
  end
end
