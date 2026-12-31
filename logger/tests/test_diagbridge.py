#!/usr/bin/env python3
import os
from pathlib import Path
import select
import shutil
import socket
import subprocess
import sys
import tempfile
import threading
import time
import unittest

SOURCE = Path(__file__).resolve().parents[1]
COMPILER = os.environ.get('CC', 'cc')
BUSYBOX = Path(os.environ.get('OPENWAVE_HOST_BUSYBOX', '/usr/bin/busybox'))
FLAGS = ['-std=gnu11', '-O2', '-Wall', '-Wextra', '-Werror']
SANDBOX = r'''
import os, subprocess, sys
root = sys.argv[1]
def mount(*arguments):
    subprocess.run(['mount', *arguments], check=True)
mount('-t', 'tmpfs', 'tmpfs', root + '/tmp')
mount('-t', 'proc', 'proc', root + '/proc')
for node in ('null', 'zero', 'urandom', 'tty'):
    mount('--bind', '/dev/' + node, root + '/dev/' + node)
mount('-t', 'devpts', '-o', 'newinstance,ptmxmode=0666', 'devpts', root + '/dev/pts')
os.chroot(root)
os.chdir('/')
os.execv('/bin/diagshell', ['diagshell'])
'''


def read_until(source, buffer, needle, timeout=10):
    deadline = time.monotonic() + timeout
    while needle not in buffer:
        left = deadline - time.monotonic()
        if left <= 0 or not select.select([source], [], [], left)[0]:
            raise AssertionError(f'timed out waiting for {needle!r}; got {bytes(buffer[-800:])!r}')
        data = source.recv(65536) if isinstance(source, socket.socket) else os.read(source, 65536)
        if not data:
            raise AssertionError(f'closed while waiting for {needle!r}; got {bytes(buffer[-800:])!r}')
        buffer += data
    end = buffer.index(needle) + len(needle)
    taken = bytes(buffer[:end])
    del buffer[:end]
    return taken


class Relay(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.build = Path(tempfile.mkdtemp(prefix='diagbridge-bin-'))
        subprocess.run([COMPILER, *FLAGS, str(SOURCE / 'diagbridge.c'), '-o', str(cls.build / 'diagbridge')], check=True)

    @classmethod
    def tearDownClass(cls):
        shutil.rmtree(cls.build, ignore_errors=True)

    def setUp(self):
        work = Path(tempfile.mkdtemp(prefix='diagbridge-test-'))
        self.addCleanup(shutil.rmtree, work, ignore_errors=True)
        self.path = work / 'shell.sock'
        self.server = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
        self.addCleanup(self.server.close)
        self.server.bind(str(self.path))
        self.server.listen(4)
        self.master, self.slave = os.openpty()
        self.closed = False
        self.addCleanup(self.hang_up)
        self.process = subprocess.Popen([str(self.build / 'diagbridge'), '--device', os.ttyname(self.slave),
                                         '--socket', str(self.path)], stderr=subprocess.DEVNULL)
        self.addCleanup(self.process.wait, 5)
        self.addCleanup(self.process.terminate)
        self.port = bytearray()

    def hang_up(self):
        if not self.closed:
            self.closed = True
            os.close(self.master)
            os.close(self.slave)

    def shell(self):
        self.assertTrue(select.select([self.server], [], [], 10)[0], 'no shell was requested')
        connection = self.server.accept()[0]
        self.addCleanup(connection.close)
        return connection

    def received(self, connection, size):
        data = bytearray()
        deadline = time.monotonic() + 10
        while len(data) < size and select.select([connection], [], [], max(0, deadline - time.monotonic()))[0]:
            chunk = connection.recv(65536)
            if not chunk:
                break
            data += chunk
        return bytes(data)

    def test_a_connection_asks_for_a_shell_without_any_command(self):
        shell = self.shell()
        shell.sendall(b'openwave:/tmp$ ')
        read_until(self.master, self.port, b'openwave:/tmp$ ')

    def test_bytes_pass_both_ways_without_telnet_negotiation(self):
        shell = self.shell()
        os.write(self.master, b'\xff\xfb\x01ls\r\n\xff\xfa\x1f\x00\x50\x00\x18\xff\xf0pwd\r\x00x\x03\t')
        self.assertEqual(self.received(shell, 10), b'ls\rpwd\rx\x03\t')
        shell.sendall(b'a\xffb\r\n')
        read_until(self.master, self.port, b'a\xff\xffb\r\n')

    def test_a_new_shell_replaces_one_that_exits(self):
        first = self.shell()
        time.sleep(1.2)
        first.close()
        second = self.shell()
        second.sendall(b'fresh$ ')
        read_until(self.master, self.port, b'fresh$ ')

    def test_a_shell_that_ends_at_once_waits_for_enter(self):
        self.shell().close()
        read_until(self.master, self.port, b'press Enter to try again')
        self.assertFalse(select.select([self.server], [], [], 1)[0], 'the relay restarted the shell by itself')
        os.write(self.master, b'abc\r\n')
        shell = self.shell()
        os.write(self.master, b'id\r')
        self.assertEqual(self.received(shell, 3), b'id\r')

    def test_disconnecting_closes_the_shell(self):
        shell = self.shell()
        self.hang_up()
        self.assertTrue(select.select([shell], [], [], 10)[0])
        self.assertEqual(shell.recv(100), b'')

    def test_a_large_paste_and_a_flood_arrive_whole(self):
        shell = self.shell()
        pasted = b''.join(b'%06d;' % i for i in range(20000))
        sent = 0
        arrived = bytearray()
        os.set_blocking(self.master, False)
        deadline = time.monotonic() + 30
        while len(arrived) < len(pasted) and time.monotonic() < deadline:
            writable = [self.master] if sent < len(pasted) else []
            readable, writable, _ = select.select([shell], writable, [], 1)
            if writable:
                sent += os.write(self.master, pasted[sent:sent + 1024])
            if readable:
                arrived += shell.recv(65536)
        self.assertEqual(bytes(arrived), pasted)
        shell.setblocking(False)
        sent = 0
        self.port.clear()
        deadline = time.monotonic() + 30
        while len(self.port) < len(pasted) and time.monotonic() < deadline:
            writable = [shell] if sent < len(pasted) else []
            readable, writable, _ = select.select([self.master], writable, [], 1)
            if writable:
                sent += shell.send(pasted[sent:sent + 4096])
            if readable:
                self.port += os.read(self.master, 65536)
        self.assertEqual(bytes(self.port), pasted)


@unittest.skipUnless(BUSYBOX.is_file() and b'ld-linux' not in BUSYBOX.read_bytes()[:4096],
                     'a statically linked busybox is needed')
class Shell(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.root = Path(tempfile.mkdtemp(prefix='diagshell-root-'))
        for name in ('bin', 'dev/pts', 'etc', 'proc', 'sys', 'tmp', 'var/log/openwave',
                     'System/Applications/com.openwave.files', 'Data'):
            (cls.root / name).mkdir(parents=True)
        for node in ('null', 'zero', 'urandom', 'tty'):
            (cls.root / 'dev' / node).touch()
        (cls.root / 'dev/ptmx').symlink_to('pts/ptmx')
        shutil.copy2(BUSYBOX, cls.root / 'bin/busybox')
        subprocess.run([COMPILER, *FLAGS, '-static', str(SOURCE / 'diagshell.c'), '-o', str(cls.root / 'bin/diagshell')],
                       check=True)
        subprocess.run([COMPILER, *FLAGS, '-static', '-I', str(SOURCE), '-I', str(SOURCE / 'include'),
                        f'-DOPENWAVE_LOGGER_DIRECTORY="/var/log/openwave"',
                        *(str(SOURCE / name) for name in ('loggerctl.c', 'record.c', 'query.c')),
                        '-o', str(cls.root / 'bin/loggerctl')], check=True)
        subprocess.run([COMPILER, *FLAGS, '-static', str(SOURCE / 'halfctl.c'), '-o', str(cls.root / 'bin/halfctl')],
                       check=True)
        for applet in (SOURCE / 'diagshell.applets').read_text().split():
            (cls.root / 'bin' / applet).symlink_to('busybox')
        shutil.copy2(SOURCE / 'diagshell.passwd', cls.root / 'etc/passwd')
        record = '{"v":1,"boot":"%s","code":"%s"}\n'
        (cls.root / 'var/log/openwave/current.jsonl').write_text(
            record % ('01234567-89ab-cdef-0123-456789abcdef', 'logged.now')
            + record % ('ffffffff-ffff-ffff-ffff-ffffffffffff', 'logged.before'))
        (cls.root / 'System/Applications/com.openwave.files/private').write_text('app-secret\n')
        (cls.root / 'Data/private').write_text('data-secret\n')

    @classmethod
    def tearDownClass(cls):
        shutil.rmtree(cls.root, ignore_errors=True)

    def setUp(self):
        self.socket, child = socket.socketpair()
        self.process = subprocess.Popen(
            ['unshare', '--map-root-user', '--mount', '--pid', '--fork', '--kill-child', sys.executable, '-I', '-c',
             SANDBOX, str(self.root)], stdin=child, stdout=child, stderr=subprocess.PIPE,
            env={**os.environ, 'OPENWAVE_BOOT_ID': '0123456789abcdef0123456789abcdef'})
        child.close()
        self.addCleanup(self.finish)
        self.buffer = bytearray()
        read_until(self.socket, self.buffer, b'openwave:~')

    def finish(self):
        self.socket.close()
        if self.process.poll() is None:
            self.process.kill()
        self.process.wait(5)
        self.process.stderr.close()

    def run_line(self, line):
        self.socket.sendall(line.encode() + b'; echo "d""one:$?:end"\r')
        text = read_until(self.socket, self.buffer, b'done:')
        status = read_until(self.socket, self.buffer, b':end')
        return int(status[:-4]), text.decode(errors='replace')

    def test_ordinary_commands_work(self):
        status, text = self.run_line('cd /bin && pwd && ls | head -3 && id -u')
        self.assertEqual(status, 0, text)
        self.assertIn('/bin\r\n', text)
        status, text = self.run_line('echo hello > /tmp/note && cat /tmp/note && stty size')
        self.assertEqual(status, 0, text)
        self.assertIn('hello\r\n24 80', text)

    def test_loggerctl_shows_this_boot_without_proc(self):
        status, text = self.run_line('loggerctl | cat')
        self.assertEqual(status, 0, text)
        self.assertIn('logged.now', text)
        self.assertNotIn('logged.before', text)
        status, text = self.run_line('loggerctl --boot all > /tmp/all && grep -c logged /tmp/all')
        self.assertEqual(status, 0, text)
        self.assertIn('2\r\n', text)
        status, text = self.run_line('loggerctl status')
        self.assertEqual(status, 0, text)
        self.assertIn('not visible here', text)

    def answer_halfctl(self, *answers):
        path = self.root / 'var/half.sock'
        listener = socket.socket(socket.AF_UNIX)
        listener.bind(str(path))
        listener.listen()
        self.addCleanup(path.unlink)
        self.addCleanup(listener.close)
        requests = []

        def serve():
            for answer in answers:
                connection = listener.accept()[0]
                with connection:
                    requests.append(connection.recv(200))
                    connection.sendall(answer)

        thread = threading.Thread(target=serve, daemon=True)
        thread.start()
        return requests

    def test_halfctl_shows_the_answer_and_its_exit_code(self):
        requests = self.answer_halfctl(b'HALF 1\n\x1b[31mred\x07\n\0\0', b'no such thing\n\0\x02', b'half an ans')
        status, text = self.run_line('halfctl inspect audio')
        self.assertEqual(status, 0, text)
        self.assertIn('HALF 1\r\n?[31mred?\r\n', text)
        self.assertEqual(self.run_line('halfctl stream')[0], 2)
        status, text = self.run_line('halfctl status | cat; halfctl')
        self.assertIn('not complete', text)
        self.assertEqual(requests, [b'inspect audio\n', b'stream\n', b'status\n'])

    def test_halfctl_without_half_and_with_bad_words(self):
        status, text = self.run_line('halfctl status')
        self.assertEqual(status, 1, text)
        self.assertIn('HALF does not answer', text)
        for words in ('', 'a b c', '"$(printf \'status\\nstream\')"', '$(printf %70s x | tr " " x)'):
            status, text = self.run_line('halfctl ' + words)
            self.assertEqual(status, 2, words)
            self.assertIn('This shell can only look', text)

    def test_proc_and_sys_cannot_be_read(self):
        for line in ('ls /proc', 'cat /proc/version', 'cat /proc/self/status', 'ls /sys',
                     'cat /proc/sys/kernel/random/boot_id'):
            status, text = self.run_line(line)
            self.assertNotEqual(status, 0, f'{line}: {text}')

    def test_application_and_data_folders_cannot_be_read_even_if_present(self):
        for line in ('ls /System/Applications', 'cat /System/Applications/com.openwave.files/private',
                     'cat /Data/private', 'ls /Data', 'ls /', 'cat /proc/self/root/Data/private',
                     'ln -s /Data/private /tmp/link && cat /tmp/link', 'cp /Data/private /tmp/copy'):
            status, text = self.run_line(line)
            self.assertNotEqual(status, 0, line)
            self.assertNotIn('-secret', text, line)
        status, _ = self.run_line('echo x > /var/log/openwave/current.jsonl')
        self.assertNotEqual(status, 0)
        status, _ = self.run_line('cp /bin/busybox /tmp/sh && /tmp/sh -c true')
        self.assertNotEqual(status, 0)

    def test_ctrl_c_stops_a_command(self):
        self.socket.sendall(b'echo began; sleep 60\r')
        read_until(self.socket, self.buffer, b'began\r\n')
        time.sleep(0.3)
        self.socket.sendall(b'\x03')
        status, text = self.run_line('echo back')
        self.assertEqual(status, 0, text)

    def test_exit_ends_the_helper(self):
        self.socket.sendall(b'exit\r')
        self.assertEqual(self.process.wait(10), 0)

    def test_closing_the_connection_kills_the_shell(self):
        self.socket.sendall(b'echo began; sleep 60\r')
        read_until(self.socket, self.buffer, b'began\r\n')
        self.socket.close()
        self.assertEqual(self.process.wait(10), 0)


if __name__ == '__main__':
    unittest.main()
