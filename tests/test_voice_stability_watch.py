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
        failed = subprocess.CompletedProcess([], 1, watch_module.DAEMON_QUEUE_ERROR + b'\n')
        queued = subprocess.CompletedProcess([], 0, b'Queued message\n')
        with patch.object(subprocess, 'run', side_effect=[failed, queued]) as run:
            self.assertEqual('queued', self.watch.enqueue('one', 'test'))
            self.watch.enqueue('one', 'test')
        self.assertEqual(run.call_count, 2)
        self.assertEqual(run.call_args_list[0].args[0] + ['--remote', 'unix://'], run.call_args.args[0])

    def test_timeout_is_not_retried_and_group_is_marked_failed(self):
        self.watch.issue('test', 'first failure')
        self.watch.issue('test', 'second failure')
        with patch.object(subprocess, 'run', side_effect=subprocess.TimeoutExpired('codex', 30)) as run:
            self.watch.review(100)
            self.watch.review(3700)
        self.assertEqual(run.call_count, 1)
        self.assertEqual(['failed', 'failed'], [i['status'] for i in self.watch.state['queue'].values()])


if __name__ == '__main__':
    unittest.main()
