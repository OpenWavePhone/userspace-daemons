#!/usr/bin/env python3
import json
import os
import sys

from gi.repository import Gio, GLib

NAME = 'org.freedesktop.ModemManager1'
ROOT = '/org/freedesktop/ModemManager1'
MODEM_PATH = ROOT + '/Modem/0'
SIM_PATH = ROOT + '/SIM/0'
MODEM = NAME + '.Modem'
NETWORK = NAME + '.Modem.Modem3gpp'

INTROSPECTION = '''<node>
  <interface name="org.freedesktop.DBus.ObjectManager">
    <method name="GetManagedObjects">
      <arg type="a{oa{sa{sv}}}" direction="out"/>
    </method>
  </interface>
  <interface name="org.freedesktop.ModemManager1.Modem">
    <method name="Enable">
      <arg type="b" direction="in"/>
    </method>
    <method name="SetPowerState">
      <arg type="u" direction="in"/>
    </method>
  </interface>
  <interface name="org.freedesktop.ModemManager1.Sim">
    <property name="OperatorName" type="s" access="read"/>
  </interface>
</node>'''

state = {'present': True, 'sim': True, 'signal': 67, 'carrier': 'OpenWave Test', 'sim_carrier': 'SIM Carrier',
         'numbers': ['+10000000000'], 'state': 8, 'refuse': False, 'power': 3, 'low_power': True}
calls = []


def modem_properties():
    return {
        'State': GLib.Variant('i', state['state']),
        'PowerState': GLib.Variant('u', state['power']),
        'SignalQuality': GLib.Variant('(ub)', (state['signal'], True)),
        'Sim': GLib.Variant('o', SIM_PATH if state['sim'] else '/'),
        'OwnNumbers': GLib.Variant('as', state['numbers']),
    }


def network_properties():
    return {'OperatorName': GLib.Variant('s', state['carrier'])}


def interfaces():
    return {MODEM: modem_properties(), NETWORK: network_properties()}


def method(connection, sender, path, interface, name, parameters, invocation):
    objects = {MODEM_PATH: interfaces()} if state['present'] else {}
    invocation.return_value(GLib.Variant('(a{oa{sa{sv}}})', (objects,)))


def sim_property(connection, sender, path, interface, name):
    return GLib.Variant('s', state['sim_carrier'])


def announce(connection):
    for name, values in interfaces().items():
        connection.emit_signal(None, MODEM_PATH, 'org.freedesktop.DBus.Properties', 'PropertiesChanged',
                               GLib.Variant('(sa{sv}as)', (name, values, [])))


def switch(connection, sender, path, interface, name, parameters, invocation):
    wanted = parameters.unpack()[0]
    calls.append(('enable' if wanted else 'disable') if name == 'Enable' else f'power {wanted}')
    if state['refuse']:
        invocation.return_dbus_error(NAME + '.Error.Core.Failed', 'refused')
    elif name == 'SetPowerState' and not state['low_power']:
        invocation.return_dbus_error(NAME + '.Error.Core.Unsupported', 'unsupported')
    else:
        if name == 'SetPowerState':
            state.update(power=wanted, state=3)
        elif wanted:
            state.update(power=3, state=8)
        else:
            state['state'] = 3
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
        connection.emit_signal(None, ROOT, 'org.freedesktop.DBus.ObjectManager', 'InterfacesAdded',
                               GLib.Variant('(oa{sa{sv}})', (MODEM_PATH, interfaces())))
    elif was_present and not state['present']:
        connection.emit_signal(None, ROOT, 'org.freedesktop.DBus.ObjectManager', 'InterfacesRemoved',
                               GLib.Variant('(oas)', (MODEM_PATH, [MODEM, NETWORK])))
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
    connection.register_object(ROOT, node.interfaces[0], method, None, None)
    connection.register_object(MODEM_PATH, node.interfaces[1], switch, None, None)
    connection.register_object(SIM_PATH, node.interfaces[2], None, sim_property, None)
    loop = GLib.MainLoop()
    Gio.bus_own_name_on_connection(connection, NAME, Gio.BusNameOwnerFlags.NONE,
                                   lambda *_: print('ready', flush=True), lambda *_: loop.quit())
    GLib.io_add_watch(sys.stdin, GLib.PRIORITY_DEFAULT, GLib.IOCondition.IN | GLib.IOCondition.HUP,
                      command, connection)
    loop.run()


if __name__ == '__main__':
    main()
