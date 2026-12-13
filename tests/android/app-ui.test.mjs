import test from 'node:test';
import assert from 'node:assert/strict';
import { appCallConnected, appUiTimeout, readAppUi } from './app-ui.mjs';

const reset = () => Error("Command failed: adb shell cat /sdcard/voice-real-test.xml\r\nadb.exe: protocol fault (couldn't read status): connection reset\r\n");
const missing = () => Error("Command failed: adb shell uiautomator dump /sdcard/voice-real-test.xml\r\n* daemon not running; starting now at tcp:15040\r\n* daemon started successfully\r\nadb.exe: device '127.0.0.1:15561' not found\r\n");

test('the paused sensing badge cannot start the call setup clock', () => {
  const xml = `<hierarchy>
    <node class="android.widget.LinearLayout"><node text="正在接通" /></node>
    <node text="挂断通话" />
    <node class="android.widget.LinearLayout"><node text="空间感知" /><node text="通话中" /></node>
    <node text="10:16" />
  </hierarchy>`;
  assert.equal(xml.includes('text="通话中"'), true);
  assert.equal(appCallConnected(xml), false);
});

test('the connected call card is confirmed by its adjacent timer', () => {
  const xml = `<hierarchy>
    <node class="android.widget.LinearLayout">
      <node text="通话中" class="android.widget.TextView" />
      <node text="00:00" class="android.widget.TextView" />
    </node>
    <node text="挂断通话" />
    <node class="android.widget.LinearLayout"><node text="通话中" /></node>
  </hierarchy>`;
  assert.equal(appCallConnected(xml), true);
  assert.equal(appCallConnected(xml.replace('TextView" />', 'TextView"></node>')), true);
});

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

test('reconnects the private emulator after its ADB server restarts', async () => {
  const actions = [];
  let recovered = 0;
  const adb = async (_, action) => {
    actions.push(action);
    if (actions.length === 1) throw missing();
    if (action === 'uiautomator') return 'UI hierarchy dumped to: /sdcard/voice-real-test.xml';
    return '<hierarchy><node text="通话中"/><node text="01:00"/></hierarchy>';
  };
  const xml = await readAppUi(adb, async () => {}, () => {}, async () => { recovered++; });
  assert.match(xml, /01:00/);
  assert.equal(recovered, 1);
  assert.deepEqual(actions, ['uiautomator', 'uiautomator', 'cat']);
});

test('a failed reconnect remains an environment failure', async () => {
  const unavailable = Error('专用 ADB 无法确认 App 测试模拟器：127.0.0.1:15561 not found');
  unavailable.name = 'TestAvdUnavailable';
  await assert.rejects(readAppUi(async () => { throw missing(); }, async () => {}, () => {}, async () => {
    throw unavailable;
  }), error => error === unavailable);
});

test('retries an ADB child crash that exits without stderr', async () => {
  const crashed = Error('Command failed: adb.exe -P 15040 -s 127.0.0.1:15561 shell uiautomator dump /sdcard/voice-real-test.xml\n');
  crashed.cmd = 'adb.exe -P 15040 -s 127.0.0.1:15561 shell uiautomator dump /sdcard/voice-real-test.xml';
  crashed.code = 1;
  crashed.stderr = '';
  let attempts = 0;
  let recovered = 0;
  const xml = await readAppUi(async () => {
    const call = attempts++;
    if (call === 0) throw crashed;
    if (call === 1) return 'UI hierarchy dumped to: /sdcard/voice-real-test.xml';
    return '<hierarchy><node text="待机"/></hierarchy>';
  }, async () => {}, () => {}, async () => { recovered++; });
  assert.match(xml, /待机/);
  assert.equal(recovered, 1);
  assert.equal(attempts, 3);
});

test('a permanent adb error is not retried', async () => {
  const denied = Error('cat: permission denied');
  await assert.rejects(readAppUi(async () => { throw denied; }, async () => assert.fail('unexpected retry')),
    error => error === denied);
});
