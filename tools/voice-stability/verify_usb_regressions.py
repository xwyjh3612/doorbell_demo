"""Count repeated USB call regressions from the currently installed image only."""

import argparse
import json
from pathlib import Path
import re


LONG_MS = 30 * 60 * 1000
CASES = (
    ('Edge 呼入长测', 'edge', r'Edge 呼入 30 分钟', 3, LONG_MS),
    ('设备呼出到 Edge 长测', 'edge', r'设备呼出 30 分钟', 3, LONG_MS),
    ('App 呼出长测', 'android', r'App · App 呼出，通话 1800 秒', 3, LONG_MS),
    ('设备呼出到 App 长测', 'android', r'App · 设备呼出，通话 1800 秒', 3, LONG_MS),
    ('App 呼出握手', 'android', r'App · App 呼出，通话 \d+ 秒', 10, 0),
    ('三端呼入', 'edge', r'三端同时呼入', 10, 0),
    ('设备呼出抢接', 'edge', r'设备呼出、三端抢接', 10, 0),
    ('交叉呼叫后重拨', 'edge', r'真正交叉呼叫后重拨', 10, 0),
    ('保留先到来电并接听', 'edge', r'保留先到来电并接听', 10, 0),
)


def evaluate(reports, firmware):
    statuses = [dict(case=name, need=need, consecutive=0, last_failure=None)
                for name, _, _, need, _ in CASES]
    for batch, report in reports:
        if report.get('firmwareSha256') != firmware:
            continue
        for status, (_, client, pattern, _, duration) in zip(statuses, CASES):
            if report.get('client', 'edge') != client:
                continue
            rows = [row for row in report.get('rounds', []) if type(row.get('pass')) is bool
                    and re.fullmatch(pattern, re.sub(r'^\d+\.\s+', '', row.get('name', '')))]
            if not rows:
                continue
            # A repeat in one batch is one exposure; any failure invalidates it.
            failure = next((r for r in rows if not r['pass'] or (r.get('holdMs') or 0) < duration), None)
            if failure is None:
                status['consecutive'] += 1
            else:
                status.update(consecutive=0, last_failure={
                    'batch': batch, 'reason': failure.get('reason') or '未完成目标通话时长'})
    for status in statuses:
        status['verified'] = status['consecutive'] >= status['need']
    return statuses


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('state_dir', nargs='?', type=Path, default=Path('build/voice-stability-usb-48h'))
    args = parser.parse_args()
    firmware = (args.state_dir / 'firmware.sha256').read_text(encoding='utf-8-sig').strip()
    if not re.fullmatch(r'[0-9a-fA-F]{64}', firmware):
        parser.error('Invalid installed firmware SHA-256')
    paths = sorted((p for p in args.state_dir.glob('*/report.json')
                    if re.fullmatch(r'\d{5,}-\d{8}-\d{6}', p.parent.name)),
                   key=lambda p: (int(p.parent.name.split('-', 1)[0]), p.parent.name))
    def reports():
        for path in paths:
            try:
                yield path.parent.name, json.loads(path.read_text(encoding='utf-8-sig'))
            except (OSError, ValueError) as error:
                parser.error(f'{path}: {error}')

    print(json.dumps({'firmware': firmware, 'cases': evaluate(reports(), firmware)}, ensure_ascii=False, indent=2))


if __name__ == '__main__':
    main()
