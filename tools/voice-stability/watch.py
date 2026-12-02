"""Keep a local voice intercom test running and review results without a model."""

import argparse
from datetime import datetime, timezone
import hashlib
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
import json
import msvcrt
import os
from pathlib import Path
import re
import shutil
import subprocess
import threading
import time
from urllib.request import urlopen
import uuid


HERE = Path(__file__).resolve().parent
ROOT = HERE.parent.parent
WEB = 'https://voice.2811.top/index2.html'
BRIDGE = 'http://127.0.0.1:18892/'
POLL = 8
MAX_GAP = 90
CREATION_FLAGS = subprocess.CREATE_NO_WINDOW
BOOT = re.compile(r'Guru Meditation|Brownout detector|\brst:0x|Interrupt wdt timeout|Entering gdb stub')
FAULT = re.compile(r'Ringbuffer.*full|Cannot start peer worker|Failed to allocate memory|Error create task.*afe_open|VOICE_AFE: start result=-|网络状态: 已断开|wifi:state:.*-> init')


def stamp(value=None):
    return datetime.fromtimestamp(time.time() if value is None else value, timezone.utc).isoformat()


def epoch(value):
    return datetime.fromisoformat(value.replace('Z', '+00:00')).timestamp()


def read_json(path):
    try:
        return json.loads(path.read_text(encoding='utf-8-sig'))
    except (OSError, ValueError):
        return None


def write_json(path, value):
    swap = path.with_suffix('.next')
    swap.write_text(json.dumps(value, ensure_ascii=False), encoding='utf-8')
    for attempt in range(5):
        try:
            swap.replace(path)
            return
        except PermissionError:
            if attempt == 4:
                raise
            time.sleep(.05)


def fingerprint(value):
    return hashlib.sha256(value.encode()).hexdigest()[:20]


def concise(text):
    return re.sub(r'[\x00-\x1f\x7f]', ' ', str(text).split('\n')[0])[:240]


def failure_reasons(report):
    for row in report.get('rounds', []):
        if not row.get('pass'):
            yield row['name'].split('. ', 1)[-1], concise(row.get('reason') or '未通过')
        for signal in row.get('firmware', []):
            # Recoverable handshake retries are diagnosed by the outcome and
            # RTP watchdog. Panics and audio buffer faults invalidate the run.
            if BOOT.search(signal) or FAULT.search(signal):
                yield 'ESP32', concise(signal[27:])
    for key in ('runnerErrors', 'serviceOutages', 'idleEvents'):
        for item in report.get(key, []):
            yield '测试环境', concise(item.get('reason') or item.get('kind') or key)
    if report.get('interruption'):
        yield '测试进程', concise(report['interruption'])


def clean_batch(report, changed=False):
    return (not changed and report.get('phase') == 'complete' and report.get('rounds')
            and all(r.get('pass') for r in report['rounds']) and not any(failure_reasons(report)))


def transition(state, good, started, finished, target, pause):
    was_probe = state['mode'] == 'recheck'
    if not good:
        state.update(mode='soak', verified=0, last_good=None, resume_at=None)
    elif was_probe:
        state.update(mode='idle', resume_at=finished + pause)
    else:
        if state['last_good'] is None or started - state['last_good'] > MAX_GAP:
            state['verified'] = 0
        state['verified'] += max(0, finished - started)
        state['last_good'] = finished
        if state['verified'] >= target:
            state.update(mode='idle', resume_at=finished + pause)
            return True
    return False


class Watch:
    def __init__(self, args):
        self.args = args
        self.home = args.state_dir.resolve()
        self.home.mkdir(parents=True, exist_ok=True)
        self.lock = (self.home / 'watch.lock').open('a+b')
        self.lock.seek(0)
        msvcrt.locking(self.lock.fileno(), msvcrt.LK_NBLCK, 1)
        self.path = self.home / 'state.json'
        self.state = read_json(self.path) or dict(mode='soak', verified=0, last_good=None, resume_at=None,
                                                checks=[], issues=[], queue={}, batch=0, counts=[0, 0],
                                                started=stamp(), since_review=[0, 0])
        self.state.setdefault('since_review', [0, 0])
        self.state.setdefault('client_counts', {'edge': self.state['counts'].copy()})
        self.adopt = args.adopt.resolve() if args.adopt else None
        self.proc = None
        self.previous = self.state.get('worker')
        self.report_path = self.adopt
        self.active = None
        self.client = None
        self.last_sample = None
        self.last_console = 0
        self.serial_cursor = 0
        self.throttled_until = 0
        self.invalid = False
        self.next_review = self.state.get('next_review') or time.time() + args.review_minutes * 60
        self.web_version = ''
        self.revision = ''
        self.firmware = args.firmware
        self.online = False
        self.maintenance = False
        self.view = b'{}'
        self.outage = False
        if self.state.get('updated'):
            self.reset()
        self.publish()

    def reset(self):
        self.invalid = True
        transition(self.state, False, 0, 0, 0, 0)

    def issue(self, scenario, reason, report=None):
        reason = concise(reason)
        key = fingerprint(self.revision + '|' + scenario + '|' + re.sub(r'\d{3,}', '#', reason))
        incidents = self.state['issues']
        previous = next((i for i in incidents if i['key'] == key), None)
        if previous:
            incidents.remove(previous)
        incidents.append(dict(at=stamp(), scenario=scenario, reason=reason, key=key,
                              count=(previous['count'] if previous else 0) + 1,
                              report=str(report) if report else None))
        del incidents[:-120]

    def save(self):
        self.state['next_review'] = self.next_review
        self.state['updated'] = stamp()
        write_json(self.path, self.state)

    def enqueue(self, key, text):
        attempts = self.state['queue']
        if not self.args.thread or key in attempts:
            return
        # Persist the attempt before invoking the CLI; a crashed requester
        # must not send the same message again on restart.
        attempts[key] = {'status': 'attempted', 'at': stamp()}
        self.save()
        cli = self.args.codex
        args = [cli, 'queue', '--thread', self.args.thread, '--message', text]
        if cli.lower().endswith('.ps1'):
            args = ['powershell.exe', '-NoProfile', '-ExecutionPolicy', 'Bypass', '-File', *args]
        try:
            with (self.home / 'queue.log').open('ab') as log:
                result = subprocess.run(args, cwd=ROOT, stdout=log, stderr=log, timeout=30,
                                        creationflags=CREATION_FLAGS)
            attempts[key]['status'] = 'queued' if result.returncode == 0 else f'failed:{result.returncode}'
        except (OSError, subprocess.TimeoutExpired):
            attempts[key]['status'] = 'failed'
        self.save()

    def review(self, now):
        fresh = [i for i in self.state['issues'] if i['key'] not in self.state['queue']]
        passed, failed = self.state['since_review']
        self.state['since_review'] = [0, 0]
        self.next_review = now + self.args.review_minutes * 60
        self.state['checks'].append(dict(at=stamp(now), mode=self.state['mode'], passed=passed,
                                        failed=failed, online=self.online, active=self.active,
                                        new_issues=len(fresh), verified=self.state['verified']))
        del self.state['checks'][:-720]
        if self.args.thread and fresh:
            text = '语音对讲每小时检查发现新问题：' + '；'.join(
                f"{i['scenario']}：{i['reason']}（{i['report'] or '见本机状态页'}）" for i in fresh[:8])
            text += (f'。状态页 http://127.0.0.1:{self.args.port}/ 。请先看证据并复现；有修复就验证、提交 Git，'
                     '涉及固件才在设备空闲并暂停拨测后刷机。继续按原定多日测试。')
            key = fresh[0]['key']
            for i in fresh[1:8]:
                self.state['queue'][i['key']] = {'status': 'bundled', 'at': stamp(now), 'with': key}
            self.enqueue(key, text)

    def poll_console(self, now):
        try:
            with urlopen(BRIDGE, timeout=3) as response:
                data = json.load(response)
            for line in data.get('lines', []):
                parts = line.split(' ', 1)
                try:
                    at = epoch(parts[0])
                except ValueError:
                    continue
                if at <= self.serial_cursor:
                    continue
                self.serial_cursor = at
                if len(parts) > 1 and (BOOT.search(parts[1]) or FAULT.search(parts[1])):
                    self.reset()
                    self.issue('ESP32 串口', re.sub(r'^\w \(\d+\) ', '', parts[1]), self.report_path)
            self.online = bool(data.get('connected')) and now - self.serial_cursor < 30
        except (OSError, ValueError):
            self.online = False
        if self.online:
            self.last_console = now
            self.outage = False
        elif now - self.last_console >= 30 and not self.outage:
            self.reset()
            self.issue('测试环境', 'COM13 连接或设备日志中断超过 30 秒', self.report_path)
            self.outage = True

    def update_versions(self):
        image = self.home / 'firmware.sha256'
        firmware = image.read_text(encoding='utf-8-sig').strip() if image.is_file() else self.args.firmware
        if not re.fullmatch(r'[0-9a-fA-F]{64}', firmware):
            raise ValueError('firmware.sha256 must contain the flashed image SHA-256')
        with urlopen(WEB, timeout=8) as response:
            web = hashlib.sha256(response.read()).hexdigest()
        changed = bool(self.web_version) and (web != self.web_version or firmware != self.firmware)
        self.web_version, self.firmware = web, firmware
        self.revision = f'{firmware}:{web}'
        return changed

    def launch(self, now):
        if self.update_versions():
            self.reset()
        self.invalid = False
        self.state['batch'] += 1
        number = self.state['batch']
        self.client = 'android' if self.args.android_serial and number % 2 == 0 else 'edge'
        direction = (number - 1) // (2 if self.args.android_serial else 1) % 2
        folder = self.home / f'{number:05}-{datetime.now():%Y%m%d-%H%M%S}'
        folder.mkdir()
        self.report_path = folder / 'report.json'
        self.state['report'] = str(self.report_path)
        self.stop_file = folder / 'stop'
        argv = [self.args.node, str(HERE / 'edge.mjs'), '--live']
        env = dict(os.environ, VOICE_TEST_EDGE_ONLY='1', VOICE_TEST_ROUNDS='16', VOICE_TEST_MINUTES='60',
                   VOICE_TEST_END=stamp(now + self.args.long_minutes * 60 + 900),
                   VOICE_TEST_STOP_FILE=str(self.stop_file), VOICE_TEST_REPORT=str(self.report_path),
                   VOICE_TEST_HOURLY=str(folder / 'checks.jsonl'), VOICE_TEST_LONG_MS=str(int(self.args.long_minutes * 60000)),
                   VOICE_TEST_LONG_DIRECTION='edge' if direction else 'device', VOICE_TEST_STOP_ON_PANIC='1',
                   VOICE_TEST_FIRMWARE=self.firmware, VOICE_TEST_SILENT_AUDIO=str(ROOT / 'build/edge-silent-input.wav'))
        if self.client == 'android':
            android = self.state.setdefault('android', {})
            # Exercise the whole matrix first, then alternate both half-hour directions.
            hold = 15 if not android.get('last_batch') else 1800
            argv = [self.args.node, str(ROOT / 'tests/android/real-esp32-call-e2e.mjs'), '--real-device', self.args.device,
                    '--hold-seconds', str(hold), '--long-direction', 'app' if direction else 'device', '--background-and-screen-off']
            env.update(VOICE_TEST_ADB=self.args.adb, VOICE_TEST_SERIAL=self.args.android_serial,
                       VOICE_TEST_AVD=self.args.android_avd, VOICE_TEST_CONSOLE=BRIDGE, VOICE_TEST_OUTPUT=str(folder),
                       VOICE_TEST_PLAYWRIGHT=str(ROOT / 'build/radar-browser-tools/node_modules/playwright'))
        with (folder / 'runner.log').open('wb') as stream:
            self.proc = subprocess.Popen(argv, cwd=ROOT, env=env, stdout=stream, stderr=subprocess.STDOUT,
                                         creationflags=CREATION_FLAGS)
        self.state['worker'] = {'pid': self.proc.pid, 'stop': str(self.stop_file)}
        self.seen = 0
        self.active = '正在启动 Android App' if self.client == 'android' else '正在启动 Edge'
        self.last_sample = None
        self.save()

    def inspect(self, report):
        current = report.get('current') or {}
        self.active = current.get('name') or '通话用例间隔'
        self.last_sample = (current.get('samples') or [self.last_sample])[-1]
        rounds = report.get('rounds', [])
        client = report.get('client', 'edge')
        counts = self.state['client_counts'].setdefault(client, [0, 0])
        if client == 'android' and report.get('appVersion'):
            self.state.setdefault('android', {}).update(version=report['appVersion'], api=report.get('androidApi'))
        for row in rounds[self.seen:]:
            index = 0 if row.get('pass') else 1
            self.state['counts'][index] += 1
            counts[index] += 1
            self.state['since_review'][index] += 1
            self.state['last_case'] = {k: row.get(k) for k in ('name', 'start', 'pass', 'reason', 'holdMs', 'winner')}
            for scenario, reason in failure_reasons({'rounds': [row]}):
                self.issue(scenario, reason, self.report_path)
                self.reset()
        self.seen = len(rounds)

    def complete(self, report, now, adopted=False):
        report = report or {}
        self.inspect(report)
        for scenario, reason in failure_reasons({k: v for k, v in report.items() if k != 'rounds'}):
            self.issue(scenario, reason, self.report_path)
        if not adopted and report.get('phase') != 'complete' and not self.maintenance:
            self.issue('测试进程', '该批未完成全部场景（' + report.get('phase', '没有报告') + '）', self.report_path)
        try:
            changed = False if adopted else self.update_versions()
        except (OSError, ValueError):
            changed = True
        good = not adopted and not self.invalid and clean_batch(report, changed)
        finished = epoch(report['finished']) if report.get('finished') else now
        started = epoch(report['started']) if report.get('started') else finished
        if changed:
            self.issue('测试环境', '网页或固件版本发生变化，或无法核对线上版本', self.report_path)
        reached = transition(self.state, good, started, finished, self.args.hours * 3600, self.args.pause_hours * 3600)
        self.state['last_batch'] = dict(at=stamp(finished), good=bool(good), report=str(self.report_path),
                                        phase=report.get('phase'), adopted=adopted, client=self.client)
        if self.client == 'android':
            self.state.setdefault('android', {})['last_batch'] = self.state['last_batch']
        self.state.pop('worker', None)
        self.state.pop('report', None)
        if adopted:
            self.previous = None
        self.proc = self.report_path = self.active = None
        self.throttled_until = now + (0 if good or adopted else 60)
        self.save()
        if reached:
            self.enqueue(f'milestone-{self.state["batch"]}', f'语音对讲已累计验证 {self.args.hours:g} 小时正常，暂停拨测并保持设备开机，{self.args.pause_hours:g} 小时后复测。状态页 http://127.0.0.1:{self.args.port}/ 。')

    def publish(self):
        now = time.time()
        self.view = json.dumps(dict(updated=stamp(now), started=self.state['started'], mode=(
            'maintenance' if self.maintenance else 'adopt' if self.adopt else self.state['mode']),
            verified=self.state['verified'], target=self.args.hours * 3600, online=self.online, active=self.active,
            next_review=stamp(self.next_review), resume_at=stamp(self.state['resume_at']) if self.state['resume_at'] else None,
            counts=self.state['counts'], sample=self.last_sample, last_case=self.state.get('last_case'),
            client=self.client, client_counts=self.state['client_counts'], android_enabled=bool(self.args.android_serial),
            android=self.state.get('android', {}),
            last_batch=self.state.get('last_batch'), issues=self.state['issues'][-30:][::-1],
            checks=self.state['checks'][-72:][::-1], firmware=self.firmware, web=self.web_version,
            queue_enabled=bool(self.args.thread), queue=list(self.state['queue'].values())[-10:][::-1]), ensure_ascii=False).encode()

    def serve(self):
        watch = self
        class Handler(BaseHTTPRequestHandler):
            def do_GET(self):
                if self.path == '/api/status':
                    body, kind = watch.view, 'application/json'
                elif self.path == '/':
                    body, kind = (HERE / 'index.html').read_bytes(), 'text/html; charset=utf-8'
                else:
                    self.send_error(404)
                    return
                self.send_response(200)
                self.send_header('Content-Type', kind)
                self.send_header('Content-Length', str(len(body)))
                self.send_header('Cache-Control', 'no-store')
                self.end_headers()
                self.wfile.write(body)

            def log_message(self, *_):
                pass

        server = ThreadingHTTPServer(('127.0.0.1', self.args.port), Handler)
        threading.Thread(target=server.serve_forever, daemon=True).start()
        last = self.last_console = self.serial_cursor = time.time()
        self.seen = 0
        if self.adopt and self.state.get('report') == str(self.adopt):
            last_case = self.state.get('last_case') or {}
            rounds = (read_json(self.adopt) or {}).get('rounds', [])
            self.seen = next((i + 1 for i, row in enumerate(rounds) if row.get('start') == last_case.get('start')
                              and row.get('name') == last_case.get('name')), 0)
        try:
            self.update_versions()
        except (OSError, ValueError):
            pass
        while not (self.home / 'stop').exists() or self.proc or self.adopt or self.previous:
            now = time.time()
            if now - last > MAX_GAP or now < last:
                self.reset()
                self.issue('测试环境', '监测时间中断（休眠、关机或时钟变化），连续正常时间重新计算')
                if self.proc:
                    self.stop_file.touch()
            last = now
            self.maintenance = (self.home / 'maintenance').exists() or (self.home / 'stop').exists()
            self.poll_console(now)
            if self.previous and not self.adopt:
                self.takeover()
            elif self.adopt:
                report = read_json(self.adopt) or {}
                self.inspect(report)
                if report.get('finished'):
                    self.complete(report, now, adopted=True)
                    self.adopt = None
                elif now > self.args.adopt_deadline:
                    if self.previous and not self.worker_alive(self.previous['pid']):
                        self.issue('测试进程', '前一批意外退出，未留下完整报告', self.adopt)
                        self.complete(report, now, adopted=True)
                        self.adopt = None
                    else:
                        self.active = '前一批未正常收尾，需确认旧进程已退出'
            elif self.proc:
                report = read_json(self.report_path)
                if report:
                    self.inspect(report)
                if self.maintenance:
                    self.stop_file.touch()
                    self.reset()
                if self.proc.poll() is not None:
                    self.complete(report, now)
            elif not self.maintenance and self.online and now >= self.throttled_until:
                if self.state['mode'] == 'idle' and now >= self.state['resume_at']:
                    self.state['mode'] = 'recheck'
                if self.state['mode'] != 'idle':
                    try:
                        self.launch(now)
                    except (OSError, ValueError) as error:
                        self.reset()
                        self.throttled_until = now + 60
                        self.issue('测试环境', f'无法启动测试：{error}')
            if now >= self.next_review:
                self.review(now)
            self.save()
            self.publish()
            time.sleep(POLL)

    def takeover(self):
        # Ask the old test to exit, and wait until its PID is no longer live.
        Path(self.previous['stop']).touch()
        if not self.worker_alive(self.previous['pid']):
            self.previous = None
            self.state.pop('worker', None)
            self.issue('测试环境', '监督程序重启，上一批未计入连续时间')
        else:
            self.active = '等待上一批测试退出，避免同时呼叫'

    @staticmethod
    def worker_alive(pid):
        result = subprocess.run(['tasklist.exe', '/FI', f'PID eq {int(pid)}', '/FO', 'CSV', '/NH'],
                                capture_output=True, timeout=5, creationflags=CREATION_FLAGS)
        return result.returncode != 0 or result.stdout.lstrip().startswith(b'"')


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--state-dir', type=Path, default=ROOT / 'build/voice-stability')
    parser.add_argument('--port', type=int, default=18894)
    parser.add_argument('--node', required=True)
    parser.add_argument('--firmware', required=True)
    parser.add_argument('--thread', default=os.environ.get('CODEX_THREAD_ID'))
    parser.add_argument('--codex', default=shutil.which('codex.ps1') or shutil.which('codex') or 'codex')
    parser.add_argument('--hours', type=float, default=10)
    parser.add_argument('--pause-hours', type=float, default=3)
    parser.add_argument('--review-minutes', type=float, default=60)
    parser.add_argument('--long-minutes', type=float, default=30)
    parser.add_argument('--adopt', type=Path)
    parser.add_argument('--adopt-deadline', type=epoch, default=float('inf'))
    parser.add_argument('--android-serial', help='Dedicated ADB emulator serial, e.g. emulator-5560')
    parser.add_argument('--android-avd', default='VoiceStability_API35')
    parser.add_argument('--adb', default='F:/android/sdk/platform-tools/adb.exe')
    parser.add_argument('--device', default='189833342344184')
    args = parser.parse_args()
    if min(args.hours, args.pause_hours, args.review_minutes) <= 0 or args.long_minutes < .5:
        parser.error('time intervals must be positive, and long calls at least 30 seconds')
    if args.thread:
        args.thread = str(uuid.UUID(args.thread))
    Watch(args).serve()


if __name__ == '__main__':
    main()
