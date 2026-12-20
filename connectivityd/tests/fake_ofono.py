#!/usr/bin/env python3
import json
import os
import sys

from gi.repository import Gio, GLib

NAME = 'org.ofono'
MODEM_PATH = '/ril_0'
MANAGER = NAME + '.Manager'
MODEM = NAME + '.Modem'
SIM = NAME + '.SimManager'
NETWORK = NAME + '.NetworkRegistration'

INTROSPECTION = '''<node>
  <interface name="org.ofono.Manager">
    <method name="GetModems">
      <arg type="a(oa{sv})" direction="out"/>
    </method>
  </interface>
  <interface name="org.ofono.Modem">
    <method name="SetProperty">
      <arg type="s" direction="in"/>
      <arg type="v" direction="in"/>
    </method>
  </interface>
  <interface name="org.ofono.SimManager">
    <method name="GetProperties">
      <arg type="a{sv}" direction="out"/>
    </method>
  </interface>
  <interface name="org.ofono.NetworkRegistration">
    <method name="GetProperties">
      <arg type="a{sv}" direction="out"/>
    </method>
  </interface>
</node>'''

state = {'present': True, 'sim': True, 'signal': 80, 'carrier': 'Binder Network', 'sim_carrier': 'Binder SIM',
         'numbers': ['+15550000000'], 'status': 'registered', 'powered': True, 'online': True, 'refuse': False}
calls = []


def modem_properties():
    interfaces = [SIM]
    if state['online']:
        interfaces.append(NETWORK)
    return {
        'Powered': GLib.Variant('b', state['powered']),
        'Online': GLib.Variant('b', state['online']),
        'Interfaces': GLib.Variant('as', interfaces),
    }


def sim_properties():
    values = {'Present': GLib.Variant('b', state['sim'])}
    if state['sim']:
        values['ServiceProviderName'] = GLib.Variant('s', state['sim_carrier'])
        values['SubscriberNumbers'] = GLib.Variant('as', state['numbers'])
    return values


def network_properties():
    return {
        'Status': GLib.Variant('s', state['status']),
        'Name': GLib.Variant('s', state['carrier']),
        'Strength': GLib.Variant('y', state['signal']),
    }


def manager(connection, sender, path, interface, name, parameters, invocation):
    modems = [(MODEM_PATH, modem_properties())] if state['present'] else []
    invocation.return_value(GLib.Variant('(a(oa{sv}))', (modems,)))


def sim(connection, sender, path, interface, name, parameters, invocation):
    invocation.return_value(GLib.Variant('(a{sv})', (sim_properties(),)))


def network(connection, sender, path, interface, name, parameters, invocation):
    invocation.return_value(GLib.Variant('(a{sv})', (network_properties(),)))


def announce(connection):
    for name, values in ((MODEM, modem_properties()), (SIM, sim_properties()), (NETWORK, network_properties())):
        for key, value in values.items():
            connection.emit_signal(None, MODEM_PATH, name, 'PropertyChanged', GLib.Variant('(sv)', (key, value)))


def switch(connection, sender, path, interface, name, parameters, invocation):
    key, value = parameters.unpack()
    calls.append(f'{key.lower()} {"on" if value else "off"}')
    if state['refuse']:
        invocation.return_dbus_error(NAME + '.Error.Failed', 'refused')
    else:
        state[key.lower()] = value
        invocation.return_value(None)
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
    state.update(values)
    if state['present'] and not was_present:
        connection.emit_signal(None, '/', MANAGER, 'ModemAdded',
                               GLib.Variant('(oa{sv})', (MODEM_PATH, modem_properties())))
    elif was_present and not state['present']:
        connection.emit_signal(None, '/', MANAGER, 'ModemRemoved', GLib.Variant('(o)', (MODEM_PATH,)))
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
    node = Gio.DBusNodeInfo.new_for_xml(INTROSPECTION)
    connection.register_object('/', node.interfaces[0], manager, None, None)
    connection.register_object(MODEM_PATH, node.interfaces[1], switch, None, None)
    connection.register_object(MODEM_PATH, node.interfaces[2], sim, None, None)
    connection.register_object(MODEM_PATH, node.interfaces[3], network, None, None)
    loop = GLib.MainLoop()
    Gio.bus_own_name_on_connection(connection, NAME, Gio.BusNameOwnerFlags.NONE,
                                   lambda *_: print('ready', flush=True), lambda *_: loop.quit())
    GLib.io_add_watch(sys.stdin, GLib.PRIORITY_DEFAULT, GLib.IOCondition.IN | GLib.IOCondition.HUP,
                      command, connection)
    loop.run()


if __name__ == '__main__':
    main()
