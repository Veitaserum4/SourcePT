#pragma once

#include <cstdio>

// The engine keeps drawing what is outside the camera's view frustum (the path
// tracer needs off-screen objects for shadows, reflections and bounce light):
// in the views that render to the back buffer (main view, 3D skybox) the world
// walk, the area-portal flow and the client's renderable culling no longer
// test the frustum. What is visible is then the map's PVS and the areas
// connected through open area portals. Shadow-depth and off-target views
// (water, monitors, Lua render targets) cull as before. Code patches and
// vtable hooks in engine.dll and client.dll, no cvars.
// OPENREMIX_PROXY_ENGINE_NOCULL=0 turns it off;
// OPENREMIX_PROXY_ENGINE_NOCULL_MAX=<n> caps the renderables kept per view
// (default 4096).
namespace proxy::engine_nocull {

// Validates the loaded engine.dll against the one build this was written for
// and installs what matches (each item on its own; client.dll follows on the
// main thread once it is loaded). materials: IMaterialSystem, renderView:
// IVRenderView. False when disabled.
bool install(void *materials, void *renderView);

// Whether the calling thread's render context draws into a render-target
// texture that is not one of the engine's own (theirs are named _rt_...): a
// target an addon made (GetRenderTargetEx) and renders a view into
// (render.RenderView: a phone's camera, a picture taken with render.Capture).
// Such a view is rasterized by D3D as the game draws it (d3d::noteNativeView):
// what reads the target wants its pixels. 1: the view's own target is the
// addon's. 2: an engine target pushed inside such a view (its water
// refraction, its resolved depth), which that view samples. 0: neither.
// Main thread, at a view's world lists.
int addonTargetView();

void dumpStatistics(FILE *out);

} // namespace proxy::engine_nocull
