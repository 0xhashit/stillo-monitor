# Stillo System Monitor ships as its own package (stillo-monitor); see packaging/arch/PKGBUILD.
executable('stillo-monitor',
  ['main.c', 'window.c', 'sample.c', 'gpu.c', 'graph.c', 'format.c'],
  c_args: ['-DFG_ANIMATE_DYNAMIC'],
  dependencies: [motion_dep, dependency('gio-unix-2.0'),
                 meson.get_compiler('c').find_library('m', required: false),
                 meson.get_compiler('c').find_library('dl', required: false)],
  install: true)
install_data('org.stillo.Monitor.desktop', install_dir: get_option('datadir') / 'applications')
install_data('org.stillo.Monitor.svg', install_dir: get_option('datadir') / 'icons/hicolor/scalable/apps')
install_data('org.stillo.monitor.gschema.xml', install_dir: get_option('datadir') / 'glib-2.0' / 'schemas')
sample_test = executable('test-monitor-sample', ['sample-test.c', 'sample.c', 'gpu.c', 'format.c'],
  dependencies: [dependency('gtk+-3.0'), meson.get_compiler('c').find_library('dl', required: false)],
  build_by_default: false)
test('system monitor: /proc parsing, sizes, a live sample', sample_test)
