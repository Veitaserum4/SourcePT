# SourcePT addon for Garry's Mod

Copy the `sourcept` folder into `garrysmod/addons`.

## Light tools

Six tools in the spawn menu's tool list under **SourcePT**, one for each kind of light the OpenRemix runtime
has: sphere (a spot light with a cone), rect, disk, cylinder, distant and dome.

- Left click makes a light where you aim, or applies the tool's settings to the light you aim at.
- Right click copies the settings of the light you aim at.
- A light is an entity (`sourcept_light`) that is never drawn itself. While you hold the physics gun or the tool
  gun, a gizmo is drawn over the view in its place: the light's shape, size, direction and cone in outline, in
  the light's colour, with its settings beneath (`sourcept_light_gizmos`: 0 never, 1 with those weapons, 2
  always). Grab it at the square in the middle, press Use on it to turn it on and off, or hold C and right-click
  it to edit its properties. It is undone, cleaned up, limited
  (`sbox_maxsourcept_lights`, 50) and duplicated like other tool entities.
- A dome light replaces the map's sky light while it is on; the last one made is the one that shows.

The lights exist only for players running SourcePT. On a server every such player sees them; others see the
handles and no light.

## NUMOS sky

- When NUMOS sky is enabled, the map's `env_sun` sprite is turned off (and restores it if NUMOS sky is
  turned off).
- While NUMOS sky is enabled, Garry's Mod's Sun Editor (`edit_sun`) also moves the NUMOS sky sun; removing the
  editor hands sun control back to NUMOS time of day/sun elevation and rotation.

## For scripts

The wrapper puts a `sourcept` table in the client's Lua state (`src/gmod_lua.cpp` lists its fields):

```lua
if sourcept then
  sourcept.SetLight("my_light", {
    type = "rect",                 -- sphere, rect, disk, cylinder, distant, dome
    pos = Vector(0, 0, 100), angles = Angle(90, 0, 0),
    color = Color(255, 200, 150), brightness = 40,
    width = 32, height = 32,
  })
  sourcept.RemoveLight("my_light")
end
```

A light stays until it is removed or the map changes. The table appears once the first frame of a map has been
drawn, so look for it when you use it and not when your file loads.
