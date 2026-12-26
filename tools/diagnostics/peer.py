"""Temporary HTTP peer for PicoWisp regression runs. No disk or Internet access."""
import argparse
import ipaddress
import time
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer


class TestPeer(BaseHTTPRequestHandler):
    block = bytes(65536)
    timeout = 75

    def log_message(self, *args):
        pass

    def do_GET(self):
        prefix = '/download?count='
        size = self.path.removeprefix(prefix)
        if not self.path.startswith(prefix) or not size.isascii() or not size.isdigit() or len(size) > 2 or not 1 <= int(size) <= 64:
            return self.send_error(400)
        self.send_response(200)
        self.send_header('Content-Length', str(int(size) << 20))
        self.send_header('Cache-Control', 'no-store')
        self.end_headers()
        try:
            for _ in range(int(size) * 16):
                self.wfile.write(self.block)
        except ConnectionError:
            pass  # Timed downloads can end before the last block.

    def do_POST(self):
        length = self.headers.get('Content-Length', '')
        if self.path != '/upload' or not length.isascii() or not length.isdigit() or len(length) > 8 or not 1 <= int(length) <= 16 << 20:
            return self.send_error(400)
        remaining = int(length)
        while remaining:
            chunk = self.rfile.read(min(remaining, len(self.block)))
            if not chunk or chunk != self.block[:len(chunk)]:
                return self.send_error(400)
            remaining -= len(chunk)
        reply = ('{"length":%d}' % int(length)).encode()
        self.send_response(200)
        self.send_header('Content-Type', 'application/json')
        self.send_header('Content-Length', str(len(reply)))
        self.end_headers()
        self.wfile.write(reply)


class Server(ThreadingHTTPServer):
    request_queue_size = 24
    allow_reuse_address = False

    def verify_request(self, request, address):
        return address[0] == self.peer


if __name__ == '__main__':
    parser = argparse.ArgumentParser()
    parser.add_argument('--bind', type=ipaddress.IPv4Address, required=True)
    parser.add_argument('--peer', type=ipaddress.IPv4Address, required=True)
    parser.add_argument('--port', type=int, default=18080)
    parser.add_argument('--seconds', type=int, default=180)
    args = parser.parse_args()
    nets = [ipaddress.ip_network(n) for n in ('10.0.0.0/8', '172.16.0.0/12', '192.168.0.0/16', '127.0.0.0/8')]
    if not any(args.bind in net and args.peer in net for net in nets) or not 1 <= args.seconds <= 900:
        parser.error('Use private LAN addresses or loopback and a duration of 1–900 seconds.')
    with Server((str(args.bind), args.port), TestPeer) as server:
        server.peer = str(args.peer)
        server.timeout = 1
        deadline = time.monotonic() + args.seconds
        print('Ready', flush=True)
        while time.monotonic() < deadline:
            server.handle_request()
