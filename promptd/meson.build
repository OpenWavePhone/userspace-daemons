project('openwave-promptd', 'c',
        version: '1.0.0',
        default_options: ['c_std=gnu11', 'warning_level=2', 'b_pie=false'])

servicedir = get_option('servicesdir') / 'com.openwave.promptd'
cc = meson.get_compiler('c')

glib = [dependency('glib-2.0'), dependency('gio-2.0'), dependency('gobject-2.0')]
identity = cc.find_library('openwave-identity')
xml = cc.find_library('openwave-xml')

executable('promptd', 'main.c',
    c_args: ['-fPIC', '-DNDEBUG'],
    link_args: ['-Wl,-rpath,/usr/lib64:/usr/lib'],
    dependencies: [glib, identity, xml],
    install: true,
    install_dir: servicedir / 'bin')

install_data('com.openwave.promptd.service', install_dir: get_option('userunitdir'))
install_data('com.openwave.promptd.preset',
             install_dir: get_option('userpresetdir'),
             rename: '50-com.openwave.promptd.preset')
install_data('../../../config/dbus/org.openwave.Prompt.service',
             install_dir: get_option('datadir') / 'dbus-1/services')
