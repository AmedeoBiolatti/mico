"""A page of a headless Chrome, shared by the web checks that need a browser."""
import base64
import json
import os
import socket
import struct
import time
import urllib.request


class Page:
    """One page of a headless Chrome, spoken to over the DevTools protocol in real time: the
    page's socket to the daemon is a network round trip, which a virtual clock outruns."""

    def __init__(self, port, url):
        req = urllib.request.Request(f'http://127.0.0.1:{port}/json/new?about:blank', method='PUT')
        target = json.load(urllib.request.urlopen(req, timeout=10))
        host, _, path = target['webSocketDebuggerUrl'][len('ws://'):].partition('/')
        self.sock = socket.create_connection((host.split(':')[0], int(host.split(':')[1])), timeout=30)
        key = base64.b64encode(os.urandom(16)).decode()
        self.sock.sendall((f'GET /{path} HTTP/1.1\r\nHost: {host}\r\nUpgrade: websocket\r\nConnection: Upgrade\r\n'
                           f'Sec-WebSocket-Key: {key}\r\nSec-WebSocket-Version: 13\r\n\r\n').encode())
        self.buf = b''
        while b'\r\n\r\n' not in self.buf:
            self.buf += self.sock.recv(65536)
        self.buf = self.buf.split(b'\r\n\r\n', 1)[1]
        self.next_id = 0
        self.call('Page.enable')

    def _frame(self):
        def need(n):
            while len(self.buf) < n:
                chunk = self.sock.recv(1 << 20)
                if not chunk:
                    raise EOFError('the browser went away')
                self.buf += chunk
        message = b''
        while True:
            need(2)
            fin, op, n, at = self.buf[0] & 0x80, self.buf[0] & 0x0F, self.buf[1] & 0x7F, 2
            if n == 126:
                need(4)
                n, at = struct.unpack_from('>H', self.buf, 2)[0], 4
            elif n == 127:
                need(10)
                n, at = struct.unpack_from('>Q', self.buf, 2)[0], 10
            need(at + n)
            payload, self.buf = self.buf[at:at + n], self.buf[at + n:]
            if op in (0, 1, 2):
                message += payload
                if fin:
                    return message

    def call(self, method, **params):
        self.next_id += 1
        data = json.dumps({'id': self.next_id, 'method': method, 'params': params}).encode()
        mask, n = os.urandom(4), len(data)
        head = bytes([0x81]) + (bytes([0x80 | n]) if n < 126 else bytes([0x80 | 126]) + struct.pack('>H', n)
                                if n < 65536 else bytes([0x80 | 127]) + struct.pack('>Q', n))
        self.sock.sendall(head + mask + bytes(b ^ mask[i % 4] for i, b in enumerate(data)))
        while True:
            m = json.loads(self._frame())
            if m.get('id') == self.next_id:
                return m.get('result', {})

    def eval(self, expression):
        r = self.call('Runtime.evaluate', expression=expression, returnByValue=True, awaitPromise=True)
        return r.get('result', {}).get('value')

    def open(self, url, width, height, touch):
        self.call('Emulation.setDeviceMetricsOverride', width=width, height=height, deviceScaleFactor=1, mobile=touch)
        self.call('Emulation.setEmulatedMedia', features=[{'name': 'pointer', 'value': 'coarse' if touch else 'fine'}])
        self.call('Page.navigate', url=url)

    def wait(self, expression, seconds=15):
        end = time.monotonic() + seconds
        while time.monotonic() < end:
            if self.eval(expression):
                return True
            time.sleep(0.1)
        return False

    def dom(self):
        return self.eval('document.documentElement.outerHTML')
