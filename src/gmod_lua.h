#pragma once
// Garry's Mod: the `sourcept` Lua table of the client's state (gmod_lua.cpp
// has what is in it). Other games have no Lua: gmod_only_stubs.cpp.
#include <cstdio>

namespace proxy::gmod_lua {

// Main thread, once per view (the DrawWorldLists hook): makes the table in a
// state that has none, and drops the script's lights with the state.
void poll();

void dumpStatistics(FILE *out);

} // namespace proxy::gmod_lua
