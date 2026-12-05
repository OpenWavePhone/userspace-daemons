import json
import sys

import gi
gi.require_version('Gio', '2.0')
from gi.repository import Gio, GLib

XML = '''<node><interface name="org.openwave.Applications1">
<method name="ListApplications"><arg type="aa{sv}" direction="out"/></method>
<method name="Launch"><arg type="s" direction="in"/><arg type="as" direction="in"/><arg type="u" direction="out"/></method>
<method name="Terminate"><arg type="s" direction="in"/></method>
</interface></node>'''
record = open(sys.argv[2], 'a')
apps = [{'appId': GLib.Variant('s', 'com.openwave.files'), 'name': GLib.Variant('s', 'Files'),
         'pid': GLib.Variant('u', 4242), 'launchable': GLib.Variant('b', True)},
        {'appId': GLib.Variant('s', 'com.openwave.settings'), 'name': GLib.Variant('s', 'Settings'),
         'pid': GLib.Variant('u', 0), 'launchable': GLib.Variant('b', True)},
        {'appId': GLib.Variant('s', 'com.openwave.shell'), 'name': GLib.Variant('s', 'Shell'),
         'pid': GLib.Variant('u', 7), 'launchable': GLib.Variant('b', False)}]


def call(connection, sender, path, interface, member, parameters, invocation):
    record.write(json.dumps({'member': member, 'parameters': parameters.unpack()}) + '\n')
    record.flush()
    if member == 'ListApplications':
        invocation.return_value(GLib.Variant('(aa{sv})', (apps,)))
    elif parameters.unpack()[0] == 'com.example.denied':
        invocation.return_dbus_error('org.openwave.Applications.Error', 'Application is not installed')
    elif member == 'Launch':
        invocation.return_value(GLib.Variant('(u)', (0,)))
    else:
        invocation.return_value(None)


connection = Gio.DBusConnection.new_for_address_sync(
    sys.argv[1], Gio.DBusConnectionFlags.AUTHENTICATION_CLIENT | Gio.DBusConnectionFlags.MESSAGE_BUS_CONNECTION, None, None)
connection.register_object('/org/openwave/Applications', Gio.DBusNodeInfo.new_for_xml(XML).interfaces[0], call, None, None)
Gio.bus_own_name_on_connection(connection, 'org.openwave.Applications', Gio.BusNameOwnerFlags.NONE,
                               lambda *a: print('ready', flush=True), None)
GLib.MainLoop().run()
