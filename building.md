# Building

| Target | `GAME` | Arch | Install directory | Games |
| --- | --- | --- | --- | --- |
| Garry's Mod | `gmod` | x64 | `bin/win64` | Garry's Mod |
| Source SDK 2013 Multiplayer | `sdk2013mp-x64` | x64 | `bin/x64` | Source SDK Base 2013 Multiplayer, Team Fortress 2 |
| Source-built engine | `source-engine` | x64 | `bin` | An x64 engine built from source (`hl2_launcher.exe`), for development |
| Source SDK 2013 Singleplayer | `sdk2013sp-x32` | x86 | `bin` | Source SDK Base 2013 Singleplayer (`upcoming` branch), Entropy: Zero 2 |
| Source SDK 2013 Multiplayer | `sdk2013mp-x32` | x86 | `bin` | Source SDK Base 2013 Multiplayer (32-bit) |
| Left 4 Dead 2 | `l4d2` | x86 | `bin` | Left 4 Dead 2 |
| Half-Life 2 RTX | `hl2rtx` | x86 | `bin` | Half-Life 2 RTX |
| Portal 2 | `portal2` | x86 | `bin` | Portal 2 |
| INFRA | `infra` | x86 | `bin` | INFRA |
| Fistful of Frags | `fof` | x86 | `bin` | Fistful of Frags |

`GAME=all` builds every target of the architecture into one `shaderapidx9.dll`, which picks its game when loaded (`OPENREMIX_PROXY_GAME=<GAME>` overrides it).

x86 games also need the bridge.

## Linux

Needs `git meson ninja glslang mingw-w64-gcc` (Arch package names).

```sh
git clone https://github.com/OpenRenderCollective/OpenRemix ../OpenRemix
R=$(realpath ../OpenRemix/public/include)
S=$(realpath ../OpenRemix/subprojects/SDL3-3.4.14/include)
GAME=gmod
```

Proxy, x64 game:

```sh
meson setup --cross-file cross/x86_64-w64-mingw32.txt -Dgame=$GAME -Dopenremix_include=$R _build/$GAME
meson compile -C _build/$GAME
```

Proxy, x86 game:

```sh
meson setup --cross-file cross/i686-w64-mingw32.txt -Dgame=$GAME -Dopenremix_include=$R _build/$GAME
meson compile -C _build/$GAME
```

Bridge:

```sh
cd bridge
meson setup --cross-file cross/i686-w64-mingw32.txt -Dopenremix_include=$R _build/i686
meson setup --cross-file cross/x86_64-w64-mingw32.txt -Dopenremix_include=$R -Dsdl_include=$S _build/x86_64
meson compile -C _build/i686
meson compile -C _build/x86_64
```

## Windows

[MSYS2](https://www.msys2.org). x64 targets build in the MINGW64 shell, x86 targets in the MINGW32 shell.

```sh
pacman -S --needed git mingw-w64-x86_64-{gcc,meson,ninja,glslang} mingw-w64-i686-{gcc,meson,ninja}
git clone https://github.com/OpenRenderCollective/OpenRemix ../OpenRemix
```

In each shell:

```sh
R=$(cygpath -am ../OpenRemix/public/include)
S=$(cygpath -am ../OpenRemix/subprojects/SDL3-3.4.14/include)
GAME=gmod
```

Proxy (MINGW64 for an x64 game, MINGW32 for an x86 game):

```sh
export PATH=$PATH:/mingw64/bin   # MINGW32 only: glslangValidator
meson setup -Dgame=$GAME -Dopenremix_include=$R _build/$GAME
meson compile -C _build/$GAME
```

Bridge client (MINGW32):

```sh
cd bridge
meson setup -Dopenremix_include=$R _build/i686
meson compile -C _build/i686
```

Bridge host (MINGW64):

```sh
cd bridge
meson setup -Dopenremix_include=$R -Dsdl_include=$S _build/x86_64
meson compile -C _build/x86_64
```

## Install

In the game's install directory:

- Rename the game's `shaderapidx9.dll` to `shaderapidx9_orig.dll`.
- Copy in `_build/$GAME/shaderapidx9.dll`.
- Put the OpenRemix runtime (`remix.dll` and its dependencies) in `openremix/`.
- x86 games: copy in `bridge/_build/i686/remix_bridge.dll`, and put `bridge/_build/x86_64/openremix_bridge_host.exe` in `openremix/`.

## After a Garry's Mod update

The Garry's Mod proxy finds the engine code it hooks in whatever build is running (`src/gmod_build.cpp`): classes by
their RTTI names, functions by their vtable slots and how they start, places inside functions by their instructions.
An update that only moves code needs nothing. When an update changes a hooked function, the hooks of that function
stay off, the others stay in place, and the game shows which ones for a minute after each map load (and in the
SourcePT section of the OpenRemix panel).

To see what a build gives without starting the game, the build also makes `gmod-build-check`:

```sh
_build/gmod-build-check.exe "C:\Program Files (x86)\Steam\steamapps\common\GarrysMod"
```

It lists every group as found or with what was not as expected, then where each function and patch is, and exits with
the number of groups not found. A group that fails names the function or instruction to look at in the new
`engine.dll`, `client.dll` or `materialsystem.dll`; the instructions each one expects are quoted beside its pattern in
`src/gmod_build.cpp`. `OPENREMIX_PROXY_BUILD_WARNING_TEST=1` shows the in-game warning on a build where nothing failed.
