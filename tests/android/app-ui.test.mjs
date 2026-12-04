import test from 'node:test';
import assert from 'node:assert/strict';
import { appUiTimeout, readAppUi } from './app-ui.mjs';

const reset = () => Error("Command failed: adb shell cat /sdcard/voice-real-test.xml\r\nadb.exe: protocol fault (couldn't read status): connection reset\r\n");

test('a state timeout reports the window that took foreground', async () => {
  const error = await appUiTimeout(async () =>
    '  mCurrentFocus=Window{af2e5ba u0 com.remotecontrol.app.gesturecheck/com.remotecontrol.app.ui.ControllerActivity}', '待机');
  assert.match(error.message, /待机（前台：com\.remotecontrol\.app\.gesturecheck）/);
});

test('regenerates the UI dump after a transient reset while reading it', async () => {
  const actions = [];
  const adb = async (_, action) => {
    actions.push(action);
    if (action === 'uiautomator') return 'UI hierarchy dumped to: /sdcard/voice-real-test.xml';
    if (actions.length === 2) throw reset();
    return '<hierarchy><node text="待机"/></hierarchy>';
  };
  const xml = await readAppUi(adb, async () => {});
  assert.match(xml, /待机/);
  assert.deepEqual(actions, ['uiautomator', 'cat', 'uiautomator', 'cat']);
});

test('keeps the transport error visible after bounded retries', async () => {
  const delays = [];
  await assert.rejects(readAppUi(async () => { throw reset(); }, async ms => delays.push(ms)),
    /ADB 界面读取重试失败：.*connection reset/);
  assert.deepEqual(delays, [500, 1000]);
});

test('a permanent adb error is not retried', async () => {
  const denied = Error('cat: permission denied');
  await assert.rejects(readAppUi(async () => { throw denied; }, async () => assert.fail('unexpected retry')),
    error => error === denied);
});
