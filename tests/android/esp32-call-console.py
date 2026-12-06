"""Local serial bridge for real-esp32-call-e2e.mjs; raw logs stay in build/."""
import argparse
from collections import deque
from datetime import datetime
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
import html
import json
from pathlib import Path
import queue
import threading
import time

import serial
from serial.tools import list_ports
from sms_pdu import newest_sms


class Console:
    def __init__(self, port, serial_number=None):
        self.port, self.serial_number = port, serial_number
        self.lines = deque(maxlen=1500)
        self.commands = None
        self.lock = threading.Lock()
        self.stop = threading.Event()
        self.sms_response = None

    def device(self):
        for item in list_ports.comports():
            if (item.vid, item.pid) != (0x1a86, 0x55d3):
                continue
            if self.serial_number:
                if item.serial_number == self.serial_number:
                    return item
            elif item.device.upper() == self.port.upper():
                return item
        return None

    def submit(self, command):
        with self.lock:
            if self.commands is None:
                return False
            self.commands.put(command)
            return True

    def state(self):
        with self.lock:
            return {'port': self.port, 'connected': self.commands is not None,
                    'lines': list(self.lines)[-180:]}

    def read_sms(self):
        with self.lock:
            if self.commands is None:
                return 'offline', None
            if self.sms_response is not None:
                return 'busy', None
            response = self.sms_response = queue.Queue(maxsize=65)
            self.commands.put('sms')
        pdus = []
        end = time.monotonic() + 7
        try:
            while time.monotonic() < end:
                try:
                    line = response.get(timeout=max(0, end - time.monotonic()))
                except queue.Empty:
                    break
                if line == 'END':
                    return 'ok', newest_sms(pdus)
                if line in ('BUSY', 'ERROR'):
                    return line.lower(), None
                if line.startswith('PDU ') and len(pdus) < 64:
                    pdus.append(line[4:])
            return 'timeout', None
        finally:
            with self.lock:
                self.sms_response = None

    def take_sms_line(self, line):
        marker = line.find('VOICE_SMS_')
        if marker < 0:
            return False
        # SMS lines are consumed here even if the reader timed out. They never
        # enter the persistent serial log or the public diagnostic snapshots.
        with self.lock:
            if self.sms_response is not None:
                try:
                    self.sms_response.put_nowait(line[marker + len('VOICE_SMS_'):])
                except queue.Full:
                    pass
        return True

    def capture(self, log, retry=1):
        while not self.stop.is_set():
            port = None
            try:
                device = self.device()
                if device is not None:
                    port = serial.Serial()
                    port.port, port.baudrate, port.timeout = device.device, 115200, .2
                    port.dtr = port.rts = False
                    port.write_timeout = 1
                    port.open()
                    commands, buffer = queue.Queue(), bytearray()
                    with self.lock:
                        self.port, self.serial_number = device.device, device.serial_number
                        self.commands = commands
                    while not self.stop.is_set():
                        try:
                            command = commands.get_nowait()
                        except queue.Empty:
                            pass
                        else:
                            port.write((command + '\r\n').encode())
                        buffer.extend(port.read(min(port.in_waiting or 1, 4096)))
                        while b'\n' in buffer:
                            raw, _, buffer = buffer.partition(b'\n')
                            text = raw.decode('utf-8', errors='replace').strip('\r')
                            if not text.strip():
                                continue
                            if self.take_sms_line(text):
                                continue
                            line = datetime.now().isoformat() + ' ' + text
                            log.write(line + '\n')
                            log.flush()
                            with self.lock:
                                self.lines.append(line)
            except serial.SerialException:
                pass  # Windows invalidates the handle on unplug; reopen after enumeration.
            finally:
                with self.lock:
                    self.commands = None  # Never replay an old session's commands on reconnect.
                if port is not None:
                    try:
                        port.close()
                    except OSError:
                        pass
            self.stop.wait(retry)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--port', default='COM13')
    parser.add_argument('--serial-number', help='CH343 USB serial number, also used if Windows changes the COM number')
    parser.add_argument('--http-port', type=int, default=18889)
    args = parser.parse_args()
    console = Console(args.port, args.serial_number)
    Path('build').mkdir(exist_ok=True)

    def reader():
        with Path('build/esp32-real-call-live.log').open('a', encoding='utf-8') as log:
            console.capture(log)

    class Handler(BaseHTTPRequestHandler):
        def sms_page(self, message='', code=200):
            page = ('<!doctype html><meta charset="utf-8"><title>语音对讲 · 本机短信</title>'
                    '<h1>语音对讲 · 本机短信</h1><p>请在设备空闲时读取。</p>'
                    '<form method="post" action="/sms"><button>读取最新短信</button></form>'
                    f'<pre style="white-space:pre-wrap">{html.escape(message)}</pre>')
            self.send_response(code)
            self.send_header('Content-Type', 'text/html; charset=utf-8')
            self.send_header('Cache-Control', 'no-store')
            self.send_header('X-Frame-Options', 'DENY')
            self.end_headers()
            self.wfile.write(page.encode())

        def sms_local(self):
            host = f'127.0.0.1:{args.http_port}'
            return self.headers.get('Host') == host and self.headers.get('Origin') in (None, f'http://{host}')

        def do_GET(self):
            if self.path == '/sms':
                if self.sms_local(): self.sms_page()
                else: self.send_error(403)
                return
            data = json.dumps(console.state(), ensure_ascii=False).encode()
            self.send_response(200)
            self.send_header('Content-Type', 'application/json; charset=utf-8')
            self.end_headers()
            self.wfile.write(data)

        def do_POST(self):
            if self.path == '/sms':
                if not self.sms_local():
                    self.send_error(403)
                    return
                result, message = console.read_sms()
                text = {'ok': '没有收到可显示的短信。', 'busy': '设备正忙，请稍后再试。',
                        'offline': '设备串口未连接。', 'error': '模组读取短信失败。',
                        'timeout': '设备没有回复，请确认已刷入临时短信版固件。'}[result]
                if message:
                    date, body = message
                    text = date.strftime('%Y-%m-%d %H:%M:%S %z') + '\n\n' + body
                self.sms_page(text, 200 if result == 'ok' else 503)
                return
            try:
                size = int(self.headers.get('Content-Length', '0'))
                if not 0 < size <= 128:
                    raise ValueError('Invalid command size')
                command = json.loads(self.rfile.read(size)).get('command')
                if command not in ('i', 'cmd ring', 'cmd answer', 'cmd reject', 'cmd close', 'modem restart', 'wifi setup'):
                    raise ValueError('Unknown command')
            except (ValueError, AttributeError):
                self.send_error(400)
                return
            if not console.submit(command):
                self.send_error(503, 'ESP32 serial port is offline')
                return
            self.send_response(200)
            self.end_headers()
            self.wfile.write(b'{"queued":true}')

        def log_message(self, *args):
            pass

    worker = threading.Thread(target=reader, daemon=True)
    try:
        with ThreadingHTTPServer(('127.0.0.1', args.http_port), Handler) as server:
            worker.start()
            print(f'ESP32 call console ready http://127.0.0.1:{args.http_port}', flush=True)
            try:
                server.serve_forever()
            except KeyboardInterrupt:
                pass
    finally:
        console.stop.set()
        if worker.is_alive():
            worker.join(timeout=2)


if __name__ == '__main__':
    main()
