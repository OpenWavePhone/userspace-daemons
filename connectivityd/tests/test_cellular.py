#!/usr/bin/env python3
import json
import os
from pathlib import Path
import select
import shutil
import subprocess
import sys
import tempfile
import time
import unittest

SOURCE = Path(__file__).resolve().parents[1]
REPOSITORY = SOURCE.parents[2]
TRIPLE = os.environ.get('OPENWAVE_TARGET_TRIPLE', 'x86_64-unknown-openwave')
ROOTFS = Path(os.environ.get('OPENWAVE_ROOTFS', REPOSITORY / 'rootfs'))
BUILD = Path(os.environ.get('CONNECTIVITY_BUILD', REPOSITORY / 'out' / f'daemons-{TRIPLE}' / 'connectivityd'))
OCEAN = 1000
APPLICATION = 1001
# A NetworkManager of this machine, for a machine that cannot run the one in the root file system.
NETWORK_MANAGER = os.environ.get('CONNECTIVITY_NETWORK_MANAGER')
LINK = {'interface': 'mobile0', 'address': '10.20.30.2', 'prefix': 24, 'gateway': '10.20.30.1',
        'servers': '10.20.30.53,10.20.30.54'}
LINK6 = {'interface': 'mobile0', 'address6': '2001:db8::2', 'prefix6': 64, 'gateway6': 'fe80::1',
         'servers6': '2001:db8::53'}

POLICY = '''<!DOCTYPE busconfig PUBLIC "-//freedesktop//DTD D-BUS Bus Configuration 1.0//EN"
 "http://www.freedesktop.org/standards/dbus/1.0/busconfig.dtd">
<busconfig>
  <type>system</type>
  <auth>EXTERNAL</auth>
  <listen>unix:path=/run/dbus/system_bus_socket</listen>
  <policy context="default">
    <allow user="*"/>
    <deny own="*"/>
    <deny send_type="method_call"/>
    <allow send_type="signal"/>
    <allow send_requested_reply="true" send_type="method_return"/>
    <allow send_requested_reply="true" send_type="error"/>
    <allow receive_type="method_call"/>
    <allow receive_type="method_return"/>
    <allow receive_type="error"/>
    <allow receive_type="signal"/>
    <allow send_destination="org.freedesktop.DBus" send_interface="org.freedesktop.DBus"/>
  </policy>
  <includedir>/etc/system.d</includedir>
</busconfig>
'''

MODEM_POLICY = '''<!DOCTYPE busconfig PUBLIC "-//freedesktop//DTD D-BUS Bus Configuration 1.0//EN"
 "http://www.freedesktop.org/standards/dbus/1.0/busconfig.dtd">
<busconfig>
  <policy user="root">
    <allow own="org.freedesktop.ModemManager1"/>
    <allow send_destination="org.freedesktop.ModemManager1"/>
    <allow own="com.openwave.half"/>
    <allow send_destination="com.openwave.half"/>
    <allow own="org.freedesktop.NetworkManager"/>
    <allow send_destination="org.freedesktop.NetworkManager"/>
  </policy>
</busconfig>
'''

CALLER = '''
import sys
from gi.repository import Gio, GLib
sys.stdin.readline()
bus = Gio.bus_get_sync(Gio.BusType.SYSTEM, None)
values = [value == 'true' if value in ('true', 'false') else value for value in sys.argv[2:]]
signature = ''.join('b' if isinstance(value, bool) else 's' for value in values)
arguments = GLib.Variant(f'({signature})', values) if values else None
try:
    reply = bus.call_sync('org.openwave.Connectivity', '/org/openwave/Connectivity', 'org.openwave.Connectivity1',
                          sys.argv[1], arguments, None, Gio.DBusCallFlags.NONE, 5000, None)
    print('ok', *reply.unpack())
except GLib.Error as error:
    print('error', Gio.DBusError.get_remote_error(error))
'''


def mount(*arguments):
    subprocess.run(['mount', *map(str, arguments)], check=True)


class Cellular(unittest.TestCase):
    def setUp(self):
        self.processes = []
        self.work = Path(tempfile.mkdtemp(prefix='connectivity-test-'))
        mount('-t', 'tmpfs', '-o', 'mode=755', 'connectivity-test', self.work)
        self.addCleanup(self.destroy)
        self.root = self.work / 'root'
        self.root.mkdir()
        for name in ('usr/lib64', 'usr/lib', 'usr/bin', 'usr/sbin', 'lib', 'lib64'):
            target = self.root / name
            target.mkdir(parents=True)
            mount('--bind', ROOTFS / name, target)
            mount('-o', 'remount,bind,ro,nosuid,nodev', target)
        for name in ('proc', 'dev', 'run/dbus', 'run/openwave', 'tmp', 'etc/system.d',
                     'usr/share/dbus-1/interfaces', 'testbin'):
            (self.root / name).mkdir(parents=True, exist_ok=True)
        mount('-t', 'proc', 'proc', self.root / 'proc')
        for name in ('null', 'urandom'):
            (self.root / 'dev' / name).touch()
            mount('--bind', f'/dev/{name}', self.root / 'dev' / name)
        (self.root / 'etc/passwd').write_text(
            f'root:x:0:0::/:/bin/sh\nocean:x:{OCEAN}:{OCEAN}::/:/bin/sh\n'
            f'application:x:{APPLICATION}:{APPLICATION}::/:/bin/sh\n')
        (self.root / 'etc/group').write_text(f'root:x:0:\nocean:x:{OCEAN}:\napplication:x:{APPLICATION}:\n')
        (self.root / 'etc/machine-id').write_text('0123456789abcdef0123456789abcdef\n')
        (self.root / 'etc/bus.conf').write_text(POLICY)
        (self.root / 'etc/system.d/modem.conf').write_text(MODEM_POLICY)
        shutil.copy2(REPOSITORY / 'config/dbus/org.openwave.Connectivity.conf', self.root / 'etc/system.d')
        for name in ('org.openwave.Connectivity1.xml', 'org.bluez.Agent1.xml'):
            shutil.copy2(REPOSITORY / 'userspace/dbus/interfaces' / name,
                         self.root / 'usr/share/dbus-1/interfaces')
        shutil.copy2(BUILD / 'connectivityd', self.root / 'testbin')
        shutil.copy2(SOURCE / 'tests/fake_modem_manager.py', self.root / 'testbin')
        shutil.copy2(SOURCE / 'tests/fake_half.py', self.root / 'testbin')
        if library := os.environ.get('OPENWAVE_HALF_LIBRARY'):
            shutil.copy2(library, self.root / 'testbin/libopenwave-half.so.0')
        self.spawn(['/usr/bin/dbus-daemon', '--config-file=/etc/bus.conf', '--nofork'])
        self.wait(lambda: (self.root / 'run/dbus/system_bus_socket').exists(), 'the bus')
        self.start_service()

    def start_service(self):
        self.service = self.spawn(['/testbin/connectivityd'])
        self.wait(lambda: self.gdbus('GetState').returncode == 0, 'connectivityd')

    def destroy(self):
        for process in reversed(self.processes):
            process.kill()
            process.wait()
            for stream in (process.stdin, process.stdout):
                if stream:
                    stream.close()
        subprocess.run(['umount', '--recursive', '--lazy', str(self.work)], check=True)
        self.work.rmdir()

    def spawn(self, arguments, uid=0, **options):
        root = str(self.root)

        def enter():
            os.chroot(root)
            os.chdir('/')
            if uid:
                os.setgroups([])
                os.setgid(uid)
                os.setuid(uid)

        process = subprocess.Popen(arguments, preexec_fn=enter, text=True,
                                   env={'PATH': '/usr/bin', 'LANG': 'C.UTF-8', 'LD_LIBRARY_PATH': '/testbin'},
                                   **options)
        self.processes.append(process)
        return process

    def wait(self, condition, message):
        deadline = time.monotonic() + 15
        while not condition():
            self.assertLess(time.monotonic(), deadline, f'timed out waiting for {message}')
            time.sleep(0.05)

    def line(self, process):
        self.assertTrue(select.select([process.stdout], [], [], 15)[0], 'no output')
        return process.stdout.readline().strip()

    def gdbus(self, method, uid=0, interface='org.openwave.Connectivity1'):
        process = self.spawn(['/usr/bin/gdbus', 'call', '--system', '--timeout', '5',
                              '--dest', 'org.openwave.Connectivity', '--object-path', '/org/openwave/Connectivity',
                              '--method', f'{interface}.{method}'],
                             uid, stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
        output = process.communicate(timeout=15)[0]
        self.processes.remove(process)
        return subprocess.CompletedProcess(process.args, process.returncode, output)

    def call(self, method, uid=0, *arguments):
        process = self.spawn(['/usr/bin/python3', '-c', CALLER, method, *arguments], uid,
                             stdin=subprocess.PIPE, stdout=subprocess.PIPE)
        output = process.communicate('\n', timeout=15)[0].strip()
        self.processes.remove(process)
        return output

    def state(self):
        result = self.gdbus('GetState')
        self.assertEqual(result.returncode, 0, result.stdout)
        return result.stdout

    def has(self, key, value):
        return f"'{key}': <{value}>" in self.state()

    def expect(self, modem, sim, strength, carrier, number):
        wanted = [('cellularModemAvailable', 'true' if modem else 'false'),
                  ('cellularSimPresent', 'true' if sim else 'false'),
                  ('cellularStrength', f'uint32 {strength}'),
                  ('cellularOperator', f"'{carrier}'")]
        self.wait(lambda: all(self.has(*item) for item in wanted)
                  and self.call('GetCellularNumber') == f'ok {number}'.strip(), f'{wanted} {number}')

    def modem(self, script='fake_modem_manager.py', **initial):
        process = self.spawn(['/usr/bin/python3', f'/testbin/{script}', json.dumps(initial)],
                             stdin=subprocess.PIPE, stdout=subprocess.PIPE)
        self.assertEqual(self.line(process), 'ready')
        return process

    def change(self, process, **values):
        process.stdin.write(json.dumps(values) + '\n')
        process.stdin.flush()
        self.assertEqual(self.line(process), 'ok')

    def calls(self, process):
        process.stdin.write(json.dumps({'report': True}) + '\n')
        process.stdin.flush()
        return json.loads(self.line(process))

    def expect_calls(self, process, wanted):
        self.wait(lambda: self.calls(process) == wanted, f'modem power calls {wanted}')
        time.sleep(0.5)
        self.assertEqual(self.calls(process), wanted)

    def radio(self, enabled):
        self.assertEqual(self.call('SetCellularEnabled', 0, 'true' if enabled else 'false'), 'ok')

    def test_without_modem_manager(self):
        self.expect(False, False, 0, '', '')

    def hardware(self, **initial):
        return self.modem('fake_half.py', **initial)

    def test_follows_a_hardware_modem(self):
        modem = self.hardware()
        self.expect(True, True, 80, 'Binder Network', '+15550000000')
        self.change(modem, signal=25)
        self.expect(True, True, 25, 'Binder Network', '+15550000000')
        self.change(modem, carrier='', numbers=['', '  +16660000000 '])
        self.expect(True, True, 25, 'Binder SIM', '+16660000000')
        self.change(modem, status='searching', carrier='Binder Network')
        self.expect(True, True, 0, 'Binder SIM', '+16660000000')
        self.change(modem, status='roaming')
        self.expect(True, True, 25, 'Binder Network', '+16660000000')
        self.change(modem, sim=False)
        self.expect(True, False, 25, '', '')
        self.change(modem, present=False)
        self.expect(False, False, 0, '', '')
        self.change(modem, present=True, sim=True)
        self.expect(True, True, 25, 'Binder Network', '+16660000000')
        modem.kill()
        modem.wait()
        self.expect(False, False, 0, '', '')

    def test_asks_for_the_hardware_radio(self):
        modem = self.hardware(online=False)
        self.expect(True, True, 80, 'Binder Network', '+15550000000')
        self.expect_calls(modem, ['radio on'])

    def test_flight_mode_takes_a_hardware_modem_offline(self):
        modem = self.hardware()
        self.expect(True, True, 80, 'Binder Network', '+15550000000')
        self.expect_calls(modem, ['radio on'])
        self.radio(False)
        self.expect_calls(modem, ['radio on', 'radio off'])
        self.expect(True, True, 0, 'Binder SIM', '+15550000000')
        self.radio(True)
        self.expect_calls(modem, ['radio on', 'radio off', 'radio on'])
        self.expect(True, True, 80, 'Binder Network', '+15550000000')

    def test_flight_mode_covers_a_hardware_modem_that_appears_later(self):
        self.radio(False)
        modem = self.hardware()
        self.expect_calls(modem, ['radio off'])
        self.change(modem, present=False)
        self.change(modem, present=True, online=True)
        self.expect_calls(modem, ['radio off', 'radio off'])

    def test_does_not_hammer_a_hardware_modem_that_refuses(self):
        modem = self.hardware(online=False, refuse=True)
        self.expect_calls(modem, ['radio on'])
        self.change(modem, signal=10)
        self.expect_calls(modem, ['radio on'])

    def test_follows_the_hardware_service_across_restarts(self):
        self.radio(False)
        modem = self.hardware()
        self.expect_calls(modem, ['radio off'])
        modem.kill()
        modem.wait()
        self.expect(False, False, 0, '', '')
        self.expect_calls(self.hardware(), ['radio off'])

    def test_prefers_modem_manager(self):
        self.hardware()
        self.expect(True, True, 80, 'Binder Network', '+15550000000')
        managed = self.modem()
        self.expect(True, True, 67, 'OpenWave Test', '+10000000000')
        managed.kill()
        managed.wait()
        self.expect(True, True, 80, 'Binder Network', '+15550000000')

    def data(self, state, roaming=False):
        self.wait(lambda: self.has('mobileDataState', f"'{state}'")
                  and self.has('mobileDataRoaming', 'true' if roaming else 'false'), f'mobile data {state}')

    def test_mobile_data_needs_an_access_point(self):
        self.data('Unavailable')
        self.assertEqual(self.call('SetMobileDataEnabled', 0, 'true'), 'error org.openwave.Connectivity.Unavailable')
        modem = self.hardware()
        self.data('NoAccessPoint')
        self.expect_calls(modem, ['radio on'])
        self.assertEqual(self.call('SetAccessPoint', 0, 'internet', 'someone', 'secret'), 'ok')
        self.data('Connected')
        self.expect_calls(modem, ['radio on', 'access point internet someone secret dual', 'connect'])
        self.assertEqual(self.call('GetAccessPoint'), 'ok internet someone')
        self.assertNotIn('someone', self.state())
        self.assertEqual(self.call('SetMobileDataEnabled', 0, 'false'), 'ok')
        self.data('Off')
        self.assertEqual(self.call('SetMobileDataRoaming', 0, 'true'), 'ok')
        self.data('Off', roaming=True)
        self.assertEqual(self.call('SetMobileDataEnabled', 0, 'true'), 'ok')
        self.data('Connected', roaming=True)
        self.change(modem, present=False)
        self.data('Unavailable')

    def test_mobile_data_returns_after_a_drop_but_gives_the_network_a_rest(self):
        modem = self.hardware(data='on', link=LINK)
        self.data('Connected')
        self.change(modem, data='ready')
        self.data('Connected')
        self.expect_calls(modem, ['radio on', 'connect'])
        self.change(modem, data='ready', data_refuse=True)
        self.data('Connecting')
        self.wait(lambda: self.calls(modem).count('connect') >= 2, 'the second attempt')
        for signal in range(5):
            self.change(modem, signal=signal)
        self.assertLessEqual(self.calls(modem).count('connect'), 3)
        self.change(modem, data='waiting')
        self.data('Waiting')

    def test_only_settings_change_mobile_data(self):
        modem = self.hardware()
        self.expect_calls(modem, ['radio on'])
        for method, *arguments in (('SetMobileDataEnabled', 'true'), ('SetMobileDataRoaming', 'true'),
                                   ('SetAccessPoint', 'internet', '', ''), ('GetAccessPoint',)):
            self.assertEqual(self.call(method, APPLICATION, *arguments),
                             'error org.freedesktop.DBus.Error.AccessDenied', method)
            self.assertEqual(self.call(method, OCEAN, *arguments),
                             'error org.openwave.Connectivity.Unauthorized', method)
        self.expect_calls(modem, ['radio on'])

    def network(self, *kind):
        """A network of its own with one card, and a real NetworkManager."""
        subprocess.run(['ip', 'link', 'add', 'mobile0', *kind], check=True)
        self.addCleanup(subprocess.run, ['ip', 'link', 'delete', 'mobile0'], stderr=subprocess.DEVNULL)
        etc = self.root / 'etc/NetworkManager'
        etc.mkdir()
        (etc / 'NetworkManager.conf').write_text('[main]\nplugins=keyfile\ndns=none\nno-auto-default=*\n')
        for name in ('run/NetworkManager', 'var/lib/NetworkManager'):
            (self.root / name).mkdir(parents=True)
        arguments = ['--no-daemon', '--log-level=INFO', '--config=/etc/NetworkManager/NetworkManager.conf',
                     '--system-config-dir=/etc/NetworkManager/none']
        # Read-only, as in a container: otherwise NetworkManager asks this machine's udev about the card.
        system = Path('/sys') if NETWORK_MANAGER else self.root / 'sys'
        system.mkdir(exist_ok=True)
        mount('-t', 'sysfs', '-o', 'ro', 'sysfs', system)
        self.addCleanup(subprocess.run, ['umount', '--lazy', str(system)], check=True)
        if NETWORK_MANAGER:
            for name in ('etc/NetworkManager', 'run/NetworkManager', 'var/lib/NetworkManager'):
                (Path('/') / name).mkdir(parents=True, exist_ok=True)
                mount('--bind', self.root / name, Path('/') / name)
                self.addCleanup(subprocess.run, ['umount', '--lazy', str(Path('/') / name)], check=True)
            environment = dict(os.environ, DBUS_SYSTEM_BUS_ADDRESS=f'unix:path={self.root}/run/dbus/system_bus_socket')
            manager = subprocess.Popen([NETWORK_MANAGER, *arguments], env=environment, stderr=subprocess.DEVNULL)
            self.processes.append(manager)
        else:
            manager = self.spawn(['/usr/sbin/NetworkManager', *arguments], stderr=subprocess.DEVNULL)
        self.wait(lambda: self.has('networkManagerAvailable', 'true'), 'NetworkManager')
        return manager

    def ip(self, *arguments):
        return subprocess.run(['ip', *arguments], stdout=subprocess.PIPE, text=True, check=True).stdout

    def check_link(self, *kind):
        self.network(*kind)
        modem = self.hardware(data='on', link=LINK)
        self.wait(lambda: 'default via 10.20.30.1 dev mobile0 proto static metric 700' in self.ip('route')
                  and '10.20.30.2/24' in self.ip('address', 'show', 'mobile0'), 'the address and the route')
        self.wait(lambda: self.has('primaryConnection', "'cellular'"), 'the primary connection')
        self.assertTrue(self.has('dnsServers', "['10.20.30.53', '10.20.30.54']"), self.state())
        self.assertTrue(self.has('ethernetDeviceAvailable', 'false'), self.state())
        self.change(modem, link=LINK6)
        self.wait(lambda: 'default via fe80::1 dev mobile0 proto static metric 700' in self.ip('-6', 'route')
                  and '2001:db8::2/64' in self.ip('address', 'show', 'mobile0'), 'the IPv6 address and route')
        self.wait(lambda: '10.20.30' not in self.ip('address'), 'the old address to go')
        self.change(modem, link=dict(LINK, prefix=0, gateway=''))
        self.wait(lambda: 'default dev mobile0 proto static scope link metric 700' in self.ip('route')
                  and '10.20.30.2/32' in self.ip('address', 'show', 'mobile0'), 'a route without a gateway')
        self.change(modem, data='waiting')
        self.wait(lambda: not self.ip('route') and '10.20.30' not in self.ip('address'), 'the route to go')

    def test_mobile_data_sets_up_an_ethernet_like_card(self):
        self.check_link('type', 'veth', 'peer', 'name', 'network0')

    def test_mobile_data_sets_up_a_modem_card(self):
        self.check_link('type', 'ifb')

    def test_mobile_data_replaces_the_profile_of_an_earlier_service(self):
        manager = self.network('type', 'veth', 'peer', 'name', 'network0')
        modem = self.hardware(data='on', link=LINK)
        self.wait(lambda: 'metric 700' in self.ip('route'), 'the route')
        self.assertFalse(list((self.root / 'etc/NetworkManager').glob('system-connections/*')))
        self.service.kill()
        self.service.wait()
        self.change(modem, link=dict(LINK, address='10.20.30.9'))
        self.start_service()
        self.wait(lambda: '10.20.30.9/24' in self.ip('address', 'show', 'mobile0'), 'the new address')
        self.assertNotIn('10.20.30.2/24', self.ip('address', 'show', 'mobile0'))
        self.assertIsNone(manager.poll())

    def test_mobile_data_waits_for_the_card(self):
        self.network('type', 'veth', 'peer', 'name', 'network0')
        subprocess.run(['ip', 'link', 'delete', 'mobile0'], check=True)
        self.hardware(data='on', link=LINK)
        self.data('Connected')
        subprocess.run(['ip', 'link', 'add', 'mobile0', 'type', 'veth', 'peer', 'name', 'network0'], check=True)
        self.wait(lambda: 'metric 700' in self.ip('route'), 'the route')

    def test_follows_the_modem(self):
        modem = self.modem()
        self.expect(True, True, 67, 'OpenWave Test', '+10000000000')
        self.change(modem, signal=12)
        self.expect(True, True, 12, 'OpenWave Test', '+10000000000')
        self.change(modem, carrier='', numbers=['', '  +19999999999 '])
        self.expect(True, True, 12, 'SIM Carrier', '+19999999999')
        self.change(modem, sim=False, signal=400)
        self.expect(True, False, 100, '', '')
        self.change(modem, present=False)
        self.expect(False, False, 0, '', '')
        self.change(modem, present=True, sim=True, signal=40, carrier='Back', numbers=[])
        self.expect(True, True, 40, 'Back', '')
        modem.kill()
        modem.wait()
        self.expect(False, False, 0, '', '')
        self.modem(signal=5)
        self.expect(True, True, 5, 'OpenWave Test', '+10000000000')

    def test_switches_the_modem_on(self):
        modem = self.modem(state=3)
        self.expect_calls(modem, ['enable'])
        self.change(modem, state=3)
        self.expect_calls(modem, ['enable'])

    def test_waits_for_a_locked_modem(self):
        modem = self.modem(state=2)
        self.expect_calls(modem, [])
        self.change(modem, state=3)
        self.expect_calls(modem, ['enable'])

    def test_flight_mode_turns_the_radio_off(self):
        modem = self.modem()
        self.expect(True, True, 67, 'OpenWave Test', '+10000000000')
        self.expect_calls(modem, [])
        self.radio(False)
        self.expect_calls(modem, ['power 2'])
        self.change(modem, signal=0)
        self.expect_calls(modem, ['power 2'])
        self.radio(True)
        self.expect_calls(modem, ['power 2', 'enable'])
        self.radio(False)
        self.expect_calls(modem, ['power 2', 'enable', 'power 2'])

    def test_flight_mode_covers_a_modem_that_is_only_disabled(self):
        modem = self.modem()
        self.expect(True, True, 67, 'OpenWave Test', '+10000000000')
        self.change(modem, state=3)
        self.expect_calls(modem, ['enable'])
        self.radio(False)
        self.expect_calls(modem, ['enable', 'power 2'])

    def test_flight_mode_covers_a_locked_modem(self):
        modem = self.modem(state=2)
        self.expect_calls(modem, [])
        self.radio(False)
        self.expect_calls(modem, ['power 2'])

    def test_flight_mode_disables_a_modem_without_low_power(self):
        modem = self.modem(low_power=False)
        self.expect(True, True, 67, 'OpenWave Test', '+10000000000')
        self.radio(False)
        self.expect_calls(modem, ['power 2', 'disable', 'power 2', 'disable'])
        self.change(modem, signal=3)
        self.expect_calls(modem, ['power 2', 'disable', 'power 2', 'disable'])
        self.radio(True)
        self.expect_calls(modem, ['power 2', 'disable', 'power 2', 'disable', 'enable'])

    def test_flight_mode_covers_a_modem_that_appears_later(self):
        self.radio(False)
        modem = self.modem()
        self.expect_calls(modem, ['power 2'])
        modem.kill()
        modem.wait()
        self.expect(False, False, 0, '', '')
        self.expect_calls(self.modem(state=3, power=2), [])

    def test_does_not_hammer_a_modem_that_refuses(self):
        modem = self.modem(state=3, refuse=True)
        self.expect_calls(modem, ['enable'])
        self.change(modem, signal=10)
        self.change(modem, signal=20)
        self.expect_calls(modem, ['enable'])
        self.radio(True)
        self.expect_calls(modem, ['enable', 'enable'])

    def test_only_trusted_callers_switch_the_radio(self):
        modem = self.modem()
        self.expect(True, True, 67, 'OpenWave Test', '+10000000000')
        self.assertEqual(self.call('SetCellularEnabled', APPLICATION, 'false'),
                         'error org.freedesktop.DBus.Error.AccessDenied')
        self.assertEqual(self.call('SetCellularEnabled', OCEAN, 'false'),
                         'error org.openwave.Connectivity.Unauthorized')
        self.expect_calls(modem, [])

    def test_announces_changes(self):
        modem = self.modem()
        self.expect(True, True, 67, 'OpenWave Test', '+10000000000')
        monitor = self.spawn(['/usr/bin/gdbus', 'monitor', '--system', '--dest', 'org.openwave.Connectivity'],
                             stdout=subprocess.PIPE)
        self.assertIn('Monitoring signals', self.line(monitor))
        self.assertIn('owned by', self.line(monitor))
        self.change(modem, signal=67)
        self.assertFalse(select.select([monitor.stdout], [], [], 1)[0], 'signal without a change')
        self.change(modem, signal=30)
        self.assertIn('org.openwave.Connectivity1.StateChanged', self.line(monitor))

    def test_number_is_private(self):
        self.modem()
        self.expect(True, True, 67, 'OpenWave Test', '+10000000000')
        self.assertNotIn('10000000000', self.state())
        public = self.gdbus('GetState', APPLICATION)
        self.assertEqual(public.returncode, 0, public.stdout)
        self.assertNotIn('10000000000', public.stdout)
        self.assertEqual(self.call('GetCellularNumber', APPLICATION), 'error org.freedesktop.DBus.Error.AccessDenied')
        self.assertEqual(self.call('GetCellularNumber', OCEAN), 'error org.openwave.Connectivity.Unauthorized')

    def test_supervised_shell_reads_the_number(self):
        self.modem()
        self.expect(True, True, 67, 'OpenWave Test', '+10000000000')
        shell = self.spawn(['/usr/bin/python3', '-c', CALLER, 'GetCellularNumber'], OCEAN,
                           stdin=subprocess.PIPE, stdout=subprocess.PIPE)
        started = Path(f'/proc/{shell.pid}/stat').read_text().rsplit(')', 1)[1].split()[19]
        record = self.root / 'run/openwave/shell.pid.identity'
        record.write_text(f'{shell.pid} {OCEAN} {started}\n')
        record.chmod(0o644)
        self.assertEqual(shell.communicate('\n', timeout=15)[0].strip(), 'ok +10000000000')


if __name__ == '__main__':
    if os.environ.get('CONNECTIVITY_TEST_INSIDE') != '1':
        os.environ['CONNECTIVITY_TEST_INSIDE'] = '1'
        os.execvp('unshare', ['unshare', '--map-auto', '--map-root-user', '--mount', '--net', '--pid', '--fork',
                              '--mount-proc', '--kill-child', sys.executable, os.path.abspath(__file__),
                              *sys.argv[1:]])
    os.umask(0o022)
    unittest.main()
