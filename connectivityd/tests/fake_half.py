#!/usr/bin/env python3
import json
import os
from pathlib import Path
import sys

from gi.repository import Gio, GLib

NAME = 'com.openwave.half'
PATH = '/com/openwave/half'
INTERFACE = NAME + '1'
DEVICE = 'modem:ril_0'

INTROSPECTION = '''<node>
  <interface name="com.openwave.half1">
    <method name="Negotiate">
      <arg type="u" direction="in"/><arg type="u" direction="in"/>
      <arg type="u" direction="out"/><arg type="u" direction="out"/>
    </method>
    <method name="Subscribe"/>
    <method name="Unsubscribe"/>
    <method name="ListDevices"><arg type="s" direction="in"/><arg type="aa{sv}" direction="out"/></method>
    <method name="Control">
      <arg type="s" direction="in"/><arg type="s" direction="in"/><arg type="a{sv}" direction="in"/>
      <arg type="aa{sv}" direction="out"/>
    </method>
  </interface>
</node>'''

state = {'present': True, 'sim': True, 'signal': 80, 'carrier': 'Binder Network', 'sim_carrier': 'Binder SIM',
         'numbers': ['+15550000000'], 'status': 'registered', 'online': True, 'refuse': False,
         'data': 'no_access_point', 'data_refuse': False, 'roaming': False, 'link': {}, 'changes': 0,
         'access_point': {'name': '', 'user': '', 'password': '', 'protocol': ''}}
calls = []
subscribers = set()


def device():
    online = state['online']
    registered = online and state['status'] in ('registered', 'roaming')
    registration = 'unknown' if not online else {'registered': 'home'}.get(state['status'], state['status'])
    values = {
        'id': GLib.Variant('s', DEVICE),
        'subsystem': GLib.Variant('s', 'modem'),
        'radio': GLib.Variant('b', online),
        'sim': GLib.Variant('s', 'ready' if state['sim'] else 'absent'),
        'registration': GLib.Variant('s', registration),
        'operator': GLib.Variant('s', state['carrier'] if registered else ''),
        'provider': GLib.Variant('s', state['sim_carrier'] if state['sim'] else ''),
    }
    if registered:
        values['strength'] = GLib.Variant('x', state['signal'])
    values['data'] = GLib.Variant('s', state['data'])
    values['data_changes'] = GLib.Variant('x', state['changes'])
    return values


def data_settings():
    values = {'roaming': GLib.Variant('b', state['roaming'])}
    for key in ('name', 'user', 'protocol'):
        values[key] = GLib.Variant('s', state['access_point'][key])
    if state['data'] == 'on':
        for key, value in state['link'].items():
            values[key] = GLib.Variant('x' if isinstance(value, int) else 's', value)
    return values


def data_request(operation, arguments):
    if operation == 'connect_data':
        calls.append('connect')
        if not state['data_refuse']:
            state['data'] = 'on'
    elif operation == 'set_data_roaming':
        calls.append('roaming ' + ('on' if arguments['on'] else 'off'))
        state['roaming'] = arguments['on']
    elif operation == 'set_access_point':
        calls.append('access point ' + ' '.join(arguments[key] for key in ('name', 'user', 'password', 'protocol')))
        state['access_point'] = arguments
        state['data'] = 'ready'
    else:
        calls.append('data ' + ('on' if arguments['on'] else 'off'))
        state['data'] = 'off' if not arguments['on'] else 'ready' if state['access_point']['name'] else 'no_access_point'
    state['changes'] += 1


def number():
    if not state['sim']:
        return ''
    return next((value.strip() for value in state['numbers'] if value.strip()), '')


def announce(connection, signal='DeviceChanged'):
    for name in subscribers:
        connection.emit_signal(name, PATH, INTERFACE, signal, GLib.Variant('(a{sv})', (device(),)))


def method(connection, sender, path, interface, name, parameters, invocation):
    if name == 'Negotiate':
        invocation.return_value(GLib.Variant('(uu)', (1, 1)))
    elif name == 'Subscribe':
        subscribers.add(sender)
        invocation.return_value(None)
    elif name == 'Unsubscribe':
        subscribers.discard(sender)
        invocation.return_value(None)
    elif name == 'ListDevices':
        wanted = parameters.unpack()[0]
        devices = [device()] if state['present'] and wanted in ('', 'modem') else []
        invocation.return_value(GLib.Variant('(aa{sv})', (devices,)))
    else:
        identifier, operation, arguments = parameters.unpack()
        if identifier != DEVICE or not state['present']:
            invocation.return_dbus_error(NAME + '.Error.NotFound', 'no such device')
        elif operation == 'subscriber_number':
            invocation.return_value(GLib.Variant('(aa{sv})', ([{'number': GLib.Variant('s', number())}],)))
        elif operation == 'data_settings':
            invocation.return_value(GLib.Variant('(aa{sv})', ([data_settings()],)))
        elif operation in ('set_data', 'set_data_roaming', 'set_access_point', 'connect_data'):
            data_request(operation, arguments)
            invocation.return_value(GLib.Variant('(aa{sv})', ([],)))
            announce(connection)
        else:
            calls.append('radio ' + ('on' if arguments['on'] else 'off'))
            invocation.return_value(GLib.Variant('(aa{sv})', ([],)))
            if not state['refuse'] and state['online'] != arguments['on']:
                state['online'] = arguments['on']
                announce(connection)


def command(source, condition, connection):
    line = source.readline()
    if not line:
        return False
    values = json.loads(line)
    if values.pop('report', False):
        print(json.dumps(calls), flush=True)
        return True
    was_present = state['present']
    previous = device()
    state.update(values)
    state['changes'] += 1
    if state['present'] and not was_present:
        announce(connection, 'DeviceAdded')
    elif was_present and not state['present']:
        for name in subscribers:
            connection.emit_signal(name, PATH, INTERFACE, 'DeviceRemoved', GLib.Variant('(a{sv})', (previous,)))
    else:
        announce(connection)
    connection.flush_sync(None)
    print('ok', flush=True)
    return True


def main():
    if len(sys.argv) > 1:
        state.update(json.loads(sys.argv[1]))
    address = os.environ.get('DBUS_SYSTEM_BUS_ADDRESS', 'unix:path=/run/dbus/system_bus_socket')
    connection = Gio.DBusConnection.new_for_address_sync(
        address, Gio.DBusConnectionFlags.AUTHENTICATION_CLIENT
        | Gio.DBusConnectionFlags.MESSAGE_BUS_CONNECTION, None, None)
    started = Path('/proc/self/stat').read_text().rsplit(')', 1)[1].split()[19]
    for filename, content in (('half.pid', f'{os.getpid()}\n'),
                              ('half.pid.identity', f'{os.getpid()} 0 {started}\n')):
        record = Path('/run/openwave') / filename
        record.write_text(content)
        record.chmod(0o644)
    node = Gio.DBusNodeInfo.new_for_xml(INTROSPECTION)
    connection.register_object(PATH, node.interfaces[0], method, None, None)
    loop = GLib.MainLoop()
    Gio.bus_own_name_on_connection(connection, NAME, Gio.BusNameOwnerFlags.NONE,
                                   lambda *_: print('ready', flush=True), lambda *_: loop.quit())
    GLib.io_add_watch(sys.stdin, GLib.PRIORITY_DEFAULT, GLib.IOCondition.IN | GLib.IOCondition.HUP,
                      command, connection)
    loop.run()


if __name__ == '__main__':
    main()
