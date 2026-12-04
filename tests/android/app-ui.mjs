const snapshot = '/sdcard/voice-real-test.xml';
const transient = /protocol fault|connection reset|device offline/i;

export async function appUiTimeout(adb, expected) {
  const windows = await adb('shell', 'dumpsys', 'window', 'windows').catch(() => '');
  const foreground = windows.match(/\bmCurrentFocus=Window\{[^\r\n}]*\bu\d+ ([\w.]+)\//)?.[1];
  return Error(`App state not reached: ${expected}${foreground ? `（前台：${foreground}）` : ''}`);
}

export async function readAppUi(adb, pause, checkStop = () => {}) {
  // A UI snapshot can be repeated safely. Keep taps and other actions out of this retry.
  for (let attempt = 1; ; attempt++) {
    checkStop();
    try {
      const result = await adb('shell', 'uiautomator', 'dump', snapshot);
      return result.includes('dumped') ? await adb('shell', 'cat', snapshot) : '';
    } catch (error) {
      const detail = String(error.stderr || error.message || error).split(/\r?\n/).find(line => transient.test(line));
      if (!detail) throw error;
      if (attempt >= 3) throw Error('ADB 界面读取重试失败：' + detail.trim(), { cause: error });
      await pause(attempt * 500);
    }
  }
}
