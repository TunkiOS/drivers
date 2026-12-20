# Evaluated at the end of Mesa's meson.build so the driver, NIR and compiler
# use the same internal headers, generated files and configuration.
if meson.project_version() != '26.1.6' or not with_gallium_iris
  error('The native Metal target requires Mesa 26.1.6 with Iris')
endif
metal_includes = [inc_include, inc_src, inc_gallium, inc_gallium_aux, inc_gallium_drivers,
                  inc_gallium_winsys, inc_util, include_directories('include')]
metal_libs = [libgallium, libws_null]
metal_deps = [dep_libdrm, dep_llvm, dep_thread, idep_xmlconfig, idep_mesautil, idep_nir, driver_iris]
metal_sources = files('Provider.cpp', 'Air.cpp', 'Screen.c')
metal_opts = ['-std=c++20', '-fexceptions']
shared_library('TKPMetalNative', metal_sources,
  include_directories: metal_includes,
  dependencies: metal_deps, link_with: metal_libs,
  cpp_args: metal_opts, install: true, name_suffix: libname_suffix)
if with_gallium_softpipe
  shared_library('TKPMetalTest', metal_sources,
    include_directories: metal_includes,
    dependencies: metal_deps + [driver_swrast], link_with: metal_libs,
    c_args: ['-DTKP_TEST_SOFTPIPE'], cpp_args: metal_opts + ['-DTKP_TEST_SOFTPIPE'], install: false)
endif
