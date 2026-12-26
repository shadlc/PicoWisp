"""Offline regression for the PowerShell transfer driver and the test peer."""
import subprocess
import threading
from pathlib import Path
from peer import Server, TestPeer


class LoopbackProxy(TestPeer):
    def parse_request(self):
        if not super().parse_request():
            return False
        if not self.path.startswith('http://test.invalid/'):
            return False
        self.path = self.path.removeprefix('http://test.invalid')
        return True

    def do_GET(self):
        if self.server.corrupt:
            self.block = b'x' + self.block[1:]
        super().do_GET()


def test_transfers():
    with Server(('127.0.0.1', 0), LoopbackProxy) as server:
        server.peer = '127.0.0.1'
        threading.Thread(target=server.serve_forever, daemon=True).start()
        script = Path(__file__).with_name('upload.ps1')
        try:
            for path, flags, flows, corrupt in [('/upload', '', 3, False), ('/download?count=1', '-Download', 3, False),
                                               ('/', '-Duplex', 6, False), ('/', '-Duplex', 6, True)]:
                server.corrupt = corrupt
                command = (f"$ErrorActionPreference='Stop'; $r = & ./upload.ps1 -Endpoint 'http://test.invalid{path}' "
                           f"-ProxyPort {server.server_port} -Flows 3 -MiB 1 {flags}; "
                           f"if ($r.Flows -ne {flows} -or $r.KiBps -le 0) {{ throw 'Invalid result' }}")
                result = subprocess.run(['pwsh', '-NoProfile', '-Command', command], cwd=script.parent,
                                        capture_output=True, timeout=30)
                if corrupt:
                    if not result.returncode or b'zero-filled' not in result.stderr:
                        raise RuntimeError('Corrupt download was not rejected as expected', result.stderr)
                elif result.returncode:
                    raise RuntimeError(result.stderr)
                print(path, flags, 'corrupt' if corrupt else 'valid', 'passed')
        finally:
            server.shutdown()


if __name__ == '__main__':
    test_transfers()
