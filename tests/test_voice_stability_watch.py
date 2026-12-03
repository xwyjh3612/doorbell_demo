import importlib.util
import io
import json
from pathlib import Path
import subprocess
import sys
import tempfile
from types import SimpleNamespace
import unittest
from unittest.mock import patch


if sys.platform != 'win32':
    raise unittest.SkipTest('The stability supervisor uses Windows file locking')


spec = importlib.util.spec_from_file_location(
    'voice_stability_watch', Path(__file__).resolve().parents[1] / 'tools/voice-stability/watch.py')
watch_module = importlib.util.module_from_spec(spec)
spec.loader.exec_module(watch_module)
from codex_queue import DAEMON_QUEUE_ERROR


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
        with patch.object(watch_module, 'urlopen', return_value=response):
            self.watch.poll_console(now)

    def test_planned_bridge_stop_is_offline_without_an_alert(self):
        self.watch.maintenance = True
        with patch.object(watch_module, 'urlopen', side_effect=ConnectionRefusedError):
            for now in (108, 140, 240):
                self.watch.poll_console(now)
        self.assertFalse(self.watch.online)
        self.assertEqual(self.watch.state['issues'], [])
        self.assertEqual(self.watch.state['verified'], 0)

        reboot = watch_module.stamp(246) + ' rst:0x1 (POWERON)'
        self.poll(248, connected=True, lines=[reboot])
        self.assertTrue(self.watch.online)
        self.assertEqual(self.watch.state['issues'], [])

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

    def test_maintenance_marker_does_not_hide_an_outage_during_a_call(self):
        self.watch.maintenance = True
        self.watch.proc = object()
        self.poll(131)
        self.assertEqual(len(self.watch.state['issues']), 1)
        self.assertEqual(self.watch.state['verified'], 0)

    def test_crash_during_maintenance_and_reboot_outside_still_alert(self):
        self.watch.maintenance = True
        brownout = watch_module.stamp(106) + ' Brownout detector was triggered'
        self.poll(108, connected=True, lines=[brownout])
        self.watch.maintenance = False
        reboot = watch_module.stamp(116) + ' rst:0x1 (POWERON)'
        self.poll(118, connected=True, lines=[reboot])
        self.assertEqual([i['reason'] for i in self.watch.state['issues']],
                         ['Brownout detector was triggered', 'rst:0x1 (POWERON)'])


class QueueDeliveryTest(unittest.TestCase):
    def setUp(self):
        directory = tempfile.TemporaryDirectory()
        self.addCleanup(directory.cleanup)
        self.watch = watch_module.Watch(SimpleNamespace(
            state_dir=Path(directory.name), adopt=None, firmware='a' * 64, review_minutes=60,
            hours=10, android_serial=None, thread='test', long_minutes=30, codex='codex.ps1'))
        self.addCleanup(self.watch.lock.close)

    def test_explicit_daemon_rejection_retries_once_without_duplicate(self):
        failed = subprocess.CompletedProcess([], 1, DAEMON_QUEUE_ERROR + b'\n')
        queued = subprocess.CompletedProcess([], 0, b'Queued message\n')
        with patch.object(subprocess, 'run', side_effect=[failed, queued]) as run:
            self.assertEqual('queued', self.watch.enqueue('one', 'test'))
            self.watch.enqueue('one', 'test')
        self.assertEqual(run.call_count, 2)
        self.assertEqual(run.call_args_list[0].args[0] + ['--remote', 'unix://'], run.call_args.args[0])

    def test_reports_each_hour_with_no_new_issues(self):
        self.watch.online = True
        self.watch.active = 'App · 30 分钟长测'
        self.watch.state['since_review'] = [7, 0]
        self.watch.state['verified'] = 7200
        queued = subprocess.CompletedProcess([], 0, b'Queued message\n')
        with patch.object(subprocess, 'run', return_value=queued) as run:
            self.watch.review(100)
            self.watch.maintenance = True
            self.watch.active = None
            self.watch.review(3700)
        self.assertEqual(run.call_count, 2)
        first, second = (call.args[0][-1] for call in run.call_args_list)
        self.assertIn('通过 7 项、失败 0 项', first)
        self.assertIn('设备在线', first)
        self.assertIn('累计 2.00/10 小时', first)
        self.assertIn('App · 30 分钟长测', first)
        self.assertIn('本周期无新增异常', first)
        self.assertIn('维护暂停', second)
        self.assertIn('通过 0 项、失败 0 项', second)
        self.assertEqual(self.watch.state['checks'][-1]['mode'], 'maintenance')
        self.assertEqual(self.watch.next_review, 7300)

    def test_timeout_is_not_retried_but_next_hour_still_reports(self):
        self.watch.issue('test', 'first failure')
        self.watch.issue('test', 'second failure', Path('sample/report.json'))
        queued = subprocess.CompletedProcess([], 0, b'Queued message\n')
        with patch.object(subprocess, 'run', side_effect=[subprocess.TimeoutExpired('codex', 30), queued]) as run:
            self.watch.review(100)
            self.watch.review(3700)
        self.assertEqual(run.call_count, 2)
        first, second = (call.args[0][-1] for call in run.call_args_list)
        self.assertIn('first failure', first)
        self.assertIn('second failure', first)
        self.assertIn(str(Path('sample/report.json')), first)
        self.assertNotIn('first failure', second)
        self.assertEqual(['failed', 'failed', 'failed', 'queued'],
                         [i['status'] for i in self.watch.state['queue'].values()])


if __name__ == '__main__':
    unittest.main()
