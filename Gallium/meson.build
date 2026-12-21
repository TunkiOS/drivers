# Evaluated at the end of Mesa's meson.build so the driver, NIR and compiler
# use the same internal headers, generated files and configuration.
# CMake links the selected driver's Screen.c beside these files.
if meson.project_version() != '26.1.6'
  error('The native Metal target requires PureDarwin Mesa 26.1.6')
endif
if with_gallium_iris and not with_gallium_freedreno
  metal_driver = driver_iris
elif with_gallium_freedreno and not with_gallium_iris
  metal_driver = driver_freedreno
else
  error('Build the native Metal target with exactly one of Iris and Freedreno')
endif
metal_includes = [inc_include, inc_src, inc_gallium, inc_gallium_aux, inc_gallium_drivers,
                  inc_gallium_winsys, inc_util, include_directories('include')]
metal_libs = [libgallium, libws_null]
metal_deps = [dep_libdrm, dep_llvm, dep_thread, idep_xmlconfig, idep_mesautil, idep_nir]
metal_sources = files('Provider.cpp', 'Air.cpp')
metal_opts = ['-std=c++20', '-fexceptions']
shared_library('TKPMetalNative', metal_sources, files('Screen.c'),
  include_directories: metal_includes,
  dependencies: metal_deps + [metal_driver], link_with: metal_libs,
  cpp_args: metal_opts, install: true, name_suffix: libname_suffix)
if with_gallium_softpipe
  shared_library('TKPMetalTest', metal_sources, files('Software.c'),
    include_directories: metal_includes,
    dependencies: metal_deps + [driver_swrast], link_with: metal_libs,
    cpp_args: metal_opts + ['-DTKP_TEST_SOFTPIPE'], install: false)
endif
# The upstream no-op shim has no Adreno 308. CMake writes a copy with one.
if fs.exists('freedreno_a308_noop.c') and with_tools.contains('drm-shim')
  shared_library('freedreno_a308_noop_drm_shim', 'freedreno_a308_noop.c',
    include_directories: [inc_include, inc_src],
    dependencies: dep_drm_shim, gnu_symbol_visibility: 'hidden', install: false)
endif
