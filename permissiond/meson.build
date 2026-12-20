project('openwave-permissiond', ['c', 'cpp'],
        version: '1.0.0',
        default_options: ['cpp_std=c++20', 'warning_level=2', 'b_pie=false'])

servicesdir = get_option('servicesdir')
servicedir = servicesdir / 'com.openwave.permissiond'
unitdir = get_option('unitdir')
cpp = meson.get_compiler('cpp')

qt_core = dependency('Qt6Core')
glib = [dependency('glib-2.0'), dependency('gio-2.0'), dependency('gobject-2.0')]
identity = cpp.find_library('openwave-identity')
xml = cpp.find_library('openwave-xml')

permissiond = executable('permissiond',
    ['main.cpp', 'PermissionService.cpp', 'PolicyStore.cpp',
     'LifecycleBridge.cpp', 'PermissionRegistry.cpp', 'PermissionExtensions.cpp'],
    cpp_args: ['-fPIC', '-DQT_NO_DEBUG'],
    link_args: ['-Wl,-rpath,/usr/lib64:/usr/lib'],
    dependencies: [qt_core, glib, identity, xml],
    install: true,
    install_dir: servicedir / 'bin')

install_data('com.openwave.permissiond.service', install_dir: unitdir)
install_data('overlay.display.json', install_dir: get_option('sysconfdir') / 'openwave/permissions.d')
install_data('com.openwave.permissiond.preset',
             install_dir: get_option('presetdir'),
             rename: '50-com.openwave.permissiond.preset')
install_data('com.openwave.permissiond.tmpfiles',
             install_dir: get_option('tmpfilesdir'),
             rename: 'com.openwave.permissiond.conf')
install_data('../../../config/dbus/org.openwave.Permissions.conf',
             install_dir: get_option('datadir') / 'dbus-1/system.d')
