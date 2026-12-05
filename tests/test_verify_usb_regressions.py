import importlib.util
from pathlib import Path
import unittest


script = Path(__file__).resolve().parents[1] / 'tools/voice-stability/verify_usb_regressions.py'
spec = importlib.util.spec_from_file_location('verify_usb_regressions', script)
usb = importlib.util.module_from_spec(spec)
spec.loader.exec_module(usb)


class UsbRegressionTest(unittest.TestCase):
    def test_same_image_and_distinct_batches_are_required(self):
        row = dict(name='9. Edge 呼入 30 分钟', **{'pass': True}, holdMs=1800000)
        reports = [('old', dict(firmwareSha256='old', rounds=[row])),
                   ('unlabelled', dict(rounds=[row])),
                   ('one', dict(firmwareSha256='new', rounds=[row, row]))]
        edge = lambda items: usb.evaluate(items, 'new')[0]
        self.assertEqual(edge(reports)['consecutive'], 1)
        self.assertFalse(edge(reports)['verified'])
        reports.extend((key, dict(firmwareSha256='new', rounds=[row])) for key in ('two', 'three'))
        self.assertTrue(edge(reports)['verified'])
        reports.append(('four', dict(firmwareSha256='new', rounds=[row, dict(row, holdMs=1799999)])))
        self.assertEqual(edge(reports)['consecutive'], 0)
        self.assertEqual(edge(reports)['last_failure']['batch'], 'four')

    def test_short_app_success_does_not_certify_long_call(self):
        short = dict(name='App · App 呼出，通话 15 秒', **{'pass': True}, holdMs=15000)
        long = dict(name='App · App 呼出，通话 1800 秒', **{'pass': False}, reason='握手超时')
        reports = [('one', dict(firmwareSha256='new', client='android', rounds=[short])),
                   ('two', dict(firmwareSha256='new', client='android', rounds=[long]))]
        one = {row['case']: row for row in usb.evaluate(reports[:1], 'new')}
        self.assertEqual(one['App 呼出握手']['consecutive'], 1)
        self.assertEqual(one['App 呼出长测']['consecutive'], 0)
        two = {row['case']: row for row in usb.evaluate(reports, 'new')}
        self.assertEqual(two['App 呼出握手']['consecutive'], 0)
        self.assertEqual(two['App 呼出长测']['last_failure']['reason'], '握手超时')
