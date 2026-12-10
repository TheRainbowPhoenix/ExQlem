# Build with the same compiler, cache, flags and platform support as QEMU.
# Dynamic TCG plugins are not available in the WebAssembly build.
if not have_system or not get_option('plugins') or host_os not in ['linux', 'windows']
  subdir_done()
endif

spu_sources = files('native_core.c', 'spu_dma.c')
spu_plugin_sources = spu_sources + files('spu_plugin.c')
spu_plugin_links = []
spu_plugin_link_deps = []
if host_os == 'windows'
  spu_plugin_sources += files('../../contrib/plugins/win32_linker.c')
  spu_plugin_links = win32_qemu_plugin_api_link_flags
  spu_plugin_link_deps = [win32_qemu_plugin_api_lib]
endif

spu_plugin = shared_module('spu_plugin', spu_plugin_sources,
                           name_prefix: '',
                           include_directories: '../../include/qemu',
                           dependencies: [glib, threads],
                           link_args: spu_plugin_links,
                           link_depends: spu_plugin_link_deps,
                           install: true,
                           install_dir: get_option('bindir'))
plugin_modules += [spu_plugin]

# The standalone core is used by the ROM-free differential tests and tools.
shared_library('native_core', spu_sources,
               name_prefix: '',
               install: true,
               install_dir: get_option('bindir'))
executable('spu-run', files('tools/spu_run.c') + spu_sources,
           include_directories: '.',
           install: true)
