# SPDX-License-Identifier: MIT
if host_machine.system() == 'darwin'
  lib_mali_metal_transport = static_library(
    'mali-metal-transport',
    ['PanfrostConnection.c', 'PanfrostDrm.c', 'PanfrostDarwin.c'],
    include_directories : [inc_include, inc_src],
    dependencies : [dep_libdrm],
    c_args : ['-DPANFROST_DARWIN_IMPLEMENTATION'],
    gnu_symbol_visibility : 'hidden',
    build_by_default : false,
  )
endif

lib_mali_metal_gallium = static_library(
  'mali-metal-gallium',
  ['air_metal.c', 'pvrtc.cpp'],
  include_directories : [
    inc_include, inc_src, inc_gallium, inc_gallium_aux,
    include_directories('../../../compiler/air'),
    include_directories('../../drivers'),
    include_directories('../../winsys/sw'),
  ],
  dependencies : [idep_air, idep_nir, idep_mesautil, dep_libdrm],
  c_args : ['-DGALLIUM_PANFROST'],
  extra_files : files('air_metal_heap.c.inc'),
  gnu_symbol_visibility : 'hidden',
  build_by_default : false,
)

if host_machine.system() == 'linux' and with_tests and with_tools.contains('drm-shim')
  quartzcore_midgard_fixture = executable(
    'quartzcore-midgard-fixture',
    'quartzcore_midgard_test.c',
    include_directories : [inc_include, inc_src, include_directories('../../../compiler/air')],
    link_with : [lib_mali_metal_gallium, libgallium, libgalliumvl_stub, libws_null],
    dependencies : [driver_panfrost, idep_air, idep_nir, idep_mesautil, idep_xmlconfig, dep_expat, dep_thread, dep_m, dep_libdrm],
    link_language : 'cpp',
    install : false,
  )
  test(
    'quartzcore_midgard',
    prog_python,
    args : [files('quartzcore_midgard_test.py'), quartzcore_midgard_fixture,
            libpanfrost_noop_drm_shim],
    timeout : 120,
  )
endif

if host_machine.system() == 'darwin' and get_option('metal-runtime-frameworks') != ''
  mali_metal_runtime = declare_dependency(
    link_with : [lib_mali_metal_gallium, lib_mali_metal_transport, libgallium, libgalliumvl_stub, libws_null],
    dependencies : [driver_panfrost, idep_air, idep_nir, idep_mesautil, idep_xmlconfig, dep_expat, dep_thread, dep_m],
    link_args : ['-F' + get_option('metal-runtime-frameworks'), '-framework', 'CoreFoundation',
                 '-framework', 'IOKit', '-Wl,-dead_strip', '-Wl,-undefined,error'],
  )

  air2nir_gpu = executable(
    'air2nir-gpu',
    meson.project_source_root() / 'src/compiler/air/air2nir.c',
    include_directories : [inc_include, inc_src, include_directories('.')],
    c_args : ['-DAIR_PANFROST_RUNTIME'],
    dependencies : [mali_metal_runtime],
    link_language : 'cpp',
    build_by_default : false,
    install : false,
  )

  mali_metal_plugin = shared_module(
    'MaliMetal',
    'chlorophyll_plugin.m',
    extra_files : files('bgmtl_heap.m', 'bgmtl_events.h', 'bgmtl_events.m', 'bgmtl_arguments.m', 'bgmtl_reflection.m', 'bgmtl_pipeline_library.m'),
    name_prefix : '',
    name_suffix : 'so',
    include_directories : [include_directories(get_option('metal-sdk-headers')),
                           include_directories('../../../compiler/air')],
    objc_args : ['-fno-objc-arc', '-fblocks'],
    link_args : [
      '-F' + get_option('metal-runtime-frameworks'),
      '-framework', 'Foundation', '-framework', 'Metal',
      '-framework', 'IOSurface',
      '-framework', 'IOKit',
      '-framework', 'CoreFoundation', '-lobjc', '-Wl,-dead_strip', '-Wl,-undefined,error',
    ],
    dependencies : [mali_metal_runtime],
    gnu_symbol_visibility : 'default',
    build_by_default : false,
    install : false,
  )
endif
