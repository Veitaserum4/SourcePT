project('gmodrtx', ['cpp', 'c'], version: '0.1.0',
        default_options: ['cpp_std=c++17', 'warning_level=2', 'buildtype=release', 'b_ndebug=if-release'])

# One tree, several engines ("variants"), chosen at configure time (-Dgame=):
# one of them alone, or -Dgame=all: every variant of the cross file's
# architecture in one shaderapidx9.dll, which picks its game when it is loaded
# (src/dispatch.cpp). The default (auto) is Garry's Mod alone with
# cross/x86_64-w64-mingw32.txt, Left 4 Dead 2 alone with
# cross/i686-w64-mingw32.txt. src/game.h holds what differs between them.
game = get_option('game')
cpu = host_machine.cpu_family()
if game == 'auto'
  game = cpu == 'x86_64' ? 'gmod' : 'l4d2'
endif

remix_inc = get_option('openremix_include')
if remix_inc == ''
  error('set -Dopenremix_include=<openremix>/public/include')
endif
# SDL3 headers for the panel's events (the runtime ships SDL3_shared.dll).
sdl_inc = get_option('sdl_include')
if sdl_inc == ''
  sdl_inc = remix_inc / '..' / '..' / 'subprojects' / 'SDL3-3.4.14' / 'include'
endif

subdir('deps/dxso')
bcrypt_dep = meson.get_compiler('cpp').find_library('bcrypt')

# The proxy's own host-pass shaders (src/shaders), SPIR-V as C arrays.
glslang = find_program('glslangValidator')
host_shaders = []
foreach shader : ['host_depth.vert', 'host_depth.frag', 'host_frame_depth.frag', 'host_scene_depth.frag']
  host_shaders += custom_target(shader + '.inc',
    input: 'src/shaders' / shader, output: shader + '.inc',
    command: [glslang, '-V', '--vn', shader.replace('.', '_'), '-o', '@OUTPUT@', '@INPUT@'])
endforeach

common_sources = [
  'src/main.cpp', 'src/vtable_proxy.cpp', 'src/d3d_hooks.cpp', 'src/remix_output.cpp', 'src/texture_formats.cpp',
  'src/dxvk_hash.cpp', 'src/texture_categories.cpp', 'src/source_fs.cpp', 'src/bsp_world.cpp',
  'src/refract_material.cpp', 'src/refract_native.cpp', 'src/cubemap_overrides.cpp',
  'src/engine_materials.cpp', 'src/material_shading.cpp', 'src/pbr_rules.cpp',
  'src/vertex_program.cpp', 'src/particles.cpp', 'src/diag.cpp', 'src/lzma_source.cpp',
  'src/host_passes.cpp', 'src/vb_origins.cpp', 'src/bake_sky.cpp', 'src/bake_sky_cache.cpp',
  'src/source_lights.cpp', 'src/styled_lights.cpp', 'src/frame_profile.cpp', 'src/light_editor.cpp',
  'src/shader_tables.cpp', 'src/fixed_function.cpp', 'src/api_lights.cpp', 'src/physics_effects.cpp',
  'deps/lzma/LzmaDec.c', 'deps/lz4/lz4.c', host_shaders,
]
cpp_compiler = meson.get_compiler('cpp')
is_gcc_syntax = cpp_compiler.get_argument_syntax() == 'gcc'
common_args = ['-DNOMINMAX', '-D_CRT_SECURE_NO_WARNINGS']
link_args = []
if is_gcc_syntax
  link_args += ['-static', '-static-libgcc', '-static-libstdc++']
endif
# x86: the Remix API is used through the bridge (remix_c.h is 64-bit only
# unless allowed; empty, as the headers that define it themselves). The
# GMod-only modules' entry points as no-ops, the 32-bit module helpers and
# the runtime UI in the bridge host.
x86_args = ['-DREMIX_ALLOW_X86=']
x86_sources = ['src/gmod_only_stubs.cpp', 'src/pe_module.cpp', 'src/bridge_ui.cpp']
if cpu == 'x86' and is_gcc_syntax
  link_args += '-Wl,--enable-stdcall-fixup'
endif
# src/entry.cpp
entry_args = []
if is_gcc_syntax
  entry_args = cpu == 'x86' ? ['-Wl,-e,_ProxyEntry@12'] : ['-Wl,-e,ProxyEntry']
endif

# The variants: the architecture, the define src/game.h reads, what the
# variant adds to the common sources, and its exports.
variants = {
  'gmod': {
    'cpu': 'x86_64', 'what': 'Garry\'s Mod', 'args': ['-DPROXY_GAME_GMOD'],
    'sources': ['src/engine_hooks.cpp', 'src/remix_ui.cpp', 'src/engine_patches.cpp', 'src/engine_lights.cpp',
                'src/engine_shadows.cpp', 'src/engine_nocull.cpp', 'src/engine_mirrors.cpp',
                'src/workshop_content.cpp', 'src/gmod_build.cpp', 'src/pe_module.cpp', 'src/gmod_lua.cpp',
                'src/gmod_turbo.cpp'],
    'def': 'shaderapidx9.def',
  },
  # Source SDK 2013 Multiplayer x64 (Source SDK Base 2013 Multiplayer, Team
  # Fortress 2): OpenRemix in process and GMod's interface-based engine hooks
  # and panel; GMod's build-specific engine patches off (their entry points as
  # no-ops); the module helpers for the classes it finds by RTTI.
  'sdk2013mp-x64': {
    'cpu': 'x86_64', 'what': 'Source SDK 2013 Multiplayer x64', 'args': ['-DPROXY_GAME_SDK2013MP_X64'],
    'sources': ['src/engine_hooks.cpp', 'src/remix_ui.cpp', 'src/gmod_only_stubs.cpp', 'src/pe_module.cpp'],
    'def': 'shaderapidx9.def',
  },
  # An engine built from source (x64, Half-Life 2's content): the 64-bit
  # engine side above; its material layout read from its code
  # (src/source_engine_layout.h). Its shader API exports CreateInterface alone.
  'source-engine': {
    'cpu': 'x86_64', 'what': 'source-built engine', 'args': ['-DPROXY_GAME_SOURCE_ENGINE'],
    'sources': ['src/engine_hooks.cpp', 'src/remix_ui.cpp', 'src/gmod_only_stubs.cpp', 'src/pe_module.cpp',
                'src/source_engine_layout.cpp', 'src/source_engine.cpp', 'src/engine_lights.cpp'],
    'def': 'shaderapidx9_portal2.def',
  },
  # The x86 engine side (src/x86_engine.h) and L4D2's own (src/l4d2.h).
  'l4d2': {
    'cpu': 'x86', 'what': 'Left 4 Dead 2', 'args': x86_args + ['-DPROXY_GAME_L4D2'],
    'sources': x86_sources + ['src/x86_engine.cpp', 'src/x86_cull.cpp', 'src/l4d2_lights.cpp',
                              'src/l4d2_infected.cpp'],
    'def': 'shaderapidx9_l4d2.def',
  },
  # Portal 2: the x86 engine side with Portal 2's patterns (src/x86_engine.h)
  # and GMod's projected textures (src/engine_lights.h: env_projectedtexture),
  # the portals as ray portals (src/portal2.h).
  'portal2': {
    'cpu': 'x86', 'what': 'Portal 2', 'args': x86_args + ['-DPROXY_GAME_PORTAL2'],
    'sources': x86_sources + ['src/x86_engine.cpp', 'src/x86_cull.cpp', 'src/engine_lights.cpp',
                              'src/portal2_portals.cpp'],
    'def': 'shaderapidx9_portal2.def',
  },
  # INFRA: Portal 2's engine branch and engine side, without the portals.
  'infra': {
    'cpu': 'x86', 'what': 'INFRA', 'args': x86_args + ['-DPROXY_GAME_INFRA'],
    'sources': x86_sources + ['src/x86_engine.cpp', 'src/x86_cull.cpp', 'src/engine_lights.cpp'],
    'def': 'shaderapidx9_portal2.def',
  },
  # Half-Life 2 RTX: no engine side yet (src/hl2rtx_engine.cpp).
  'hl2rtx': {
    'cpu': 'x86', 'what': 'Half-Life 2 RTX', 'args': x86_args + ['-DPROXY_GAME_HL2RTX'],
    'sources': x86_sources + ['src/hl2rtx_engine.cpp'],
    'def': 'shaderapidx9_hl2rtx.def',
  },
  # Source SDK 2013 Singleplayer (Source SDK Base 2013 Singleplayer, Entropy :
  # Zero 2; src/sdk2013_x32_engine.cpp).
  'sdk2013sp-x32': {
    'cpu': 'x86', 'what': 'Source SDK 2013 Singleplayer x86', 'args': x86_args + ['-DPROXY_GAME_SDK2013SP_X32'],
    'sources': x86_sources + ['src/sdk2013_x32_engine.cpp'],
    'def': 'shaderapidx9_hl2rtx.def',
  },
  # Source SDK 2013 Multiplayer x86 (Source SDK Base 2013 Multiplayer's 32-bit
  # binaries; src/sdk2013_x32_engine.cpp).
  'sdk2013mp-x32': {
    'cpu': 'x86', 'what': 'Source SDK 2013 Multiplayer x86', 'args': x86_args + ['-DPROXY_GAME_SDK2013MP_X32'],
    'sources': x86_sources + ['src/sdk2013_x32_engine.cpp'],
    'def': 'shaderapidx9_hl2rtx.def',
  },
  # Fistful of Frags (src/fof_engine.cpp).
  'fof': {
    'cpu': 'x86', 'what': 'Fistful of Frags', 'args': x86_args + ['-DPROXY_GAME_FOF'],
    'sources': x86_sources + ['src/fof_engine.cpp'],
    'def': 'shaderapidx9_hl2rtx.def',
  },
  # Source Filmmaker: the x86 engine side with its build's patterns
  # (src/x86_engine.h). Its shader API exports CreateInterface alone, as
  # Portal 2's.
  'sfm': {
    'cpu': 'x86', 'what': 'Source Filmmaker', 'args': x86_args + ['-DPROXY_GAME_SFM'],
    'sources': x86_sources + ['src/x86_engine.cpp', 'src/x86_cull.cpp', 'src/engine_lights.cpp'],
    'def': 'shaderapidx9_portal2.def',
  },
}
cross_files = {'x86_64': 'cross/x86_64-w64-mingw32.txt', 'x86': 'cross/i686-w64-mingw32.txt'}
# HL2VR (Half-Life 2: VR Mod, Source SDK 2013 Singleplayer): a stand-in for the
# mod's DXVK, deployed as bin/dxvk_d3d9.dll (src/hl2vr/dxvk_d3d9.cpp).
if game == 'sdk2013sp-x32' or (game == 'all' and cpu == 'x86')
  shared_library('dxvk_d3d9', 'src/hl2vr/dxvk_d3d9.cpp',
    name_prefix: '',
    vs_module_defs: 'src/hl2vr/dxvk_d3d9.def',
    link_args: link_args,
  )
  # Its OpenVR runtime over OpenRemix's OpenXR session through the bridge
  # (src/hl2vr/openvr_api.cpp), deployed as bin/openvr_api.dll.
  shared_library('openvr_api', 'src/hl2vr/openvr_api.cpp',
    include_directories: include_directories('deps/openvr/headers', 'bridge/src'),
    name_prefix: '',
    vs_module_defs: 'src/hl2vr/openvr_api.def',
    link_args: link_args,
  )
endif
proxy_inc = include_directories(remix_inc, sdl_inc, 'deps/xxhash', 'deps/lz4')

if game != 'all'
  variant = variants[game]
  if variant['cpu'] != cpu
    error('the @0@ proxy is a @1@ DLL: configure with @2@'.format(
      variant['what'], variant['cpu'] == 'x86_64' ? '64-bit' : '32-bit', cross_files[variant['cpu']]))
  endif
  cpp_args = common_args + variant['args']
  shared_library('shaderapidx9', common_sources + variant['sources'] + ['src/entry.cpp'],
    include_directories: proxy_inc,
    dependencies: [dxso_dep, bcrypt_dep],
    cpp_args: cpp_args,
    name_prefix: '',
    vs_module_defs: variant['def'],
    link_args: link_args + entry_args,
  )
else
  # Every variant of this architecture in one DLL. Each is compiled as it is
  # alone, into its own namespace (proxy_<variant>, by -Dproxy=), and its C
  # symbols (the entry points, the hooks written in assembly) are given the
  # variant's prefix (tools/rename_variant.py); src/dispatch.cpp holds the
  # DLL's entry points and exports, and hands them to the variant of the game
  # it finds itself in.
  python = find_program('python3')
  nm = find_program('nm')
  objcopy = find_program('objcopy')
  ar = find_program('ar')
  variant_libraries = []
  variant_list = ''
  foreach name, variant : variants
    if variant['cpu'] == cpu
      id = name.underscorify()
      variant_args = common_args + variant['args'] + ['-Dproxy=proxy_' + id]
      library = static_library('proxy_' + id, common_sources + variant['sources'],
        include_directories: proxy_inc,
        dependencies: [dxso_dep],
        c_args: variant_args, cpp_args: variant_args,
        build_by_default: false)
      variant_libraries += custom_target('proxy_' + id + '_renamed',
        input: library.extract_all_objects(recursive: false),
        output: 'proxy_' + id + '_renamed.a',
        command: [python, files('tools/rename_variant.py'), '--prefix', id + '_', '--nm', nm, '--objcopy', objcopy,
                  '--ar', ar, '--out', '@OUTPUT@'] + (cpu == 'x86' ? ['--underscore'] : []) + ['@INPUT@'])
      variant_list += 'V(' + id + ') '
    endif
  endforeach
  variants_h = configure_file(output: 'proxy_variants.h',
    configuration: {'PROXY_VARIANT_LIST': variant_list})
  shared_library('shaderapidx9', 'src/dispatch.cpp', 'src/entry.cpp', variants_h,
    link_whole: variant_libraries,
    dependencies: [dxso_dep, bcrypt_dep],
    cpp_args: common_args,
    name_prefix: '',
    vs_module_defs: cpu == 'x86_64' ? 'shaderapidx9_all_x64.def' : 'shaderapidx9_all_x86.def',
    link_args: link_args + entry_args,
  )
  # The development fixtures below are Garry's Mod's.
  cpp_args = common_args + variants['gmod']['args']
endif

# What the proxy expects of a source-built engine, checked in its DLLs and .pdb
# files without starting it (tools/source_engine_check.cpp).
if game == 'source-engine'
  executable('source-engine-check', 'tools/source_engine_check.cpp', 'src/source_engine_layout.cpp',
    'src/pe_module.cpp',
    cpp_args: cpp_args,
    include_directories: include_directories('src'),
    dependencies: cpp_compiler.find_library('dbghelp'),
    link_args: ['-static', '-static-libgcc', '-static-libstdc++'])
endif

# The branch's BSP replay and host fixtures target the GMod x64 installation.
if game == 'gmod' or (game == 'all' and cpu == 'x86_64')
# What the proxy finds of the engine's code in an installation's DLLs, without
# starting the game (after a game update: tools/gmod_build_check.cpp).
executable('gmod-build-check', 'tools/gmod_build_check.cpp', 'src/gmod_build.cpp', 'src/pe_module.cpp',
  cpp_args: cpp_args,
  include_directories: include_directories('src'),
  link_args: ['-static', '-static-libgcc', '-static-libstdc++'])

material_parameters_test = executable('material-parameters-test', 'tests/material_parameters.cpp',
  include_directories: include_directories('src'),
  link_args: ['-static', '-static-libgcc', '-static-libstdc++'])
test('Material name queries preserve names, misses and layout replacement', material_parameters_test)

bake_charts_test = executable('bsp-bake-charts-test', 'tests/bake_charts.cpp',
  include_directories: include_directories('src'),
  link_args: ['-static', '-static-libgcc', '-static-libstdc++'])
test('BSP surface lightmap chart mapping', bake_charts_test)

refract_material_test = executable('refract-material-test', 'tests/refract_material.cpp', 'src/refract_material.cpp',
  'src/refract_native.cpp',
  include_directories: include_directories('src', remix_inc),
  link_args: ['-static', '-static-libgcc', '-static-libstdc++'])
test('Source Refract proxy binding and passive optical tint', refract_material_test)

bake_materials_test = executable('bsp-bake-materials-test', 'tests/bake_materials.cpp',
  include_directories: include_directories('src'),
  link_args: ['-static', '-static-libgcc', '-static-libstdc++'])
test('BSP bake readiness follows retained material dependencies', bake_materials_test)

source_fs_test = executable('source-fs-test', 'tests/source_fs.cpp', 'src/source_fs.cpp',
  'src/lzma_source.cpp', 'deps/lzma/LzmaDec.c',
  cpp_args: cpp_args,
  include_directories: include_directories('src'),
  link_args: ['-static', '-static-libgcc', '-static-libstdc++'])
test('Source loose and VPK relative model paths', source_fs_test,
  args: [meson.current_build_dir() / 'source-fs-readback'])
test('Source default content roots without optional game mounts', source_fs_test,
  args: [meson.current_build_dir() / 'source-fs-default-readback', 'without-mounts'])

workshop_test = executable('workshop-content-test', 'tests/workshop_content.cpp', 'src/workshop_content.cpp',
  cpp_args: cpp_args, dependencies: bcrypt_dep,
  include_directories: include_directories('src'), link_args: link_args)
test('Workshop archive reads, migration and legacy fallback', workshop_test,
  args: [meson.current_build_dir() / 'workshop-fixtures'])

# A diagnostic map host: reads installed content without injecting into the game.
executable('bsp-replay', 'tools/bsp_replay.cpp', 'tools/replay_settings.cpp', 'tools/replay_timing.cpp', 'tools/probe_receivers.cpp',
  'tools/replay_sky.cpp', 'src/bake_sky_cache.cpp',
  'src/bsp_world.cpp', 'src/refract_material.cpp', 'src/refract_native.cpp', 'src/cubemap_overrides.cpp', 'src/source_fs.cpp', 'src/lzma_source.cpp',
  'src/texture_formats.cpp', 'src/texture_categories.cpp', 'src/pbr_rules.cpp',
  'src/material_shading.cpp', 'src/source_lights.cpp', 'src/styled_lights.cpp', 'deps/lzma/LzmaDec.c',
  include_directories: include_directories('src', remix_inc, 'deps/xxhash'),
  cpp_args: cpp_args,
  dependencies: [meson.get_compiler('cpp').find_library('user32'), bcrypt_dep],
  link_args: ['-static', '-static-libgcc', '-static-libstdc++'])

replay_sky_test = executable('replay-sky-test', 'tests/replay_sky.cpp', 'tools/replay_sky.cpp', 'src/bake_sky_cache.cpp',
  include_directories: include_directories('tools', 'src', remix_inc, 'deps/xxhash'),
  link_args: ['-static', '-static-libgcc', '-static-libstdc++'])
test('Replay sky dome orientation and complete face validation', replay_sky_test)

replay_settings_test = executable('replay-settings-test', 'tests/replay_settings.cpp', 'tools/replay_settings.cpp',
  include_directories: include_directories('tools', remix_inc),
  link_args: ['-static', '-static-libgcc', '-static-libstdc++'])
test('Replay camera settings and Source orientation', replay_settings_test)
replay_timing_test = executable('replay-timing-test', 'tests/replay_timing.cpp', 'tools/replay_timing.cpp',
  include_directories: include_directories('tools', remix_inc),
  link_args: ['-static', '-static-libgcc', '-static-libstdc++'])
test('Replay steady-state GPU timing window', replay_timing_test)
replay_report_test = executable('replay-report-test', 'tests/replay_report.cpp',
  include_directories: include_directories('tools'),
  link_args: ['-static', '-static-libgcc', '-static-libstdc++'])
test('Replay diagnostics require a fresh nonempty response', replay_report_test)

shader_bytecode_test = executable('shader-bytecode-test', 'tests/shader_bytecode.cpp',
  include_directories: include_directories('src'),
  link_args: ['-static', '-static-libgcc', '-static-libstdc++'])
test('Bounded D3D9 shader bytecode capture', shader_bytecode_test)

d3d_method_test = executable('d3d-method-test', 'tests/d3d_method.cpp',
  include_directories: include_directories('src'),
  link_args: ['-static', '-static-libgcc', '-static-libstdc++'])
test('D3D9 resource methods across distinct vtables', d3d_method_test)

diagnostic_module = shared_library('diagnostic-module-fixture', 'tests/diagnostic_module.cpp',
  include_directories: include_directories('src'),
  link_args: ['-static-libgcc', '-static-libstdc++'])
diagnostic_workers_test = executable('diagnostic-workers-test', 'tests/diagnostic_workers.cpp',
  include_directories: include_directories('src'),
  link_args: ['-static', '-static-libgcc', '-static-libstdc++'])
test('Diagnostic workers stop before shutdown and retain hook code across host release',
  diagnostic_workers_test, args: [diagnostic_module.full_path()], depends: diagnostic_module, timeout: 15)

bake_sky_test = executable('bake-sky-test', 'tests/bake_sky.cpp', 'src/bake_sky.cpp', 'src/bake_sky_cache.cpp',
  include_directories: include_directories('src', remix_inc, 'deps/xxhash'),
  link_args: ['-static', '-static-libgcc', '-static-libstdc++'])
test('Map-load bake sky ownership and animation isolation', bake_sky_test)
bake_sky_cache_test = executable('bake-sky-cache-test', 'tests/bake_sky_cache.cpp', 'src/bake_sky_cache.cpp',
  include_directories: include_directories('src', remix_inc, 'deps/xxhash'),
  link_args: ['-static', '-static-libgcc', '-static-libstdc++'])
test('Bake sky capture-noise reuse and cache invalidation', bake_sky_cache_test,
  args: [meson.current_build_dir() / 'bake-sky-cache-fixtures'])
device_window_test = executable('device-window-test', 'tests/device_window.cpp',
  include_directories: include_directories('src'),
  link_args: ['-static', '-static-libgcc', '-static-libstdc++'])
test('Game window ownership across redirected device creation', device_window_test)

remix_ui_test = executable('remix-ui-test', 'tests/remix_ui.cpp', 'src/remix_ui.cpp',
  include_directories: include_directories('src', remix_inc, sdl_inc),
  dependencies: meson.get_compiler('cpp').find_library('user32'),
  cpp_args: cpp_args,
  link_args: ['-static', '-static-libgcc', '-static-libstdc++'])
sdl_test_dll = get_option('sdl_test_dll')
if sdl_test_dll != ''
  test('Runtime shortcut packaged SDL input bridge and native window ownership', remix_ui_test,
    args: [sdl_test_dll])
endif

source_lights_test = executable('source-lights-test', 'tests/source_lights.cpp', 'src/source_lights.cpp',
  include_directories: include_directories('src', remix_inc),
  link_args: ['-static', '-static-libgcc', '-static-libstdc++'])
test('Source emitter intensity, angular falloff and ABI', source_lights_test)
styled_lights_test = executable('styled-lights-test', 'tests/styled_lights.cpp',
  'src/source_lights.cpp', 'src/styled_lights.cpp',
  include_directories: include_directories('src', remix_inc),
  link_args: ['-static', '-static-libgcc', '-static-libstdc++'])
test('Styled light immutable capture and live identity', styled_lights_test)
physics_effects_test = executable('physics-effects-test', 'tests/physics_effects.cpp', 'src/physics_effects.cpp',
  include_directories: include_directories('src'),
  link_args: ['-static', '-static-libgcc', '-static-libstdc++'])
test('Explosion detection from dlights and explosion sprites', physics_effects_test)

cubemap_overrides_test = executable('cubemap-overrides-test', 'tests/cubemap_overrides.cpp', 'src/cubemap_overrides.cpp',
  include_directories: include_directories('src', remix_inc), dependencies: bcrypt_dep,
  link_args: ['-static', '-static-libgcc', '-static-libstdc++'])
test('Cubemap authoring sidecar fingerprint and live publication', cubemap_overrides_test,
  args: [meson.current_build_dir() / 'cubemap-overrides-readback'])

cubemap_receivers_test = executable('cubemap-receivers-test', 'tests/cubemap_receivers.cpp',
  include_directories: include_directories('src', remix_inc),
  link_args: ['-static', '-static-libgcc', '-static-libstdc++'])
test('Explicit BSP material capture names and authored identity matching', cubemap_receivers_test)

sky_mesh_clip_test = executable('sky-mesh-clip-test', 'tests/sky_mesh_clip.cpp',
  include_directories: include_directories('src', remix_inc),
  link_args: ['-static', '-static-libgcc', '-static-libstdc++'])
test('Placed sky meshes preserve clipped geometry and replacement coordinates', sky_mesh_clip_test)

endif # GMod-only development fixtures
