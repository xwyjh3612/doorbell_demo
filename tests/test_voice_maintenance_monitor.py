import importlib.util
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest
from unittest.mock import patch

if sys.platform != 'win32':
    raise unittest.SkipTest('The firmware maintenance monitor runs on Windows')

home = Path(__file__).resolve().parents[1] / 'tools/voice-stability'
sys.path.insert(0, str(home))
spec = importlib.util.spec_from_file_location('maintenance_monitor', home / 'monitor-handoff.py')
monitor = importlib.util.module_from_spec(spec)
spec.loader.exec_module(monitor)


class MaintenanceMonitorTest(unittest.TestCase):
    def setUp(self):
        directory = tempfile.TemporaryDirectory()
        self.addCleanup(directory.cleanup)
        self.state = Path(directory.name) / 'state'
        self.script = Path(directory.name) / 'apply.ps1'
        self.result = self.state / 'maintenance-result.json'
        self.manifest = {'version': 'wifi-test', 'sha256': 'a' * 64}

    def run_handoff(self, code):
        with patch.object(subprocess, 'run', return_value=subprocess.CompletedProcess([], code)), \
                patch.object(monitor, 'deliver', return_value='queued') as delivery:
            rc = monitor.monitor('pwsh', self.script, self.manifest, self.state, 'test-thread', 'codex')
        return rc, self.result.read_text(encoding='utf-8'), delivery

    def test_failed_handoff_immediately_queues_one_review_with_logs(self):
        rc, record, delivery = self.run_handoff(2)
        self.assertEqual(rc, 1)
        self.assertEqual(monitor.read_json(self.result)['notification'], 'queued')
        self.assertIn('"exit_code": 2', record)
        delivery.assert_called_once()
        self.assertIn('flash.log', delivery.call_args.args[2])
        self.assertIn('wifi-test', delivery.call_args.args[2])

    def test_a_successful_exit_on_old_firmware_is_still_a_failure(self):
        self.state.mkdir()
        monitor.write_json(self.script.parent / 'flash-audit.json', dict(
            image_sha256='a' * 64, boot_version='wifi-test', image_readback=True, mqtt_online=True))
        monitor.write_json(self.state / 'dashboard.json', dict(firmware='b' * 64, online=True))
        rc, _, delivery = self.run_handoff(0)
        self.assertEqual(rc, 1)
        delivery.assert_called_once()

    def test_verified_firmware_records_success_without_an_extra_codex_turn(self):
        self.state.mkdir()
        monitor.write_json(self.script.parent / 'flash-audit.json', dict(
            image_sha256='a' * 64, boot_version='wifi-test', image_readback=True, mqtt_online=True))
        monitor.write_json(self.state / 'dashboard.json', dict(firmware='a' * 64, online=True))
        rc, _, delivery = self.run_handoff(0)
        self.assertEqual(rc, 0)
        self.assertEqual(monitor.read_json(self.result)['status'], 'verified')
        delivery.assert_not_called()
