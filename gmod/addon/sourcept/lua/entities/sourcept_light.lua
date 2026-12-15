-- SourcePT: a light of the wrapper's (sourcept.SetLight), made by the light
-- tools. The entity is the light's handle: a small cube to grab that is never
-- drawn (it would shadow the light at its centre). While the player holds the
-- physics gun or the tool gun, a gizmo is drawn over the view in its place:
-- the light's shape and settings in outline.

AddCSLuaFile()
if not sourcept_lights then include("autorun/sourcept_lights.lua") end
local L = sourcept_lights

ENT.Type = "anim"
ENT.Base = "base_anim"
ENT.PrintName = "SourcePT Light"
ENT.Category = "SourcePT"
ENT.Spawnable = false
ENT.Editable = true
ENT.RenderGroup = RENDERGROUP_OPAQUE

local kHandle = "models/hunter/blocks/cube025x025x025.mdl"

function ENT:SetupDataTables()
  local function float(slot, prop, order, category)
    local p = L.Props[prop]
    self:NetworkVar("Float", slot, p.var, { KeyName = prop,
      Edit = { type = "Float", title = p.label, min = p.min, max = p.max, order = order, category = category } })
  end
  self:NetworkVar("String", 0, "LightType")
  self:NetworkVar("String", 1, "Texture", { KeyName = "texture",
    Edit = { type = "Generic", title = "Dome image", order = 20, category = "Dome" } })
  self:NetworkVar("Bool", 0, "LightOn", { KeyName = "on", Edit = { type = "Boolean", title = "On", order = 1 } })
  self:NetworkVar("Vector", 0, "LightColor", { KeyName = "color",
    Edit = { type = "VectorColor", title = "Color", order = 2 } })
  float(0, "brightness", 3)
  float(1, "radius", 10, "Size")
  float(2, "width", 11, "Size")
  float(3, "height", 12, "Size")
  float(4, "length", 13, "Size")
  float(5, "angularsize", 14, "Size")
  float(6, "coneangle", 15, "Shaping")
  float(7, "conesoftness", 16, "Shaping")
  float(8, "focus", 17, "Shaping")
  float(9, "volumetric", 4)
  float(10, "yaw", 21, "Dome")
  if SERVER then
    self:SetLightOn(true)
    self:SetLightColor(Vector(1, 1, 1))
  end
end

if SERVER then
  function ENT:Initialize()
    self:SetModel(kHandle)
    self:PhysicsInit(SOLID_VPHYSICS)
    self:SetMoveType(MOVETYPE_VPHYSICS)
    self:SetSolid(SOLID_VPHYSICS)
    self:DrawShadow(false)
    if self:GetLightType() == "" then self:SetLightType("sphere") end
    local phys = self:GetPhysicsObject()
    if IsValid(phys) then phys:Wake() end
  end

  -- Lights everywhere light what a player sees: never dormant on a client.
  function ENT:UpdateTransmitState()
    return TRANSMIT_ALWAYS
  end

  -- Use: on and off.
  function ENT:Use(activator)
    if IsValid(activator) and activator:IsPlayer() then self:SetLightOn(not self:GetLightOn()) end
  end
  return
end

-- Client: the light itself.

function ENT:Draw()
end

-- The wrapper's light id: apart from other scripts' small numbers.
local function lightId(ent)
  return 8589934592 + ent:EntIndex()
end

function ENT:UpdateLight()
  local st = sourcept
  if not st or not st.SetLight then return end
  local id = lightId(self)
  local kind = self:GetLightType()
  local info = L.Kinds[kind]
  if not info or not self:GetLightOn() then
    if self.SourcePTLit then
      st.RemoveLight(id)
      self.SourcePTLit = false
    end
    return
  end
  local angles = self:GetAngles()
  local forward, right, up = angles:Forward(), angles:Right(), angles:Up()
  local color = L.Color(self) * self:GetBrightness()
  local t = {
    type = kind,
    radiance = color,
    dir = forward, xAxis = right, yAxis = up,
    radius = self:GetRadius(),
    width = self:GetWidth(), height = self:GetHeight(),
    length = self:GetLength(),
    angle = self:GetAngularSize(),
    volumetric = self:GetVolumetric(),
  }
  t.pos = self:GetPos()
  if kind == "sphere" or kind == "rect" or kind == "disk" then
    t.coneAngle = self:GetConeAngle()
    t.coneSoftness = self:GetConeSoftness()
    t.focus = self:GetFocus()
  elseif kind == "cylinder" then
    t.xAxis = up -- its length
  elseif kind == "dome" then
    t.yaw = self:GetYaw()
    local texture = self:GetTexture()
    if texture ~= "" then t.texture = texture end
  end
  self.SourcePTLit = st.SetLight(id, t) or self.SourcePTLit
end

function ENT:Think()
  self:UpdateLight()
  self:SetNextClientThink(CurTime())
  return true
end

function ENT:OnRemove()
  if sourcept and sourcept.RemoveLight then sourcept.RemoveLight(lightId(self)) end
  self.SourcePTLit = false
end

-- The gizmos: each light's shape in outline, drawn in 2D over the view (the
-- HUD: nothing of it is in the scene, so nothing of it is lit or shadows).

local kHandleWeapons = { weapon_physgun = true, gmod_tool = true }
local kGizmoDistance = 4000 -- units: no gizmos beyond
local kLabelDistance = 900
local gizmos = CreateClientConVar("sourcept_light_gizmos", "1", true, false,
  "SourcePT light gizmos: 0 never, 1 while holding the physics gun or the tool gun, 2 always", 0, 2)

local eyePos, eyeForward

-- Everything is drawn as textured quads, as the HUD's text is: the wrapper
-- shows no line primitives (surface.DrawLine).
local kWhite = Material("vgui/white")

-- A gizmo's lines are gathered, then drawn twice: dark and wide beneath,
-- the colour over it, so they read against any background. segments: x,
-- y, length, angle of each; bounds: what they cover on screen.
local segments, segmentCount = {}, 0
local boundsLeft, boundsTop, boundsRight, boundsBottom

-- A line between two points of the world, where both are before the eye.
local function line(a, b)
  if (a - eyePos):Dot(eyeForward) < 4 or (b - eyePos):Dot(eyeForward) < 4 then return end
  local s, e = a:ToScreen(), b:ToScreen()
  local dx, dy = e.x - s.x, e.y - s.y
  local length = math.sqrt(dx * dx + dy * dy)
  if length < 0.5 or length > 8000 then return end
  segments[segmentCount + 1] = (s.x + e.x) / 2
  segments[segmentCount + 2] = (s.y + e.y) / 2
  segments[segmentCount + 3] = length
  segments[segmentCount + 4] = -math.deg(math.atan2(dy, dx))
  segmentCount = segmentCount + 4
  boundsLeft, boundsRight = math.min(boundsLeft, s.x, e.x), math.max(boundsRight, s.x, e.x)
  boundsTop, boundsBottom = math.min(boundsTop, s.y, e.y), math.max(boundsBottom, s.y, e.y)
end

local function beginLines(at)
  segmentCount = 0
  boundsLeft, boundsTop, boundsRight, boundsBottom = at.x, at.y, at.x, at.y
end

local function drawLines(red, green, blue, alpha, thickness)
  surface.SetMaterial(kWhite)
  surface.SetDrawColor(0, 0, 0, alpha * 0.75)
  for i = 1, segmentCount, 4 do
    surface.DrawTexturedRectRotated(segments[i], segments[i + 1], segments[i + 2] + thickness + 2, thickness + 2,
      segments[i + 3])
  end
  surface.SetDrawColor(red, green, blue, alpha)
  for i = 1, segmentCount, 4 do
    surface.DrawTexturedRectRotated(segments[i], segments[i + 1], segments[i + 2] + 1, thickness, segments[i + 3])
  end
end

-- An ellipse about `centre` with the half axes a and b (vectors).
local function ellipse(centre, a, b, segments, from, to)
  segments = segments or 32
  from, to = from or 0, to or math.pi * 2
  local last
  for i = 0, segments do
    local t = from + (to - from) * i / segments
    local point = centre + a * math.cos(t) + b * math.sin(t)
    if last then line(last, point) end
    last = point
  end
end

local function arrow(from, dir, length, side)
  local tip = from + dir * length
  line(from, tip)
  line(tip, tip - dir * (length * 0.25) + side * (length * 0.12))
  line(tip, tip - dir * (length * 0.25) - side * (length * 0.12))
end

-- The cone of a shaped light: its edge along four sides and a ring across it.
local function cone(pos, forward, right, up, angle, reach)
  if angle >= 180 then return end
  local a = math.rad(math.min(angle, 89))
  local along, across = math.cos(a) * reach, math.sin(a) * reach
  local centre = pos + forward * along
  line(pos, centre + right * across)
  line(pos, centre - right * across)
  line(pos, centre + up * across)
  line(pos, centre - up * across)
  ellipse(centre, right * across, up * across, 32)
end

local shapes = {}

function shapes.sphere(ent, pos, f, r, u)
  -- Its outline as the viewer sees it (three rings were a tangle).
  local radius = ent:GetRadius()
  local toEye = (eyePos - pos):GetNormalized()
  local side = toEye:Cross(Vector(0, 0, 1))
  if side:LengthSqr() < 1e-4 then side = Vector(1, 0, 0) end
  side:Normalize()
  ellipse(pos, side * radius, side:Cross(toEye) * radius)
  cone(pos, f, r, u, ent:GetConeAngle(), math.max(radius * 6, 64))
end

function shapes.rect(ent, pos, f, r, u)
  local x, y = r * (ent:GetWidth() / 2), u * (ent:GetHeight() / 2)
  line(pos - x - y, pos + x - y)
  line(pos + x - y, pos + x + y)
  line(pos + x + y, pos - x + y)
  line(pos - x + y, pos - x - y)
  line(pos - x - y, pos + x + y)
  line(pos + x - y, pos - x + y)
  local reach = math.max(ent:GetWidth(), ent:GetHeight(), 32)
  arrow(pos, f, reach * 0.75, r)
  cone(pos, f, r, u, ent:GetConeAngle(), reach * 1.5)
end

function shapes.disk(ent, pos, f, r, u)
  local x, y = r * (ent:GetWidth() / 2), u * (ent:GetHeight() / 2)
  ellipse(pos, x, y)
  line(pos - x, pos + x)
  line(pos - y, pos + y)
  local reach = math.max(ent:GetWidth(), ent:GetHeight(), 32)
  arrow(pos, f, reach * 0.75, r)
  cone(pos, f, r, u, ent:GetConeAngle(), reach * 1.5)
end

function shapes.cylinder(ent, pos, f, r, u)
  local radius, half = ent:GetRadius(), u * (ent:GetLength() / 2)
  ellipse(pos + half, f * radius, r * radius, 16)
  ellipse(pos - half, f * radius, r * radius, 16)
  for _, side in ipairs({ f, r, -f, -r }) do
    line(pos + half + side * radius, pos - half + side * radius)
  end
end

-- A sun: its disk and rays along the way it shines.
function shapes.distant(ent, pos, f, r, u)
  local size = 14
  ellipse(pos, r * size, u * size, 24)
  arrow(pos, f, 56, r)
  for i = 0, 5 do
    local t = i * math.pi / 3
    local from = pos + (r * math.cos(t) + u * math.sin(t)) * size
    line(from, from + f * 36)
  end
end

-- The sky: a bowl over the handle, upright whatever the handle's angles, and
-- a mark for the image's rotation.
function shapes.dome(ent, pos)
  local size = 28
  local x, y, z = Vector(size, 0, 0), Vector(0, size, 0), Vector(0, 0, size)
  ellipse(pos, x, y)
  ellipse(pos, x, z, 16, 0, math.pi)
  ellipse(pos, y, z, 16, 0, math.pi)
  local yaw = math.rad(ent:GetYaw())
  local mark = Vector(math.cos(yaw), math.sin(yaw), 0)
  arrow(pos, mark, size, Vector(-mark.y, mark.x, 0))
end

local function brightness(value)
  if value >= 100 then return string.format("%d", value) end
  return string.format("%.2f", value):gsub("%.?0+$", "")
end

-- What the label says of a light: its settings as the tool names them.
local function describe(ent, kind, info)
  local parts = { "brightness " .. brightness(ent:GetBrightness()) }
  if kind == "sphere" then
    parts[#parts + 1] = "radius " .. brightness(ent:GetRadius())
  elseif kind == "rect" or kind == "disk" then
    parts[#parts + 1] = brightness(ent:GetWidth()) .. " x " .. brightness(ent:GetHeight())
  elseif kind == "cylinder" then
    parts[#parts + 1] = "radius " .. brightness(ent:GetRadius()) .. ", length " .. brightness(ent:GetLength())
  elseif kind == "distant" then
    parts[#parts + 1] = brightness(ent:GetAngularSize()) .. " degrees wide"
  elseif kind == "dome" and ent:GetTexture() ~= "" then
    parts[#parts + 1] = string.GetFileFromFilename(ent:GetTexture())
  end
  if (kind == "sphere" or kind == "rect" or kind == "disk") and ent:GetConeAngle() < 180 then
    parts[#parts + 1] = "cone " .. brightness(ent:GetConeAngle())
  end
  return table.concat(parts, ", ")
end

surface.CreateFont("sourcept_light_title", { font = "Tahoma", size = 15, weight = 700, antialias = true })
surface.CreateFont("sourcept_light_detail", { font = "Tahoma", size = 13, weight = 500, antialias = true })

-- A label: its lines centred under (x, y) on a dark plate.
local function label(x, y, title, colour, detail)
  surface.SetFont("sourcept_light_title")
  local width, height = surface.GetTextSize(title)
  local detailWidth, detailHeight = 0, 0
  if detail then
    surface.SetFont("sourcept_light_detail")
    detailWidth, detailHeight = surface.GetTextSize(detail)
  end
  local w, h = math.max(width, detailWidth) + 14, height + detailHeight + 8
  x = math.Clamp(x, w / 2 + 4, ScrW() - w / 2 - 4)
  y = math.Clamp(y, 4, ScrH() - h - 4)
  draw.RoundedBox(4, x - w / 2, y, w, h, Color(0, 0, 0, 190))
  draw.SimpleText(title, "sourcept_light_title", x, y + 4, colour, TEXT_ALIGN_CENTER, TEXT_ALIGN_TOP)
  if detail then
    draw.SimpleText(detail, "sourcept_light_detail", x, y + 4 + height, Color(225, 225, 225), TEXT_ALIGN_CENTER,
      TEXT_ALIGN_TOP)
  end
end

hook.Add("HUDPaint", "sourcept_light_gizmos", function()
  local mode = gizmos:GetInt()
  if mode == 0 then return end
  local ply = LocalPlayer()
  if not IsValid(ply) then return end
  if mode == 1 then
    local weapon = ply:GetActiveWeapon()
    if not IsValid(weapon) or not kHandleWeapons[weapon:GetClass()] then return end
  end
  eyePos, eyeForward = EyePos(), EyeAngles():Forward()
  -- The lights in view, the farthest first (near ones draw over them), and
  -- the one nearest the crosshair: the one the player is at work on.
  local shown, focus, focusOffset = {}, nil, 160
  local centreX, centreY = ScrW() / 2, ScrH() / 2
  for _, ent in ipairs(ents.FindByClass("sourcept_light")) do
    local kind = ent:GetLightType()
    local pos = ent:GetPos()
    local distance = pos:Distance(eyePos)
    if L.Kinds[kind] and shapes[kind] and distance < kGizmoDistance and (pos - eyePos):Dot(eyeForward) > 4 then
      local at = pos:ToScreen()
      shown[#shown + 1] = { ent = ent, kind = kind, pos = pos, distance = distance, at = at }
      local offset = math.sqrt((at.x - centreX) ^ 2 + (at.y - centreY) ^ 2)
      if offset < focusOffset then focus, focusOffset = ent, offset end
    end
  end
  table.sort(shown, function(a, b) return a.distance > b.distance end)
  for _, item in ipairs(shown) do
    local ent, kind, at = item.ent, item.kind, item.at
    local focused = ent == focus
    -- In the light's colour at its brightest (a dark colour still shows);
    -- grey when off. Fainter with distance, but for the one in focus.
    local on = ent:GetLightOn()
    local c = L.Color(ent)
    local peak = math.max(c.x, c.y, c.z, 0.004)
    local red, green, blue = 150, 150, 150
    if on then red, green, blue = c.x / peak * 255, c.y / peak * 255, c.z / peak * 255 end
    local alpha = focused and 255 or math.Remap(math.Clamp(item.distance, 600, kGizmoDistance), 600, kGizmoDistance, 220, 70)
    local angles = ent:GetAngles()
    beginLines(at)
    shapes[kind](ent, item.pos, angles:Forward(), angles:Right(), angles:Up())
    drawLines(red, green, blue, alpha, focused and 3 or 2)
    -- The handle: where to grab.
    local size = focused and 6 or 4
    surface.SetMaterial(kWhite)
    surface.SetDrawColor(0, 0, 0, alpha)
    surface.DrawTexturedRect(at.x - size - 2, at.y - size - 2, size * 2 + 4, size * 2 + 4)
    surface.SetDrawColor(255, 255, 255, alpha)
    surface.DrawTexturedRect(at.x - size, at.y - size, size * 2, size * 2)
    surface.SetDrawColor(red, green, blue, alpha)
    surface.DrawTexturedRect(at.x - size + 2, at.y - size + 2, size * 2 - 4, size * 2 - 4)
    -- Its name under the whole shape, clear of it; its settings when in focus.
    if focused or item.distance < kLabelDistance then
      local title = L.Kinds[kind].title .. (on and "" or " (off)")
      label((boundsLeft + boundsRight) / 2, math.max(boundsBottom, at.y + size) + 8, title, Color(red, green, blue),
        focused and describe(ent, kind, L.Kinds[kind]) or nil)
    end
  end
end)
