#!/usr/bin/env python3
import hashlib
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

sys.path.insert(0, str(Path(__file__).resolve().parent))
from test_logger import Logger, build


class Session:
    def __init__(self, binary, directory, bus='unix:path=/nonexistent/openwave-test-bus'):
        self.master, self.slave = os.openpty()
        self.process = subprocess.Popen([str(binary), '--directory', str(directory), '--device', os.ttyname(self.slave),
                                         '--bus', bus],
                                        stderr=subprocess.PIPE, text=True)
        self.buffer = b''

    def read_until(self, needle, timeout=5):
        needle = needle.encode() if isinstance(needle, str) else needle
        deadline = time.monotonic() + timeout
        while needle not in self.buffer:
            left = deadline - time.monotonic()
            if left <= 0:
                raise AssertionError(f'timed out waiting for {needle!r}; got {self.buffer[-600:]!r}')
            ready, _, _ = select.select([self.master], [], [], left)
            if ready:
                self.buffer += os.read(self.master, 65536)
        before, _, after = self.buffer.partition(needle)
        self.buffer = after
        return (before + needle).decode(errors='replace')

    def drain(self, quiet=0.3):
        while True:
            ready, _, _ = select.select([self.master], [], [], quiet)
            if not ready:
                return
            self.buffer += os.read(self.master, 65536)

    def send(self, data):
        os.write(self.master, data.encode() if isinstance(data, str) else data)

    def command(self, line, timeout=5):
        self.send(line + '\r')
        return self.read_until('logger> ', timeout)

    def children(self):
        tasks = Path(f'/proc/{self.process.pid}/task')
        return ''.join((task / 'children').read_text() for task in tasks.iterdir()).split()

    def close(self):
        if self.process.poll() is None:
            self.process.terminate()
            self.process.wait(5)
        self.process.stderr.close()
        os.close(self.master)
        os.close(self.slave)


class DiagnosticBridge(Logger):
    def open_session(self, **options):
        session = Session(self.bin / 'diagbridge', self.directory, **options)
        self.addCleanup(session.close)
        session.read_until('logger> ')
        return session

    def seed(self):
        self.start()
        self.send(1, 'app.launch.request', 'requested', 'LAUNCH', 'aaaa1111', 'APP', 'com.one')
        self.send(1, 'app.launch.exec', 'started', 'LAUNCH', 'aaaa1111', 'APP', 'com.one', 'PROCESS', '42')
        self.send(4, 'app.launch.failed', 'denied', 'LAUNCH', 'bbbb2222', 'APP', 'com.two')
        self.wait_for(lambda r: sum(x['code'].startswith('app.') for x in r) == 3)

    def test_banner_and_help_list_the_fixed_commands(self):
        self.seed()
        session = self.open_session()
        text = session.command('help')
        for word in ('show', 'follow', 'launch', 'status', 'apps', 'start APP', 'stop APP', 'quit', 'severity=LEVEL'):
            self.assertIn(word, text)
        self.assertNotIn('shell', text.lower())

    def test_show_filters_and_launch_timeline(self):
        self.seed()
        session = self.open_session()
        errors = session.command('show severity=error json')
        records = [json.loads(line) for line in errors.splitlines() if line.startswith('{')]
        self.assertEqual([r['code'] for r in records], ['app.launch.failed'])
        last = session.command('show 1 code=app.')
        self.assertEqual(sum('app.launch' in line for line in last.splitlines()), 1)
        self.assertIn('app.launch.failed', last)
        timeline = session.command('launch aaaa1111')
        self.assertIn('+      0.0 ms', timeline)
        self.assertIn('process=42', timeline)
        self.assertIn('(no matching records)', session.command('show app=com.nothing'))
        self.assertIn('current.jsonl', session.command('status'))

    def test_shell_syntax_is_never_executed(self):
        self.seed()
        marker = self.work / 'executed'
        session = self.open_session()
        for line in ('sh', f'/bin/sh -c "touch {marker}"', f'$(touch {marker})', f'`touch {marker}`',
                     f'show; touch {marker}', f'show | touch {marker}', f'show app=$(touch{marker})', f'!touch {marker}'):
            reply = session.command(line)
            self.assertIn('error:', reply, line)
            time.sleep(0.25)
        self.assertFalse(marker.exists())
        self.assertEqual(session.children(), [])

    def test_malformed_input_is_bounded_and_rejected(self):
        self.seed()
        session = self.open_session()
        self.assertIn('line too long', session.command('x' * 5000))
        self.assertIn('too many arguments', session.command('show ' + ' '.join(['json'] * 20)))
        self.assertIn('error:', session.command('show source=../../etc/passwd'))
        self.assertIn('error:', session.command('show 99999'))
        self.assertIn('unknown severity', session.command('show severity=loud'))
        self.assertIn('unknown filter', session.command('show colour=blue'))
        session.send(bytes([255, 251, 1, 255, 253, 3, 255, 250, 31, 0, 80, 0, 24, 255, 240, 0, 1, 2, 27, 0x80, 0xfe]))
        reply = session.command('status')
        self.assertIn('stored:', reply)
        self.assertNotIn('unknown command', reply)
        session.send('\x1b[A\x1b[D\x1bOB')
        self.assertIn('stored:', session.command('status'))
        session.send('shwo\x7f\x7f\x7fhow 1\r')
        self.assertIn('app.launch.failed', session.read_until('logger> '))
        self.assertIsNone(session.process.poll())

    def test_follow_streams_new_records_until_stopped(self):
        self.seed()
        session = self.open_session()
        session.send('follow code=test.live\r')
        session.read_until('(following')
        self.send(1, 'test.live', 'first live event')
        self.assertIn('first live event', session.read_until('first live event'))
        session.send('q')
        session.read_until('(stopped)')
        session.read_until('logger> ')
        self.send(1, 'test.live', 'after stop')
        session.drain()
        self.assertNotIn(b'after stop', session.buffer)

    def test_slow_client_never_blocks_logger_or_the_bridge(self):
        self.seed()
        session = self.open_session()
        session.send('follow\r')
        session.read_until('(following')
        started = time.monotonic()
        subprocess.run([str(self.bin / 'logger_send'), '--flood', '3000', 'y' * 200], env=self.env,
                       capture_output=True, check=True, timeout=30)
        self.assertLess(time.monotonic() - started, 10)
        self.send(1, 'test.after_flood', 'logger still accepts events')
        self.wait_for(lambda r: any(x['code'] == 'test.after_flood' for x in r))
        time.sleep(1.5)
        session.drain(quiet=1.0)
        text = session.buffer.decode(errors='replace')
        self.assertTrue('skipped by the 100/s rate limit' in text or 'dropped because the client' in text, text[-500:])
        session.send('\r')
        session.read_until('logger> ', timeout=10)
        self.assertIn('stored:', session.command('status'))

    def test_the_store_is_never_modified(self):
        self.seed()
        self.stop()
        def snapshot():
            return {p.name: hashlib.sha256(p.read_bytes()).hexdigest() for p in self.directory.iterdir()}
        before = snapshot()
        session = self.open_session()
        session.command('show 1000 json')
        session.command('launch aaaa1111')
        session.send('follow\r')
        session.read_until('(following')
        session.send('\x03')
        session.read_until('logger> ')
        self.assertIn('Session ended', session.command('quit'))
        self.assertEqual(snapshot(), before)

    def start_bus(self):
        config = self.work / 'bus.conf'
        config.write_text(f'''<busconfig><type>session</type><listen>unix:path={self.work}/bus</listen>
<auth>EXTERNAL</auth><policy context="default"><allow send_destination="*" eavesdrop="true"/>
<allow eavesdrop="true"/><allow own="*"/></policy></busconfig>''')
        daemon = subprocess.Popen(['dbus-daemon', '--config-file', str(config), '--nofork', '--print-address'],
                                  stdout=subprocess.PIPE, text=True)
        self.addCleanup(daemon.wait, 5)
        self.addCleanup(daemon.terminate)
        address = daemon.stdout.readline().strip()
        daemon.stdout.close()
        calls = self.work / 'calls.jsonl'
        fake = subprocess.Popen([sys.executable, str(Path(__file__).with_name('fake_appd.py')), address, str(calls)],
                                stdout=subprocess.PIPE, text=True)
        self.addCleanup(fake.wait, 5)
        self.addCleanup(fake.terminate)
        self.assertEqual(fake.stdout.readline().strip(), 'ready')
        fake.stdout.close()
        return address, calls

    def test_start_stop_and_apps_call_only_the_fixed_appd_methods(self):
        if not shutil.which('dbus-daemon'):
            self.skipTest('dbus-daemon is not available')
        self.seed()
        address, calls = self.start_bus()
        session = self.open_session(bus=address)
        listing = session.command('apps')
        self.assertIn('com.openwave.files', listing)
        self.assertIn('4242', listing)
        self.assertIn('com.openwave.settings', listing)
        self.assertNotIn('com.openwave.shell', listing)
        self.assertIn('start requested for com.openwave.settings', session.command('start com.openwave.settings'))
        self.assertIn('stop requested for com.openwave.files', session.command('stop com.openwave.files'))
        self.assertIn('Application is not installed', session.command('stop com.example.denied'))
        for line in ('start', 'stop a b', 'start ../etc', 'start $(id)', 'stop com.openwave.files;reboot'):
            self.assertIn('error:', session.command(line), line)
        recorded = [json.loads(line) for line in calls.read_text().splitlines()]
        self.assertEqual(recorded, [
            {'member': 'ListApplications', 'parameters': []},
            {'member': 'Launch', 'parameters': ['com.openwave.settings', []]},
            {'member': 'Terminate', 'parameters': ['com.openwave.files']},
            {'member': 'Terminate', 'parameters': ['com.example.denied']},
        ])
        self.assertEqual(session.children(), [])

    def test_control_without_appd_reports_an_error_and_keeps_running(self):
        self.seed()
        session = self.open_session()
        self.assertIn('cannot reach appd', session.command('start com.openwave.files'))
        self.assertIn('cannot reach appd', session.command('apps'))
        self.assertIn('stored:', session.command('status'))

    def test_refuses_to_run_as_root(self):
        if not shutil.which('unshare') or subprocess.run(['unshare', '-r', 'true'], capture_output=True).returncode:
            self.skipTest('user namespaces are not available')
        result = subprocess.run(['unshare', '-r', str(self.bin / 'diagbridge'), '--device', '/dev/null'],
                                capture_output=True, text=True, timeout=5)
        self.assertEqual(result.returncode, 1)
        self.assertIn('refusing to run as root', result.stderr)


for _name in dir(Logger):
    if _name.startswith('test_') and _name not in DiagnosticBridge.__dict__:
        setattr(DiagnosticBridge, _name, None)
del Logger

if __name__ == '__main__':
    unittest.main()
