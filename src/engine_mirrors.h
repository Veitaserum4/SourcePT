#pragma once

#include <cstdio>

// The engine's reflection and refraction views for reflective glass
// (func_reflective_glass) skipped: the proxy draws the glass as a path-traced
// mirror (bsp::mirrorMaterial), and the local player's model is rendered
// generally for all PSRs. Two code patches in client.dll of one build, checked
// at install. Off with OPENREMIX_PROXY_MIRRORS=0 (the glass as the engine draws
// it) or OPENREMIX_PROXY_GLASS_VIEWS=1 (the views kept).
namespace proxy::engine_mirrors {

// Main thread; again until client.dll is loaded, then once.
void install();

void dumpStatistics(FILE *out);

} // namespace proxy::engine_mirrors
