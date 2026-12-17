# stillo-monitor on its own. The same folders also build inside the Stillo desktop tree, whose meson.build picks
# them up when they are present (see stillo-linux/tools/assemble-tree).
project('stillo-monitor', 'c', version: '0.1.0', meson_version: '>=1.3',
        default_options: ['c_std=c17', 'warning_level=2'])
subdir('src/motion')
subdir('src/monitor')
