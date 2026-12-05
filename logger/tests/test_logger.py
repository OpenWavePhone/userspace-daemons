#!/usr/bin/env python3
import json
import os
from pathlib import Path
import signal
import shutil
import socket
import subprocess
import tempfile
import time
import unittest

SOURCE = Path(__file__).resolve().parents[1]
COMPILER = os.environ.get('CC', 'cc')
SYSROOT = Path(os.environ.get('OPENWAVE_SYSROOT', SOURCE.parents[2] / 'toolchain/sysroot/x86_64-unknown-openwave'))
DBUS_FLAGS = ['-I', str(SYSROOT / 'usr/include/dbus-1.0'), '-I', str(SYSROOT / 'usr/lib64/dbus-1.0/include'),
              os.environ.get('OPENWAVE_HOST_LIBDBUS', '/usr/lib/x86_64-linux-gnu/libdbus-1.so.3')]
FLAGS = ['-std=gnu11', '-O2', '-Wall', '-Wextra', '-Werror', '-I', str(SOURCE / 'include'), '-I', str(SOURCE)]


def build(output):
    tools = {
        'loggerd': ['loggerd.c', 'record.c', 'liblogger.c'],
        'loggerctl': ['loggerctl.c', 'record.c', 'query.c'],
        'diagbridge': ['diagbridge.c', 'record.c', 'query.c'],
        'logger_send': ['tests/logger_send.c', 'liblogger.c'],
    }
    for name, sources in tools.items():
        extra = DBUS_FLAGS if name == 'diagbridge' else []
        subprocess.run([COMPILER, *FLAGS, *(str(SOURCE / s) for s in sources), *extra, '-o', str(output / name)], check=True)


class Logger(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.bin = Path(tempfile.mkdtemp(prefix='logger-bin-'))
        build(cls.bin)

    @classmethod
    def tearDownClass(cls):
        shutil.rmtree(cls.bin, ignore_errors=True)

    def setUp(self):
        self.work = Path(tempfile.mkdtemp(prefix='logger-test-'))
        self.socket = self.work / 'run/socket'
        self.socket.parent.mkdir()
        self.directory = self.work / 'log'
        self.daemon = None
        self.env = {**os.environ, 'OPENWAVE_LOGGER_SOCKET': str(self.socket)}

    def tearDown(self):
        self.stop()
        shutil.rmtree(self.work, ignore_errors=True)

    def start(self, *extra):
        state = self.work / 'state'
        state.mkdir(exist_ok=True)
        self.daemon = subprocess.Popen([str(self.bin / 'loggerd'), '--socket', str(self.socket),
                                        '--directory', str(self.directory), '--sync-ms', '10',
                                        '--kmsg', 'none', '--openrc', 'none', '--state', str(state), *extra],
                                       stderr=subprocess.PIPE, text=True)
        deadline = time.monotonic() + 5
        while not self.socket.exists():
            self.assertIsNone(self.daemon.poll(), self.daemon.stderr.read() if self.daemon.poll() is not None else '')
            self.assertLess(time.monotonic(), deadline)
            time.sleep(0.01)

    def stop(self):
        if self.daemon and self.daemon.poll() is None:
            self.daemon.send_signal(signal.SIGCONT)
            self.daemon.terminate()
            self.daemon.wait(5)
        if self.daemon and self.daemon.stderr:
            self.daemon.stderr.close()
        self.daemon = None

    def send(self, severity, code, message, *pairs):
        result = subprocess.run([str(self.bin / 'logger_send'), str(severity), code, message, *pairs],
                                env=self.env, capture_output=True, text=True, check=True)
        return result.stdout

    def records(self):
        lines = []
        for path in sorted(self.directory.glob('segment-*.jsonl')) + [self.directory / 'current.jsonl']:
            if path.exists():
                lines += [line for line in path.read_text().splitlines() if line.strip()]
        out = []
        for line in lines:
            try:
                out.append(json.loads(line))
            except json.JSONDecodeError:
                pass
        return out

    def wait_for(self, predicate, timeout=5):
        deadline = time.monotonic() + timeout
        while time.monotonic() < deadline:
            records = self.records()
            if predicate(records):
                return records
            time.sleep(0.02)
        self.fail('timed out waiting for log records: ' + json.dumps(self.records()[-5:]))

    def ctl(self, *arguments):
        return subprocess.run([str(self.bin / 'loggerctl'), '--directory', str(self.directory), *arguments],
                              env=self.env, capture_output=True, text=True)

    def test_event_carries_schema_and_trusted_identity(self):
        self.start()
        self.send(1, 'app.launch.request', 'Launch requested', 'LAUNCH', 'abc123', 'APP', 'com.example.app',
                  'STAGE', 'request', 'DURATION_US', '1500')
        records = self.wait_for(lambda r: any(x['code'] == 'app.launch.request' for x in r))
        event = next(x for x in records if x['code'] == 'app.launch.request')
        self.assertEqual(event['v'], 1)
        self.assertEqual(event['source'], f'uid-{os.getuid()}')
        self.assertEqual(event['uid'], os.getuid())
        self.assertEqual(event['launch'], 'abc123')
        self.assertEqual(event['app'], 'com.example.app')
        self.assertEqual(event['duration_us'], 1500)
        self.assertEqual(event['severity'], 'info')
        self.assertIn('producer_mono_us', event)
        boot = Path('/proc/sys/kernel/random/boot_id').read_text().strip()
        self.assertEqual(event['boot'], boot)
        start = next(x for x in records if x['code'] == 'logger.start')
        self.assertLess(start['seq'], event['seq'])

    def test_identity_fields_from_the_client_are_ignored(self):
        self.start()
        with socket.socket(socket.AF_UNIX, socket.SOCK_DGRAM) as client:
            client.sendto(b'CODE=test.forged\nSOURCE=appd\nPID=1\nUID=0\nCONTEXT=system_u:system_r:openwave_appd_t:s0\n'
                          b'MESSAGE=forged\n', str(self.socket))
        records = self.wait_for(lambda r: any(x['code'] == 'test.forged' for x in r))
        event = next(x for x in records if x['code'] == 'test.forged')
        self.assertEqual(event['source'], f'uid-{os.getuid()}')
        self.assertEqual(event['pid'], os.getpid())
        self.assertEqual(event['uid'], os.getuid())
        self.assertNotIn('context', event)

    def test_invalid_codes_and_fields_are_rejected(self):
        self.start()
        with socket.socket(socket.AF_UNIX, socket.SOCK_DGRAM) as client:
            client.sendto(b'CODE=Bad Code\nMESSAGE=x\n', str(self.socket))
            client.sendto(b'MESSAGE=no code\n', str(self.socket))
            client.sendto(b'CODE=test.valid\nAPP=../../etc\nLAUNCH=a b\nMESSAGE=line\x01break\n', str(self.socket))
        records = self.wait_for(lambda r: any(x['code'] == 'test.valid' for x in r))
        self.assertFalse([x for x in records if x['code'] not in ('logger.start', 'test.valid')])
        event = next(x for x in records if x['code'] == 'test.valid')
        self.assertNotIn('app', event)
        self.assertNotIn('launch', event)
        self.assertEqual(event['message'], 'line break')

    def test_secrets_are_redacted(self):
        self.start()
        self.send(3, 'test.redact', 'login password=hunter2 token: abc123 api_key="k-99" kept=visible '
                  'Authorization: Bearer xyz.secret')
        self.send(3, 'test.cookie', 'request cookie=session-id; theme=dark')
        self.send(3, 'test.plain', 'Tokens are fine and secrets remain unnamed')
        records = self.wait_for(lambda r: any(x['code'] == 'test.plain' for x in r))
        message = next(x for x in records if x['code'] == 'test.redact')['message']
        for secret in ('hunter2', 'abc123', 'xyz.secret', 'k-99'):
            self.assertNotIn(secret, message)
        self.assertIn('password=[redacted]', message)
        self.assertIn('kept=visible', message)
        self.assertNotIn('session-id', next(x for x in records if x['code'] == 'test.cookie')['message'])
        self.assertEqual(next(x for x in records if x['code'] == 'test.plain')['message'],
                         'Tokens are fine and secrets remain unnamed')

    def test_rotation_keeps_history_bounded(self):
        self.start('--segment-bytes', '16384', '--segments', '3')
        for _ in range(4):
            subprocess.run([str(self.bin / 'logger_send'), '--flood', '150', 'x' * 200], env=self.env,
                           capture_output=True, check=True)
            time.sleep(0.2)
        time.sleep(0.3)
        segments = sorted(self.directory.glob('segment-*.jsonl'))
        self.assertLessEqual(len(segments), 2)
        self.assertGreaterEqual(len(segments), 1)
        total = sum(p.stat().st_size for p in self.directory.iterdir())
        self.assertLessEqual(total, 3 * 16384)
        seqs = [x['seq'] for x in self.records()]
        self.assertEqual(seqs, sorted(seqs))
        self.assertEqual(seqs, list(range(seqs[0], seqs[0] + len(seqs))))

    def test_flooding_source_is_rate_limited_and_counted(self):
        self.start('--rate', '10', '--burst', '20')
        subprocess.run([str(self.bin / 'logger_send'), '--flood', '300'], env=self.env, capture_output=True, check=True)
        time.sleep(0.5)
        self.send(1, 'test.after', 'after flood')
        records = self.wait_for(lambda r: any(x['code'] == 'test.after' for x in r))
        flood = [x for x in records if x['code'] == 'test.flood']
        self.assertLessEqual(len(flood), 30)
        after = next(x for x in records if x['code'] == 'test.after')
        self.assertGreater(after.get('rate_dropped', 0), 200)

    def test_outage_never_blocks_the_producer(self):
        result = subprocess.run([str(self.bin / 'logger_send'), '--flood', '2000'], env=self.env,
                                capture_output=True, text=True, check=True)
        fields = dict(item.split('=') for item in result.stdout.split())
        self.assertEqual(fields['sent'], '0')
        self.assertEqual(fields['dropped'], '2000')
        self.assertLess(int(fields['elapsed_us']), 500000)

    def test_stalled_logger_never_blocks_the_producer(self):
        self.start()
        self.daemon.send_signal(signal.SIGSTOP)
        try:
            result = subprocess.run([str(self.bin / 'logger_send'), '--flood', '20000', 'y' * 300], env=self.env,
                                    capture_output=True, text=True, check=True, timeout=10)
        finally:
            self.daemon.send_signal(signal.SIGCONT)
        fields = dict(item.split('=') for item in result.stdout.split())
        self.assertGreater(int(fields['dropped']), 0)
        self.assertLess(int(fields['elapsed_us']), 2000000)

    def test_producer_reports_its_own_drops(self):
        program = self.work / 'late.c'
        program.write_text(
            '#include "openwave/logger.h"\n#include <stdlib.h>\n#include <sys/stat.h>\n#include <unistd.h>\n'
            'int main(void){for(int i=0;i<7;i++)openwave_log(OPENWAVE_LOG_INFO,"test.lost","x",(char*)0);'
            'struct stat st;for(int i=0;i<500&&stat(getenv("OPENWAVE_LOGGER_SOCKET"),&st);i++)usleep(10000);'
            'return openwave_log(OPENWAVE_LOG_INFO,"test.recovered","back",(char*)0)?1:0;}\n')
        subprocess.run([COMPILER, *FLAGS, str(program), str(SOURCE / 'liblogger.c'), '-o', str(self.work / 'late')],
                       check=True)
        client = subprocess.Popen([str(self.work / 'late')], env=self.env)
        time.sleep(0.2)
        self.start()
        self.assertEqual(client.wait(10), 0)
        records = self.wait_for(lambda r: any(x['code'] == 'test.recovered' for x in r))
        self.assertFalse([x for x in records if x['code'] == 'test.lost'])
        self.assertEqual(next(x for x in records if x['code'] == 'test.recovered')['producer_dropped'], 7)

    def test_restart_continues_sequence_and_marks_lifecycle(self):
        self.start()
        self.send(1, 'test.one', 'one')
        self.wait_for(lambda r: any(x['code'] == 'test.one' for x in r))
        self.stop()
        self.start()
        self.send(1, 'test.two', 'two')
        records = self.wait_for(lambda r: any(x['code'] == 'test.two' for x in r))
        codes = [x['code'] for x in records]
        self.assertEqual(codes, ['logger.start', 'test.one', 'logger.stop', 'logger.start', 'test.two'])
        seqs = [x['seq'] for x in records]
        self.assertEqual(seqs, list(range(1, 6)))

    def test_torn_tail_is_isolated_after_a_crash(self):
        self.directory.mkdir(mode=0o700)
        (self.directory / 'current.jsonl').write_text('{"v":1,"boot":"x","seq":1,"code":"test.whole"}\n{"v":1,"bo')
        self.start()
        self.send(1, 'test.after_crash', 'ok')
        self.wait_for(lambda r: any(x['code'] == 'test.after_crash' for x in r))
        lines = (self.directory / 'current.jsonl').read_text().splitlines()
        self.assertEqual(lines[1], '{"v":1,"bo')
        result = self.ctl('--boot', 'all')
        self.assertIn('test.after_crash', result.stdout)
        self.assertIn('skipped 1 damaged line', result.stderr)

    def test_loggerctl_filters_and_launch_view(self):
        self.start()
        self.send(1, 'app.launch.request', 'requested', 'LAUNCH', 'aaaa1111', 'APP', 'com.one')
        self.send(1, 'app.launch.exec', 'started', 'LAUNCH', 'aaaa1111', 'APP', 'com.one', 'PROCESS', '42')
        self.send(4, 'app.launch.failed', 'denied', 'LAUNCH', 'bbbb2222', 'APP', 'com.two')
        self.wait_for(lambda r: sum(x['code'].startswith('app.') for x in r) == 3)
        view = self.ctl('launch', 'aaaa1111')
        self.assertEqual(view.returncode, 0, view.stderr)
        lines = view.stdout.strip().splitlines()
        self.assertEqual(len(lines), 2)
        self.assertTrue(lines[0].startswith('+      0.0 ms'))
        self.assertIn('process=42', lines[1])
        errors = self.ctl('--severity', 'error', '--json')
        self.assertEqual([json.loads(l)['code'] for l in errors.stdout.splitlines()], ['app.launch.failed'])
        last = self.ctl('-n', '1', '--code', 'app.')
        self.assertIn('app.launch.failed', last.stdout)
        self.assertEqual(len(last.stdout.splitlines()), 1)
        status = self.ctl('status')
        self.assertEqual(status.returncode, 0)
        self.assertIn('present', status.stdout)

    AVC = ('6,{seq},2810640,-;audit: type=1400 audit(1796042086.239:3): avc:  denied  {{ create }} for  pid=812 '
           'comm="bluetoothd" scontext=system_u:system_r:openwave_bluetooth_t:s0 '
           'tcontext=system_u:system_r:openwave_bluetooth_t:s0 tclass=bluetooth_socket permissive=0\n')

    def kernel_fifo(self):
        fifo = self.work / 'kmsg'
        os.mkfifo(fifo)
        return fifo

    def test_kernel_denials_and_crashes_are_recorded_once(self):
        fifo = self.kernel_fifo()
        self.start('--kmsg', str(fifo))
        writer = os.open(fifo, os.O_WRONLY)
        os.write(writer, (self.AVC.format(seq=10) + '6,11,2810700,-;unrelated driver chatter\n'
                          ' SUBSYSTEM=usb\n'
                          '6,12,2810800,-;wireplumber[1390]: segfault at 0 ip 0000 sp 0000 error 4\n'
                          '6,13,2810900,-;audit: type=1400 audit(1.2:4): avc:  denied  { search } for  pid=1397 '
                          'comm="wireplumber" name="Data" dev="vda" ino=14 scontext=system_u:system_r:openwave_wireplumber_t:s0 '
                          'tcontext=system_u:object_r:openwave_user_data_t:s0 tclass=dir permissive=1\n').encode())
        records = self.wait_for(lambda r: sum(x['source'] == 'kernel' for x in r) == 3)
        kernel = [x for x in records if x['source'] == 'kernel']
        denied = kernel[0]
        self.assertEqual(denied['code'], 'selinux.denied')
        self.assertEqual(denied['severity'], 'warning')
        self.assertEqual(denied['stage'], 'bluetooth')
        self.assertEqual(denied['status'], 'bluetooth_socket')
        self.assertEqual(denied['process'], 812)
        self.assertEqual(denied['message'], 'bluetoothd [bluetooth] was denied { create } on bluetooth_socket, target bluetooth')
        self.assertEqual(kernel[1]['code'], 'process.crash')
        self.assertIn('wireplumber[1390]: segfault', kernel[1]['message'])
        self.assertEqual(kernel[2]['code'], 'selinux.permissive')
        self.assertEqual(kernel[2]['message'], 'wireplumber [wireplumber] would be denied { search } on dir "Data", target user-data')
        self.stop()
        self.start('--kmsg', str(fifo))
        os.write(writer, (self.AVC.format(seq=10) + self.AVC.format(seq=14)).encode())
        records = self.wait_for(lambda r: sum(x['source'] == 'kernel' for x in r) >= 4)
        time.sleep(0.3)
        kernel = [x for x in self.records() if x['source'] == 'kernel']
        self.assertEqual(len(kernel), 4, kernel)
        os.close(writer)
        shown = self.ctl('--source', 'kernel', '--code', 'selinux.denied')
        self.assertIn('bluetoothd [bluetooth] was denied { create } on bluetooth_socket', shown.stdout)

    def test_failed_openrc_services_are_recorded_once(self):
        openrc = self.work / 'openrc'
        openrc.mkdir()
        self.start('--openrc', str(openrc))
        (openrc / 'failed').mkdir()
        (openrc / 'failed' / 'bluetooth').symlink_to('/etc/init.d/bluetooth')
        records = self.wait_for(lambda r: any(x['code'] == 'service.failed' for x in r))
        failed = [x for x in records if x['code'] == 'service.failed']
        self.assertEqual([(x['source'], x['stage'], x['severity']) for x in failed], [('openrc', 'bluetooth', 'error')])
        (openrc / 'failed' / 'audiod').symlink_to('/etc/init.d/audiod')
        self.wait_for(lambda r: sum(x['code'] == 'service.failed' for x in r) == 2)
        self.stop()
        self.start('--openrc', str(openrc))
        time.sleep(0.5)
        self.assertEqual(sum(x['code'] == 'service.failed' for x in self.records()), 2)

    def test_full_disk_drops_events_and_recovers(self):
        if not shutil.which('unshare'):
            self.skipTest('unshare is not available')
        probe = subprocess.run(['unshare', '-rm', 'true'], capture_output=True)
        if probe.returncode:
            self.skipTest('user namespaces are not available')
        script = self.work / 'full.sh'
        script.write_text(f'''set -e
mount -t tmpfs -o size=64k none "{self.directory.parent / 'tiny'}"
"{self.bin / 'loggerd'}" --socket "{self.socket}" --directory "{self.directory.parent / 'tiny'}/log" --sync-ms 10 2>"{self.work / 'stderr'}" &
pid=$!
while [ ! -S "{self.socket}" ]; do sleep 0.01; done
dd if=/dev/zero of="{self.directory.parent / 'tiny'}/filler" bs=4k count=100 2>/dev/null || true
"{self.bin / 'logger_send'}" --flood 50 "$(printf 'z%.0s' $(seq 1 300))" >/dev/null
sleep 0.2
OPENWAVE_LOGGER_SOCKET="{self.socket}" "{self.bin / 'logger_send'}" 1 test.while_full full >/dev/null
sleep 0.2
rm "{self.directory.parent / 'tiny'}/filler"
"{self.bin / 'logger_send'}" 1 test.after_full recovered >/dev/null
sleep 0.3
kill $pid
wait $pid || true
cat "{self.directory.parent / 'tiny'}"/log/*.jsonl > "{self.work / 'out.jsonl'}"
''')
        (self.directory.parent / 'tiny').mkdir()
        result = subprocess.run(['unshare', '-rm', 'sh', str(script)], env=self.env, capture_output=True, text=True,
                                timeout=30)
        self.assertEqual(result.returncode, 0, result.stderr)
        records = []
        for line in (self.work / 'out.jsonl').read_text().splitlines():
            try:
                records.append(json.loads(line))
            except json.JSONDecodeError:
                pass
        codes = [x['code'] for x in records]
        self.assertIn('logger.storage', codes)
        self.assertIn('test.after_full', codes)
        storage = next(x for x in records if x['code'] == 'logger.storage')
        self.assertGreater(storage['storage_lost'], 0)
        self.assertIn('cannot store events', (self.work / 'stderr').read_text())


if __name__ == '__main__':
    unittest.main()
