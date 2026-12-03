"""Deliver one notification without starting a second Codex daemon."""

import shutil
import subprocess


DAEMON_QUEUE_ERROR = b'cannot queue through an embedded app server while a local app-server daemon is running'


def default_cli():
    return shutil.which('codex.ps1') or shutil.which('codex') or 'codex'


def deliver(cli, thread, text, root, log_path):
    args = [cli, 'queue', '--thread', thread, '--message', text]
    if cli.lower().endswith('.ps1'):
        args = ['powershell.exe', '-NoProfile', '-File', *args]
    try:
        with log_path.open('ab') as log:
            def submit(argv):
                result = subprocess.run(argv, cwd=root, stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
                                        timeout=30, creationflags=subprocess.CREATE_NO_WINDOW)
                log.write(result.stdout)
                log.flush()
                return result

            result = submit(args)
            if result.returncode and DAEMON_QUEUE_ERROR in result.stdout:
                # The embedded server rejected this before delivery, so this
                # case alone is safe to retry against the running daemon.
                result = submit([*args, '--remote', 'unix://'])
        return 'queued' if result.returncode == 0 else f'failed:{result.returncode}'
    except (OSError, subprocess.TimeoutExpired):
        return 'failed'
