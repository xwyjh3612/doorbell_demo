const snapshot = '/sdcard/voice-real-test.xml';
const transient = /protocol fault|connection reset|device(?: '[^']+')? offline|device(?: '[^']+')? not found|no devices\/emulators found/i;

export function appCallConnected(xml) {
  // The sensing section also displays 通话中 as soon as a call starts.
  // Only the call card places the status beside the visible call timer.
  return /<node\b[^<>]*\btext="通话中"[^<>]*?(?:\/>|(?<!\/)>\s*<\/node>)\s*<node\b[^<>]*\btext="\d{2,}:[0-5]\d"[^<>]*>/.test(xml);
}

export async function appUiTimeout(adb, expected) {
  const windows = await adb('shell', 'dumpsys', 'window', 'windows').catch(() => '');
  const foreground = windows.match(/\bmCurrentFocus=Window\{[^\r\n}]*\bu\d+ ([\w.]+)\//)?.[1];
  return Error(`App state not reached: ${expected}${foreground ? `（前台：${foreground}）` : ''}`);
}

export async function readAppUi(adb, pause, checkStop = () => {}, recover = null) {
  // A UI snapshot can be repeated safely. Keep taps and other actions out of this retry.
  for (let attempt = 1; ; attempt++) {
    checkStop();
    try {
      const result = await adb('shell', 'uiautomator', 'dump', snapshot);
      return result.includes('dumped') ? await adb('shell', 'cat', snapshot) : '';
    } catch (error) {
      let detail = String(error.stderr || error.message || error).split(/\r?\n/).find(line => transient.test(line));
      // A crashed ADB child can exit with only "Command failed" and no stderr.
      // UI reads are safe to repeat, so route that case through the same recovery.
      if (!detail && error.cmd && !String(error.stderr || '').trim()) {
        detail = `ADB command exited without an error detail${error.code == null ? '' : ` (${error.code})`}`;
      }
      if (!detail) throw error;
      if (attempt >= 3) throw Error('ADB 界面读取重试失败：' + detail.trim(), { cause: error });
      if (recover) await recover();
      await pause(attempt * 500);
    }
  }
}
