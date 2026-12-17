project('vilewm', 'c', version: '0.1.0', default_options: ['c_std=c11', 'warning_level=3'])
wlr = dependency('wlroots-0.20')
if wlr.get_variable(pkgconfig: 'have_xwayland', default_value: 'false') != 'true'
  error('VileWM requires wlroots built with Xwayland support')
endif
wayland = dependency('wayland-server')
protocols = dependency('wayland-protocols')
scanner = find_program('wayland-scanner')
xdg = custom_target('xdg-shell header',
  input: protocols.get_variable(pkgconfig: 'pkgdatadir') / 'stable/xdg-shell/xdg-shell.xml',
  output: 'xdg-shell-protocol.h',
  command: [scanner, 'server-header', '@INPUT@', '@OUTPUT@'])
layer_shell = custom_target('layer shell header',
  input: 'protocols/wlr-layer-shell-unstable-v1.xml',
  output: 'wlr-layer-shell-unstable-v1-protocol.h',
  command: [scanner, 'server-header', '@INPUT@', '@OUTPUT@'])
executable('vilewm', ['src/main.c', 'src/output.c', 'src/capture.c', 'src/animation.c', 'src/layout.c', 'src/input.c', 'src/overview.c', 'src/effects.c', 'src/config.c', 'src/transparency.c', 'src/workspace.c', 'src/columns.c', 'src/layer.c', 'src/ipc.c', 'src/decoration.c', xdg, layer_shell],
  c_args: ['-DWLR_USE_UNSTABLE', '-D_POSIX_C_SOURCE=200809L'],
  dependencies: [wlr, wayland, dependency('xkbcommon'), dependency('pixman-1'),
    dependency('libinput'), dependency('libdrm'), dependency('pangocairo'), dependency('json-c'), dependency('egl'), dependency('glesv2'), meson.get_compiler('c').find_library('m')],
  install: true)

install_data('config/vilewm-portals.conf', install_dir: get_option('datadir') / 'xdg-desktop-portal')
install_data('config/vilewm-session.target', install_dir: get_option('libdir') / 'systemd/user')
install_data('vilewm-update', install_dir: get_option('bindir'), install_mode: 'rwxr-xr-x')
