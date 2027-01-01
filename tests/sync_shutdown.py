"""Stop a test-only IPC server while a loopback account request is blocked."""
import argparse
import tempfile
import threading
import time
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from pathlib import Path

from ipc_regression import launch

received = threading.Event()
release = threading.Event()


class Relay(BaseHTTPRequestHandler):
    def do_POST(self):
        assert self.path == '/api/ani/providers'
        self.rfile.read(int(self.headers['Content-Length']))
        received.set()
        release.wait(6)
        try:
            self.send_response(503)
            self.end_headers()
        except OSError:
            pass

    def log_message(self, *args):
        pass


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument('--build', default='out/Debug')
    build = Path(parser.parse_args().build).resolve()
    if 'ANIPARSER_SYNC_TEST:BOOL=ON' not in (build / 'CMakeCache.txt').read_text():
        parser.error('test-only ANIPARSER_SYNC_TEST=ON required')
    with tempfile.TemporaryDirectory() as temp, ThreadingHTTPServer(('127.0.0.1', 0), Relay) as relay:
        root = Path(temp)
        threading.Thread(target=relay.serve_forever, daemon=True).start()
        with (root / 'server.log').open('w') as log:
            proc, client = launch(build / 'src/server/aniparser_server', root / 'ipc.sock',
                                  root / 'data', log, False,
                                  {'ANIPARSER_SYNC_TEST_URL': f'http://127.0.0.1:{relay.server_port}'})
            try:
                client.socket.sendall(b'{"id":1,"method":"getAuthProviders"}\n')
                assert received.wait(3), 'request did not reach local relay'
                start = time.monotonic()
                proc.terminate()
                assert proc.wait(timeout=9) == 0
                elapsed = time.monotonic() - start
                print(f'Shutdown with a blocked account request: {elapsed:.3f}s')
                assert elapsed < 3, 'IPC shutdown waited for the relay'
            finally:
                release.set()
                client.close()
                if proc.poll() is None:
                    proc.kill()
                    proc.wait()
                relay.shutdown()


if __name__ == '__main__':
    main()
