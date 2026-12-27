#pragma once
#include <windows.h>

#include <cstdio>

// Garry's Mod (x64): engine CPU costs outside rendering (gmod_turbo.cpp).
namespace proxy::gmod_turbo {

// Replaces the shader API's search for repeated state transitions; once,
// before it makes any.
void installTransitions(HMODULE shaderApi);
void dumpStatistics(FILE *out);

} // namespace proxy::gmod_turbo
