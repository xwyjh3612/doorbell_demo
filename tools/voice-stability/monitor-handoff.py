"""Run a prepared firmware handoff and immediately report an unsuccessful exit."""

import argparse
import msvcrt
import os
from pathlib import Path
import subprocess
import uuid

from codex_queue import default_cli, deliver
from watch import ROOT, STATUS_PAGE, read_json, stamp, write_json


def monitor(shell, script, manifest, state_dir, thread, cli):
    state_dir.mkdir(parents=True, exist_ok=True)
    directory = script.parent
    output = directory / 'handoff-runner.log'
    flash_log = directory / 'flash.log'
    audit_path = directory / 'flash-audit.json'
    path = state_dir / 'maintenance-result.json'
    record = dict(status='running', started=stamp(), version=manifest['version'],
                  image_sha256=manifest['sha256'], log=str(output), flash_log=str(flash_log),
                  flash_audit=str(audit_path))
    write_json(path, record)
    try:
        with output.open('ab') as log:
            result = subprocess.run([shell, '-NoProfile', '-File', str(script)], cwd=ROOT,
                                    stdout=log, stderr=subprocess.STDOUT,
                                    creationflags=subprocess.CREATE_NO_WINDOW)
        record['exit_code'] = result.returncode
        audit = read_json(audit_path) or {}
        dashboard = read_json(state_dir / 'dashboard.json') or {}
        if (result.returncode == 0 and audit.get('image_sha256') == manifest['sha256']
                and audit.get('boot_version') == manifest['version'] and audit.get('image_readback')
                and audit.get('mqtt_online') and dashboard.get('firmware') == manifest['sha256']
                and dashboard.get('online') and not (state_dir / 'maintenance').exists()):
            record.update(status='verified', finished=stamp())
            write_json(path, record)
            return 0
        reason = f'交接脚本退出码 {result.returncode}' if result.returncode else '无法确认新版已上线并恢复轮测'
    except OSError as error:
        reason = f'无法执行交接脚本（系统错误 {error.errno}）'

    record.update(status='failed', finished=stamp(), reason=reason, notification='attempted')
    write_json(path, record)
    text = (f'语音对讲刷机需要立即复查：{manifest["version"]}，{reason}。'
            f'交接日志：{output}；刷机日志：{flash_log}；处理记录：{path}。'
            '请检查固件实际版本、OTA 选择及 COM13/MQTT 状态；查明原因后，在设备空闲并暂停拨测时处理，'
            f'验证后恢复原定轮测。不要把旧固件的拨测结果当作新版通过。状态页 {STATUS_PAGE} 。')
    record['notification'] = deliver(cli, thread, text, ROOT, state_dir / 'queue.log')
    write_json(path, record)
    return 1


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--shell', required=True)
    parser.add_argument('--script', type=Path, required=True)
    parser.add_argument('--manifest', type=Path, required=True)
    parser.add_argument('--state-dir', type=Path, default=ROOT / 'build/voice-stability')
    parser.add_argument('--thread', default=os.environ.get('CODEX_THREAD_ID'))
    parser.add_argument('--codex', default=default_cli())
    args = parser.parse_args()
    try:
        thread = str(uuid.UUID(args.thread or ''))
    except ValueError:
        parser.error('set CODEX_THREAD_ID or --thread to the existing Codex session UUID')
    manifest = read_json(args.manifest)
    if not manifest or not manifest.get('version') or not manifest.get('sha256'):
        parser.error('the verified firmware manifest is required')
    state = args.state_dir.resolve()
    state.mkdir(parents=True, exist_ok=True)
    with (state / 'maintenance-runner.lock').open('a+b') as lock:
        lock.seek(0)
        msvcrt.locking(lock.fileno(), msvcrt.LK_NBLCK, 1)
        return monitor(args.shell, args.script.resolve(), manifest, state, thread, args.codex)


if __name__ == '__main__':
    raise SystemExit(main())
