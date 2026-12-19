"""Keep a local voice intercom test running and review results without a model."""

import argparse
from datetime import datetime, timezone
import hashlib
from http.client import HTTPException
import json
import msvcrt
import os
from pathlib import Path
import re
import subprocess
import sys
import time
from urllib.request import ProxyHandler, Request, build_opener
import uuid


HERE = Path(__file__).resolve().parent
ROOT = HERE.parent.parent
sys.path.insert(0, str(HERE))
from voice_rotation import batch_plan
from codex_queue import default_cli, deliver
LOCAL_WEB = ROOT / 'audio_server/src/main/resources/static/index2.html'
WEB = 'https://voice.2811.top/index2.html'
STATUS_PAGE = 'http://127.0.0.1:18891/#stability'
MODE_LABELS = {'soak': '连续拨测', 'idle': '计划空闲观察', 'recheck': '间隔后复测',
               'maintenance': '维护暂停', 'adopt': '等待当前批次完成'}
BRIDGE = 'http://127.0.0.1:18892/'
# Keep loopback on the PC and use the same direct route as the Edge dialer.
open_direct = build_opener(ProxyHandler({})).open
POLL = 8
MAX_GAP = 90
CREATION_FLAGS = subprocess.CREATE_NO_WINDOW
RESET_BANNER = re.compile(r'\brst:0x')
CRASH = re.compile(r'Guru Meditation|Brownout detector|Interrupt wdt timeout|Entering gdb stub')
FAULT = re.compile(r'Ringbuffer.*full|Cannot start peer worker|Failed to allocate memory|Error create task.*afe_open|VOICE_AFE: start result=-')
LINK_FAULT = re.compile(r'网络状态: 已断开|wifi:state:.*-> init|USB interface lost IP/link')


def stamp(value=None):
    return datetime.fromtimestamp(time.time() if value is None else value, timezone.utc).isoformat()


def epoch(value):
    return datetime.fromisoformat(value.replace('Z', '+00:00')).timestamp()


def read_json(path):
    try:
        return json.loads(path.read_text(encoding='utf-8-sig'))
    except (OSError, ValueError):
        return None


def read_report(path):
    try:
        return read_json(path)
    except MemoryError:
        # A transient allocation failure while reading a worker snapshot must
        # not take down the supervisor or interrupt the active call.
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


def serial_fault(line, planned=False):
    return CRASH.search(line) or FAULT.search(line) or (
        not planned and (LINK_FAULT.search(line) or RESET_BANNER.search(line)))


def failure_reasons(report):
    for row in report.get('rounds', []):
        if not row.get('pass'):
            yield row['name'].split('. ', 1)[-1], concise(row.get('reason') or '未通过')
        for signal in row.get('firmware', []):
            # Recoverable handshake retries are diagnosed by the outcome and
            # RTP watchdog. Panics and audio buffer faults invalidate the run.
            if serial_fault(signal):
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
        self.dashboard = self.home / 'dashboard.json'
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
        self.console_probe_sent = False
        self.console_probe_at = 0
        self.serial_cursor = 0
        self.throttled_until = 0
        self.invalid = False
        self.next_review = self.state.get('next_review') or time.time() + args.review_minutes * 60
        if self.state['checks']:
            last_review = epoch(self.state['checks'][-1]['at'])
            self.next_review = min(self.next_review, last_review + args.review_minutes * 60)
        self.web_version = ''
        self.revision = ''
        self.firmware = args.firmware
        self.online = False
        self.maintenance = False
        self.serial_paused = False
        self.outage = False
        self.restart_cursor = None
        resume_observation = getattr(args, 'resume_observation', False)
        if resume_observation or getattr(args, 'resume_between_batches', False):
            self.resume_between_batches(observation=resume_observation)
        if self.state.get('updated') and self.restart_cursor is None:
            self.reset()
        self.publish()

    def resume_between_batches(self, *, observation=False):
        view = read_json(self.dashboard) or {}
        mode = 'idle' if observation else 'soak'
        if (self.previous or self.adopt or not view.get('online') or view.get('active')
                or view.get('mode') != mode or self.state['mode'] != mode
                or not (self.state.get('last_batch') or {}).get('good')
                or any((self.home / name).exists() for name in ('stop', 'maintenance'))):
            return
        if observation and (not self.state['resume_at'] or self.state['verified'] < self.args.hours * 3600):
            return
        try:
            cursor = epoch(view['updated']) - POLL
            age = time.time() - cursor
            if age < 0 or (not observation and age >= 30):
                return
            self.update_versions()
            if (self.firmware, self.web_version) == (view['firmware'], view['web']):
                self.restart_cursor = cursor
        except (OSError, ValueError, KeyError):
            pass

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
        attempts[key]['status'] = deliver(self.args.codex, self.args.thread, text, ROOT, self.home / 'queue.log')
        self.save()
        return attempts[key]['status']

    def review(self, now):
        fresh = [i for i in self.state['issues'] if i['key'] not in self.state['queue']]
        passed, failed = self.state['since_review']
        self.state['since_review'] = [0, 0]
        self.next_review = now + self.args.review_minutes * 60
        mode = self.mode()
        self.state['checks'].append(dict(at=stamp(now), mode=mode, passed=passed,
                                        failed=failed, online=self.online, active=self.active,
                                        new_issues=len(fresh), verified=self.state['verified']))
        del self.state['checks'][:-720]
        periodic = self.args.report_every_review and (mode != 'idle' or passed or failed)
        if not self.args.thread or (not fresh and not periodic):
            return

        title = '检查发现新异常' if fresh else '定时汇报'
        transport = ' 4G USB ' if getattr(self.args, 'transport', None) == 'usb' else ''
        text = (f'语音对讲{transport}{title}：本周期通过 {passed} 项、失败 {failed} 项；'
                f'设备{"在线" if self.online else "离线"}；{MODE_LABELS[mode]}，'
                f'连续通过批次累计 {self.state["verified"] / 3600:.2f}/{self.args.hours:g} 小时。')
        if self.active:
            text += f'当前：{self.active}。'
        if mode == 'idle' and self.state['resume_at']:
            local = datetime.fromtimestamp(self.state['resume_at']).strftime('%m-%d %H:%M')
            text += f'计划复测：{local}（本机时间）。'
        selected = fresh[:8]
        if selected:
            text += '新异常：' + '；'.join(
                f"{i['scenario']}：{i['reason']}（{i['report'] or '见本机状态页'}）" for i in selected) + '。'
            text += ('请先看证据并复现；有修复就验证、提交 Git，涉及固件才在设备空闲并暂停拨测后刷机。'
                     '继续按原定多日测试。')
        else:
            text += '本周期无新增异常，简短回报即可。'
        text += f' 状态页 {STATUS_PAGE} 。'

        key = f'review-{int(now)}'
        for i in selected:
            self.state['queue'][i['key']] = {'status': 'bundled', 'at': stamp(now), 'with': key}
        status = self.enqueue(key, text)
        if selected and status != 'queued':
            for i in selected:
                self.state['queue'][i['key']]['status'] = status
            self.save()

    def poll_console(self, now):
        # Maintenance is only safe to treat as planned after the caller exits.
        planned = self.maintenance and not (self.proc or self.adopt or self.previous)
        if planned and not self.serial_paused:
            self.reset()
        saw_line = False
        try:
            with open_direct(BRIDGE, timeout=3) as response:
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
                saw_line = True
                if len(parts) > 1 and serial_fault(parts[1], planned):
                    self.reset()
                    self.issue('ESP32 串口', re.sub(r'^\w \(\d+\) ', '', parts[1]), self.report_path)
            connected = bool(data.get('connected'))
            silence = now - self.serial_cursor
            # A planned maintenance pause deliberately stops active probes.
            # The serial bridge connection itself is then the authoritative
            # health signal; an idle console is not an offline device.
            self.online = connected and (planned or silence < 30)
            detail = '设备没有新串口日志' if connected else '串口桥未连接设备'
            if self.console_probe_sent and not saw_line:
                detail = '设备未在主动探活后产生新串口日志'
            if saw_line:
                self.console_probe_sent = False
                self.console_probe_at = 0
            # An idle device can legitimately stop printing for more than 30
            # seconds. Ask the bridge for a read-only status dump before
            # turning that silence into an outage. A healthy response arrives
            # as new serial lines on the next poll.
            if (connected and not planned and not self.outage
                    and silence >= 20 and not self.console_probe_sent):
                probe = Request(BRIDGE, data=b'{"command":"i"}',
                                headers={'Content-Type': 'application/json'}, method='POST')
                try:
                    with open_direct(probe, timeout=3) as response:
                        response.read()
                    self.console_probe_sent = True
                    self.console_probe_at = now
                    detail = '设备没有新串口日志，已主动探活并等待响应'
                except (OSError, ValueError, HTTPException) as error:
                    self.console_probe_sent = True
                    self.console_probe_at = now
                    detail = f'主动串口探活失败：{concise(error)}'
        except (OSError, ValueError, HTTPException) as error:
            self.online = False
            detail = f'本机串口桥请求失败：{concise(error)}'
        if self.online or planned or self.serial_paused:
            # Give the bridge the normal recovery window after maintenance.
            self.last_console = now
            self.outage = False
        elif (not (self.console_probe_sent and now - self.console_probe_at < 20)
              and now - self.last_console >= 30 and not self.outage):
            self.reset()
            self.issue('测试环境', f'COM13 监测中断超过 30 秒（{detail}）', self.report_path)
            self.outage = True
        self.serial_paused = planned

    def update_versions(self):
        image = self.home / 'firmware.sha256'
        firmware = image.read_text(encoding='utf-8-sig').strip() if image.is_file() else self.args.firmware
        if not re.fullmatch(r'[0-9a-fA-F]{64}', firmware):
            raise ValueError('firmware.sha256 must contain the flashed image SHA-256')
        try:
            if self.args.web_source == 'local':
                web = hashlib.sha256(LOCAL_WEB.read_bytes()).hexdigest()
            else:
                with open_direct(WEB, timeout=8) as response:
                    web = hashlib.sha256(response.read()).hexdigest()
        except (OSError, HTTPException) as error:
            label = '本地网页' if self.args.web_source == 'local' else '线上网页'
            raise OSError(f'无法读取{label}：{concise(error)}') from error
        changed = bool(self.web_version) and (web != self.web_version or firmware != self.firmware)
        self.web_version, self.firmware = web, firmware
        self.revision = f'{firmware}:{web}'
        return changed

    def next_batch(self):
        return batch_plan(self.state['batch'] + 1, bool(self.args.android_serial),
                          bool(self.state.get('android', {}).get('last_batch')), self.args.long_minutes)

    def launch(self, now):
        if self.update_versions():
            self.reset()
        self.invalid = False
        plan = self.next_batch()
        number = self.state['batch'] = plan['number']
        self.client = plan['client']
        direction = plan['direction']
        folder = self.home / f'{number:05}-{datetime.now():%Y%m%d-%H%M%S}'
        folder.mkdir()
        self.report_path = folder / 'report.json'
        self.state['report'] = str(self.report_path)
        self.stop_file = folder / 'stop'
        argv = [self.args.node, str(HERE / 'edge.mjs')]
        if self.args.web_source == 'online':
            argv.append('--live')
        env = dict(os.environ, VOICE_TEST_EDGE_ONLY='1', VOICE_TEST_ROUNDS=str(plan['short_cases'] or 16), VOICE_TEST_MINUTES='60',
                   VOICE_TEST_END=stamp(now + self.args.long_minutes * 60 + 900),
                   VOICE_TEST_STOP_FILE=str(self.stop_file), VOICE_TEST_REPORT=str(self.report_path),
                   VOICE_TEST_HOURLY=str(folder / 'checks.jsonl'), VOICE_TEST_LONG_MS=str(round(plan['hold_seconds'] * 1000)),
                   VOICE_TEST_LONG_DIRECTION='edge' if direction == 'edge' else 'device', VOICE_TEST_STOP_ON_PANIC='1',
                   VOICE_TEST_FIRMWARE=self.firmware, VOICE_TEST_SILENT_AUDIO=str(ROOT / 'build/edge-silent-input.wav'))
        if self.client == 'android':
            # Exercise the whole matrix first, then alternate both half-hour directions.
            argv = [self.args.node, str(ROOT / 'tests/android/real-esp32-call-e2e.mjs'), '--real-device', self.args.device,
                    '--hold-seconds', str(plan['hold_seconds']), '--long-direction', 'app' if direction == 'android' else 'device',
                    '--background-and-screen-off']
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
        except (OSError, ValueError) as error:
            changed = True
            self.issue('测试环境', f'版本核对失败：{concise(error)}', self.report_path)
        else:
            if changed:
                self.issue('测试环境', '网页或固件版本发生变化', self.report_path)
        good = not adopted and not self.invalid and clean_batch(report, changed)
        finished = epoch(report['finished']) if report.get('finished') else now
        started = epoch(report['started']) if report.get('started') else finished
        transition(self.state, good, started, finished, self.args.hours * 3600, self.args.pause_hours * 3600)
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

    def mode(self):
        return 'maintenance' if self.maintenance else 'adopt' if self.adopt else self.state['mode']

    def publish(self):
        now = time.time()
        write_json(self.dashboard, dict(updated=stamp(now), started=self.state['started'], mode=self.mode(),
            verified=self.state['verified'], target=self.args.hours * 3600, online=self.online, active=self.active,
            next_review=stamp(self.next_review), resume_at=stamp(self.state['resume_at']) if self.state['resume_at'] else None,
            counts=self.state['counts'], sample=self.last_sample, last_case=self.state.get('last_case'),
            client=self.client, client_counts=self.state['client_counts'], android_enabled=bool(self.args.android_serial),
            android=self.state.get('android', {}),
            next_batch=self.next_batch(),
            last_batch=self.state.get('last_batch'), issues=self.state['issues'][-30:][::-1],
            checks=self.state['checks'][-72:][::-1], firmware=self.firmware, web=self.web_version,
            transport=getattr(self.args, 'transport', None),
            queue_enabled=bool(self.args.thread), queue=list(self.state['queue'].values())[-10:][::-1]))

    def run(self):
        last = time.time()
        self.serial_cursor = self.restart_cursor or last
        self.last_console = max(self.serial_cursor, last - POLL)
        self.seen = 0
        if self.adopt and self.state.get('report') == str(self.adopt):
            last_case = self.state.get('last_case') or {}
            rounds = (read_report(self.adopt) or {}).get('rounds', [])
            self.seen = next((i + 1 for i, row in enumerate(rounds) if row.get('start') == last_case.get('start')
                              and row.get('name') == last_case.get('name')), 0)
        if self.restart_cursor is None:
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
                report = read_report(self.adopt) or {}
                if report:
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
                report = read_report(self.report_path)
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
    parser.add_argument('--node', required=True)
    parser.add_argument('--firmware', required=True)
    parser.add_argument('--transport', choices=('usb',), help='Label the 4G USB voice campaign separately')
    parser.add_argument('--thread', default=os.environ.get('CODEX_THREAD_ID'))
    parser.add_argument('--codex', default=default_cli())
    parser.add_argument('--hours', type=float, default=10)
    parser.add_argument('--pause-hours', type=float, default=3)
    parser.add_argument('--review-minutes', type=float, default=60)
    parser.add_argument('--report-every-review', action='store_true',
                        help='Notify Codex after every review, even if no new issue was found')
    parser.add_argument('--long-minutes', type=float, default=30)
    parser.add_argument('--adopt', type=Path)
    parser.add_argument('--adopt-deadline', type=epoch, default=float('inf'))
    parser.add_argument('--resume-between-batches', action='store_true',
                        help='Keep the streak on a planned restart after a clean batch, if versions still match')
    parser.add_argument('--resume-observation', action='store_true',
                        help='After a planned PC restart, resume an idle schedule whose test target was already met')
    parser.add_argument('--android-serial', help='Dedicated ADB emulator serial, e.g. emulator-5560')
    parser.add_argument('--android-avd', default='VoiceStability_API35')
    parser.add_argument('--adb', default='F:/android/sdk/platform-tools/adb.exe')
    parser.add_argument('--device', default='189833342344184')
    parser.add_argument('--web-source', choices=('local', 'online'), default='local',
                        help='Page served by the Edge runner (default: repository page)')
    args = parser.parse_args()
    if min(args.hours, args.pause_hours, args.review_minutes) <= 0 or args.long_minutes < .5:
        parser.error('time intervals must be positive, and long calls at least 30 seconds')
    if args.thread:
        args.thread = str(uuid.UUID(args.thread))
    Watch(args).run()


if __name__ == '__main__':
    main()
