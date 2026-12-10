import os
import socket
import subprocess
import tempfile
import unittest
from pathlib import Path

HERE = Path(__file__).resolve().parent
SOURCE = HERE.parent
UID = os.getuid()


class IdentityRegistrarTest(unittest.TestCase):
    def setUp(self):
        self.temp = tempfile.TemporaryDirectory()
        self.addCleanup(self.temp.cleanup)
        base = Path(self.temp.name)
        self.runtime = base / 'run'
        self.proc = base / 'proc'
        self.runtime.mkdir(mode=0o755)
        self.proc.mkdir()
        self.socket_path = base / 'identity.sock'
        self.client = base / 'register-service-identity'
        self.service_exe = base / 'com.openwave.promptd' / 'bin' / 'promptd'
        self.service_exe.parent.mkdir(parents=True)
        self.service_exe.write_text('')
        defines = [f'-DOPENWAVE_RUNTIME_DIR="{self.runtime}"', f'-DOPENWAVE_PROC_DIR="{self.proc}"',
                   f'-DOPENWAVE_OWNER_UID={UID}', f'-DOPENWAVE_SOCKET_PATH="{self.socket_path}"',
                   f'-DOPENWAVE_ROOT_SERVICE_UID={UID}', f'-DOPENWAVE_OCEAN_UID={UID}',
                   f'-DOPENWAVE_DIAGNOSTICS_UID={UID}', f'-DOPENWAVE_CLIENT_EXECUTABLE="{self.client}"',
                   f'-DOPENWAVE_IDLE_MILLISECONDS=3000', f'-DOPENWAVE_SERVICES_DIR="{base}"']
        self.server = base / 'openwave-identityd'
        subprocess.run(['cc', '-Wall', '-Werror', *defines, '-o', str(self.server), str(SOURCE / 'identityd.c'),
                        str(SOURCE / 'services.c')], check=True)
        subprocess.run(['cc', '-Wall', '-Werror', *defines, '-o', str(self.client),
                        str(SOURCE / 'register-service-identity.c'), str(SOURCE / 'services.c')], check=True)
        listener = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
        listener.bind(str(self.socket_path))
        listener.listen(8)
        self.listener = listener
        self.addCleanup(listener.close)
        self.daemon = subprocess.Popen(['sh', '-c', f'LISTEN_PID=$$ LISTEN_FDS=1 exec {self.server}'],
                                       pass_fds=[listener.fileno()], preexec_fn=lambda: os.dup2(listener.fileno(), 3))
        self.addCleanup(self.daemon.kill)
        self.service_pid = 40001

    def fake_process(self, pid, cgroup, uid=UID, exe=None, start=777):
        directory = self.proc / str(pid)
        directory.mkdir(exist_ok=True)
        (directory / 'cgroup').write_text(f'0::{cgroup}\n')
        (directory / 'status').write_text(f'Name:\tx\nUid:\t{uid}\t{uid}\t{uid}\t{uid}\n')
        stat_fields = ['S'] + ['0'] * 18 + [str(start)]
        (directory / 'stat').write_text(f'{pid} (x) ' + ' '.join(stat_fields) + '\n')
        link = directory / 'exe'
        if link.is_symlink():
            link.unlink()
        link.symlink_to(exe if exe else self.service_exe)

    def run_client(self, args, cgroup='/system.slice/com.openwave.promptd.service', service_cgroup=None, service_uid=UID,
                   service_exe=None, name='promptd'):
        process = subprocess.Popen(['sh', '-c', f'read go; exec {self.client} {" ".join(args)}'],
                                   stdin=subprocess.PIPE, env={'MAINPID': str(self.service_pid), 'PATH': os.environ['PATH']},
                                   stderr=subprocess.PIPE)
        self.fake_process(process.pid, cgroup, exe=self.client)
        self.fake_process(self.service_pid, service_cgroup or cgroup, uid=service_uid, exe=service_exe)
        process.stdin.write(b'go\n')
        process.stdin.close()
        process.wait(timeout=10)
        return process.returncode

    def record(self):
        return self.runtime / 'promptd.pid.identity'

    def test_registers_and_invalidates(self):
        self.assertEqual(self.run_client(['promptd'], cgroup=f'/user.slice/user-{UID}.slice/user@{UID}.service/app.slice/com.openwave.promptd.service'), 0)
        fields = self.record().read_text().split()
        self.assertEqual(fields[:3], [str(self.service_pid), str(UID), '777'])
        self.assertEqual(self.record().stat().st_mode & 0o777, 0o644)
        self.assertEqual(self.run_client(['--invalidate', 'promptd'], cgroup=f'/user.slice/user-{UID}.slice/user@{UID}.service/app.slice/com.openwave.promptd.service'), 0)
        self.assertFalse(self.record().exists())

    def test_rejects_caller_outside_unit_cgroup(self):
        self.assertNotEqual(self.run_client(['promptd'], cgroup='/user.slice/other.service'), 0)
        self.assertFalse(self.record().exists())

    def test_rejects_claimed_pid_in_other_cgroup(self):
        good = f'/user.slice/user-{UID}.slice/user@{UID}.service/app.slice/com.openwave.promptd.service'
        self.assertNotEqual(self.run_client(['promptd'], cgroup=good, service_cgroup='/system.slice/evil.service'), 0)
        self.assertFalse(self.record().exists())

    def test_rejects_wrong_executable(self):
        good = f'/user.slice/user-{UID}.slice/user@{UID}.service/app.slice/com.openwave.promptd.service'
        other = Path(self.temp.name) / 'other'
        other.write_text('')
        self.assertNotEqual(self.run_client(['promptd'], cgroup=good, service_exe=other), 0)
        self.assertFalse(self.record().exists())

    def test_rejects_wrong_uid(self):
        good = f'/user.slice/user-{UID}.slice/user@{UID}.service/app.slice/com.openwave.promptd.service'
        self.assertNotEqual(self.run_client(['promptd'], cgroup=good, service_uid=UID + 1), 0)
        self.assertFalse(self.record().exists())

    def test_rejects_unknown_service(self):
        self.assertNotEqual(self.run_client(['nonexistent']), 0)

    def test_requires_mainpid(self):
        process = subprocess.run([str(self.client), 'promptd'], env={'PATH': os.environ['PATH']}, capture_output=True)
        self.assertNotEqual(process.returncode, 0)


if __name__ == '__main__':
    unittest.main()
