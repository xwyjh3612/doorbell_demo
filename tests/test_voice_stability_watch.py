import importlib.util
from hashlib import sha256
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
import io
import json
import os
from pathlib import Path
import socket
import subprocess
import sys
import tempfile
import threading
from types import SimpleNamespace
import unittest
from unittest.mock import patch
from urllib.error import URLError
from urllib.request import build_opener


if sys.platform != 'win32':
    raise unittest.SkipTest('The stability supervisor uses Windows file locking')


spec = importlib.util.spec_from_file_location(
    'voice_stability_watch', Path(__file__).resolve().parents[1] / 'tools/voice-stability/watch.py')
watch_module = importlib.util.module_from_spec(spec)
spec.loader.exec_module(watch_module)
from codex_queue import DAEMON_QUEUE_ERROR


class ReportReadTest(unittest.TestCase):
    def test_report_can_be_read_again_after_allocation_failure(self):
        report = {'phase': 'running', 'rounds': []}
        with tempfile.TemporaryDirectory() as directory:
            path = Path(directory) / 'report.json'
            path.write_text(json.dumps(report), encoding='utf-8')
            with patch.object(Path, 'read_text', side_effect=MemoryError):
                self.assertIsNone(watch_module.read_report(path))
            self.assertEqual(watch_module.read_report(path), report)


class SerialMaintenanceTest(unittest.TestCase):
    def setUp(self):
        directory = tempfile.TemporaryDirectory()
        self.addCleanup(directory.cleanup)
        self.watch = watch_module.Watch(SimpleNamespace(
            state_dir=Path(directory.name), adopt=None, firmware='a' * 64, review_minutes=60,
            hours=10, android_serial=None, thread=None, long_minutes=30))
        self.addCleanup(self.watch.lock.close)
        self.watch.last_console = self.watch.serial_cursor = 100
        self.watch.state['verified'] = 7200

    def poll(self, now, *, connected=False, lines=()):
        response = io.StringIO(json.dumps({'connected': connected, 'lines': lines}))
        with patch.object(watch_module, 'open_direct', return_value=response):
            self.watch.poll_console(now)

    def test_planned_bridge_stop_is_offline_without_an_alert(self):
        self.watch.maintenance = True
        with patch.object(watch_module, 'open_direct', side_effect=ConnectionRefusedError):
            for now in (108, 140, 240):
                self.watch.poll_console(now)
        self.assertFalse(self.watch.online)
        self.assertEqual(self.watch.state['issues'], [])
        self.assertEqual(self.watch.state['verified'], 0)

        reboot = watch_module.stamp(246) + ' rst:0x1 (POWERON)'
        self.poll(248, connected=True, lines=[reboot])
        self.assertTrue(self.watch.online)
        self.assertEqual(self.watch.state['issues'], [])

    def test_connected_idle_bridge_is_online_during_planned_maintenance(self):
        self.watch.maintenance = True
        self.poll(140, connected=True)
        self.assertTrue(self.watch.online)
        self.assertEqual(self.watch.state['issues'], [])
        self.assertEqual(self.watch.state['verified'], 0)

    def test_bridge_still_offline_after_maintenance_alerts_once(self):
        self.watch.maintenance = True
        self.poll(108)
        self.poll(240)
        self.watch.maintenance = False
        self.poll(248)
        self.poll(277)
        self.assertEqual(self.watch.state['issues'], [])
        self.poll(278)
        self.poll(330)
        self.assertEqual(len(self.watch.state['issues']), 1)
        self.assertEqual(self.watch.state['issues'][0]['count'], 1)

    def test_idle_serial_silence_is_probed_before_declaring_an_outage(self):
        status = io.StringIO(json.dumps({'connected': True, 'lines': []}))
        accepted = io.StringIO('')
        with patch.object(watch_module, 'open_direct', side_effect=[status, accepted]) as bridge:
            self.watch.poll_console(121)
        self.assertEqual(self.watch.state['issues'], [])
        self.assertTrue(self.watch.online)
        self.assertEqual(bridge.call_count, 2)
        self.assertEqual(bridge.call_args_list[1].args[0].data, b'{"command":"i"}')
        self.assertEqual(bridge.call_args_list[1].args[0].method, 'POST')

        self.poll(130, connected=True, lines=[watch_module.stamp(122) + ' esp>'])
        self.assertTrue(self.watch.online)
        self.assertEqual(self.watch.state['issues'], [])

    def test_unanswered_idle_probe_still_alerts_after_the_probe_window(self):
        status = io.StringIO(json.dumps({'connected': True, 'lines': []}))
        accepted = io.StringIO('')
        with patch.object(watch_module, 'open_direct', side_effect=[status, accepted]):
            self.watch.poll_console(121)
        self.assertEqual(self.watch.state['issues'], [])

        self.poll(152, connected=True)
        self.assertEqual(len(self.watch.state['issues']), 1)
        self.assertIn('未在主动探活后产生新串口日志', self.watch.state['issues'][0]['reason'])

    def test_maintenance_marker_does_not_hide_an_outage_during_a_call(self):
        self.watch.maintenance = True
        self.watch.proc = object()
        self.poll(131)
        self.assertEqual(len(self.watch.state['issues']), 1)
        self.assertEqual(self.watch.state['verified'], 0)

    def test_sim_reconnect_is_quiet_only_after_the_test_worker_exits(self):
        self.watch.maintenance = True
        self.watch.proc = object()
        link_loss = 'VOICE_USB_LINK: USB interface lost IP/link'
        self.poll(108, connected=True, lines=[watch_module.stamp(106) + ' ' + link_loss])
        self.assertEqual([i['reason'] for i in self.watch.state['issues']], [link_loss])

        self.watch.proc = None
        reconnect = [watch_module.stamp(116) + ' network_4g: 网络状态: 已断开',
                     watch_module.stamp(117) + ' ' + link_loss]
        self.poll(118, connected=True, lines=reconnect)
        self.watch.maintenance = False
        self.poll(120, connected=True, lines=reconnect)
        self.assertEqual([i['reason'] for i in self.watch.state['issues']], [link_loss])
        self.assertEqual(self.watch.state['issues'][0]['count'], 1)
        self.poll(125, connected=True, lines=[watch_module.stamp(124) + ' ' + link_loss])
        self.assertEqual(self.watch.state['issues'][0]['count'], 2)

    def test_crash_during_maintenance_and_reboot_outside_still_alert(self):
        self.watch.maintenance = True
        brownout = watch_module.stamp(106) + ' Brownout detector was triggered'
        self.poll(108, connected=True, lines=[brownout])
        self.watch.maintenance = False
        reboot = watch_module.stamp(116) + ' rst:0x1 (POWERON)'
        self.poll(118, connected=True, lines=[reboot])
        self.assertEqual([i['reason'] for i in self.watch.state['issues']],
                         ['Brownout detector was triggered', 'rst:0x1 (POWERON)'])


class EnvironmentProbeTest(unittest.TestCase):
    def setUp(self):
        directory = tempfile.TemporaryDirectory()
        self.addCleanup(directory.cleanup)
        self.watch = watch_module.Watch(SimpleNamespace(
            state_dir=Path(directory.name), adopt=None, firmware='a' * 64, review_minutes=60,
            hours=48, pause_hours=3, android_serial=None, thread=None, long_minutes=30,
            web_source='online'))
        self.addCleanup(self.watch.lock.close)

    def test_dead_proxy_does_not_block_serial_or_web_probe(self):
        page = b'version under test'
        bridge = json.dumps({'connected': True, 'lines': [watch_module.stamp(101) + ' test log']}).encode()

        class Source(BaseHTTPRequestHandler):
            def do_GET(self):
                self.send_response(200)
                self.end_headers()
                self.wfile.write(bridge if self.path == '/bridge' else page)

            def log_message(self, *_):
                pass

        with ThreadingHTTPServer(('127.0.0.1', 0), Source) as server, socket.socket() as dead_proxy:
            dead_proxy.bind(('127.0.0.1', 0))  # No listener, just like a stopped local proxy.
            proxy = f'http://127.0.0.1:{dead_proxy.getsockname()[1]}'
            base = f'http://127.0.0.1:{server.server_port}'
            worker = threading.Thread(target=server.serve_forever, daemon=True)
            worker.start()
            try:
                with patch.dict(os.environ, {'http_proxy': proxy, 'no_proxy': ''}), patch.multiple(
                        watch_module, BRIDGE=base + '/bridge', WEB=base + '/page'):
                    with self.assertRaises(URLError) as failure:
                        build_opener().open(watch_module.WEB, timeout=3)
                    self.assertIsInstance(failure.exception.reason, ConnectionRefusedError)
                    self.watch.poll_console(103)
                    self.assertTrue(self.watch.online)
                    self.assertEqual(self.watch.serial_cursor, 101)
                    self.watch.update_versions()
                    self.assertEqual(self.watch.web_version, sha256(page).hexdigest())
            finally:
                server.shutdown()
                worker.join(5)

    def test_local_page_is_hashed_without_using_the_public_page(self):
        page = b'local page under test'
        with tempfile.TemporaryDirectory() as directory:
            local_page = Path(directory) / 'index2.html'
            local_page.write_bytes(page)
            self.watch.args.web_source = 'local'
            with patch.object(watch_module, 'LOCAL_WEB', local_page), patch.object(
                    watch_module, 'open_direct', side_effect=AssertionError('public page must not be fetched')):
                self.watch.update_versions()
        self.assertEqual(self.watch.web_version, sha256(page).hexdigest())

    def test_default_runner_uses_the_repository_page(self):
        self.watch.args.node = 'node'
        self.watch.args.web_source = 'local'
        with patch.object(self.watch, 'update_versions', return_value=False), patch.object(
                subprocess, 'Popen', return_value=SimpleNamespace(pid=1234)) as popen:
            self.watch.launch(100)
        self.assertNotIn('--live', popen.call_args.args[0])

    def test_unreadable_version_does_not_count_as_a_change_or_a_pass(self):
        self.watch.seen = 0
        self.watch.state['verified'] = 7200
        report = {'phase': 'complete', 'rounds': [{'name': 'Edge 呼入', 'pass': True}]}
        with patch.object(watch_module, 'open_direct', side_effect=ConnectionRefusedError('refused')):
            self.watch.complete(report, 200)
        self.assertTrue(report['rounds'][0]['pass'])
        self.assertFalse(self.watch.state['last_batch']['good'])
        self.assertEqual(self.watch.state['verified'], 0)
        self.assertEqual([i['reason'] for i in self.watch.state['issues']],
                         ['版本核对失败：无法读取线上网页：refused'])


class QueueDeliveryTest(unittest.TestCase):
    def setUp(self):
        directory = tempfile.TemporaryDirectory()
        self.addCleanup(directory.cleanup)
        self.watch = watch_module.Watch(SimpleNamespace(
            state_dir=Path(directory.name), adopt=None, firmware='a' * 64, review_minutes=60,
            hours=10, android_serial=None, thread='test', long_minutes=30, codex='codex.ps1',
            report_every_review=False))
        self.addCleanup(self.watch.lock.close)

    def test_explicit_daemon_rejection_retries_once_without_duplicate(self):
        failed = subprocess.CompletedProcess([], 1, DAEMON_QUEUE_ERROR + b'\n')
        queued = subprocess.CompletedProcess([], 0, b'Queued message\n')
        with patch.object(subprocess, 'run', side_effect=[failed, queued]) as run:
            self.assertEqual('queued', self.watch.enqueue('one', 'test'))
            self.watch.enqueue('one', 'test')
        self.assertEqual(run.call_count, 2)
        self.assertEqual(run.call_args_list[0].args[0] + ['--remote', 'unix://'], run.call_args.args[0])

    def test_clean_hour_updates_dashboard_without_calling_codex(self):
        self.watch.online = True
        self.watch.active = 'App · 30 分钟长测'
        self.watch.state['since_review'] = [7, 0]
        self.watch.state['verified'] = 7200
        with patch.object(subprocess, 'run') as run:
            self.watch.review(100)
            self.watch.publish()
        run.assert_not_called()
        check = watch_module.read_json(self.watch.dashboard)['checks'][0]
        self.assertEqual((check['passed'], check['failed'], check['new_issues']), (7, 0, 0))
        self.assertEqual(self.watch.next_review, 3700)

    def test_periodic_mode_reports_even_without_issues(self):
        self.watch.args.review_minutes = 25
        self.watch.args.report_every_review = True
        queued = subprocess.CompletedProcess([], 0, b'Queued message\n')
        with patch.object(subprocess, 'run', return_value=queued) as run:
            self.watch.review(100)
        run.assert_called_once()
        self.assertIn('本周期无新增异常', run.call_args.args[0][-1])
        self.assertEqual(self.watch.next_review, 1600)

    def test_idle_observation_reports_results_and_issues_but_not_empty_checks(self):
        self.watch.args.report_every_review = True
        self.watch.state.update(mode='idle', resume_at=10800, since_review=[9, 0])
        queued = subprocess.CompletedProcess([], 0, b'Queued message\n')
        with patch.object(subprocess, 'run', return_value=queued) as run:
            self.watch.review(100)
            self.watch.review(3700)
            self.watch.publish()
            check = watch_module.read_json(self.watch.dashboard)['checks'][0]
            self.assertEqual((check['mode'], check['passed'], check['new_issues']), ('idle', 0, 0))
            run.assert_called_once()
            self.assertIn('本周期通过 9 项', run.call_args.args[0][-1])
            self.watch.issue('测试环境', '串口断开')
            self.watch.review(7300)
            self.assertEqual(run.call_count, 2)
            self.assertIn('串口断开', run.call_args.args[0][-1])

    def test_timeout_is_not_retried_but_a_new_issue_is_reported(self):
        self.watch.issue('test', 'first failure')
        self.watch.issue('test', 'second failure', Path('sample/report.json'))
        queued = subprocess.CompletedProcess([], 0, b'Queued message\n')
        with patch.object(subprocess, 'run', side_effect=[subprocess.TimeoutExpired('codex', 30), queued]) as run:
            self.watch.review(100)
            self.watch.review(3700)
            self.watch.issue('test', 'third failure')
            self.watch.review(7300)
        self.assertEqual(run.call_count, 2)
        first, second = (call.args[0][-1] for call in run.call_args_list)
        self.assertIn('first failure', first)
        self.assertIn('second failure', first)
        self.assertIn(str(Path('sample/report.json')), first)
        self.assertNotIn('first failure', second)
        self.assertIn('third failure', second)
        self.assertEqual(['failed', 'failed', 'failed', 'bundled', 'queued'],
                         [i['status'] for i in self.watch.state['queue'].values()])


class PlannedRestartTest(unittest.TestCase):
    def test_idle_reboot_keeps_completed_target_and_retest_time(self):
        with tempfile.TemporaryDirectory() as directory:
            args = SimpleNamespace(state_dir=Path(directory), adopt=None, firmware='a' * 64,
                                   review_minutes=25, hours=10, android_serial=None,
                                   thread=None, long_minutes=30, resume_observation=True,
                                   web_source='online')
            state = dict(mode='idle', verified=36318, last_good=800, resume_at=11600,
                         last_batch={'good': True}, checks=[], issues=[], queue={}, batch=74,
                         counts=[953, 39], started=watch_module.stamp(1), updated=watch_module.stamp(1000))
            view = dict(mode='idle', online=True, active=None, updated=state['updated'],
                        firmware=args.firmware, web='web')
            watch_module.write_json(args.state_dir / 'state.json', state)
            watch_module.write_json(args.state_dir / 'dashboard.json', view)
            with patch.object(watch_module.time, 'time', return_value=1400), patch.object(
                    watch_module.Watch, 'update_versions', lambda watch: setattr(watch, 'web_version', 'web')):
                replacement = watch_module.Watch(args)
                try:
                    self.assertEqual((replacement.mode(), replacement.state['verified'], replacement.state['resume_at']),
                                     ('idle', 36318, 11600))
                finally:
                    replacement.lock.close()

    def test_keeps_clean_streak_only_with_matching_versions(self):
        for current_web, expected in [('old-web', 7200), ('new-web', 0)]:
            with self.subTest(web=current_web), tempfile.TemporaryDirectory() as directory:
                args = SimpleNamespace(state_dir=Path(directory), adopt=None, firmware='a' * 64,
                                       review_minutes=60, hours=10, android_serial=None,
                                       thread=None, long_minutes=30, web_source='online')
                original = watch_module.Watch(args)
                try:
                    original.online = True
                    original.web_version = 'old-web'
                    original.state.update(verified=7200, last_batch={'good': True})
                    original.save()
                    original.publish()
                finally:
                    original.lock.close()

                args.resume_between_batches = True
                def update_versions(watch):
                    watch.web_version = current_web
                with patch.object(watch_module.Watch, 'update_versions', update_versions):
                    replacement = watch_module.Watch(args)
                try:
                    self.assertEqual(replacement.state['verified'], expected)
                finally:
                    replacement.lock.close()


if __name__ == '__main__':
    unittest.main()
