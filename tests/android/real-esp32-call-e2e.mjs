// Requires explicit --real-device, a running serial console bridge and an App
// already configured for that device and granted microphone permission.
import { execFile } from 'node:child_process';
import fs from 'node:fs/promises';
import { createRequire } from 'node:module';
import { dirname, resolve } from 'node:path';
import { existsSync } from 'node:fs';
import { writeState } from './state-file.mjs';
import { appCallConnected, appUiTimeout, readAppUi } from './app-ui.mjs';
import { DeviceReceiveTrend } from '../../tools/voice-stability/rtp-trend.mjs';
import { MediaRecovery, RECOVERY_WINDOW_MS, deviceReceiveRate } from '../../tools/voice-stability/media-recovery.mjs';
import { bounded } from '../../tools/voice-stability/browser-health.mjs';
import { recordMediaSetupSerial } from '../../tools/voice-stability/edge-call-evidence.mjs';
import { appMediaStates } from './app-media-evidence.mjs';
import { createCallConsole, SerialConsoleUnavailable } from './call-console.mjs';
import { classifyCallDeviceLine } from './call-device-events.mjs';
import { preparePrivateAvd, TestAvdUnavailable } from './private-adb.mjs';

const args = process.argv.slice(2);
const option = name => args[args.indexOf(name) + 1];
const device = args.includes('--real-device') ? option('--real-device') : '';
if (!device || !/^[0-9]{12,20}$/.test(device)) throw Error('Specify --real-device DEVICE_ID to call physical hardware');
const holdSeconds = args.includes('--hold-seconds') ? Number(option('--hold-seconds')) : 30;
if (!Number.isFinite(holdSeconds) || holdSeconds < 10 || holdSeconds > 1800) throw Error('Hold duration must be 10..1800 seconds');
const longDirection = args.includes('--long-direction') ? option('--long-direction') : null;
if (longDirection && !['app', 'device'].includes(longDirection)) throw Error('Invalid long-call direction');
const durationFor = direction => !longDirection || direction === longDirection ? holdSeconds : 15;
const consoleUrl = process.env.VOICE_TEST_CONSOLE || 'http://127.0.0.1:18889';
const { read: logs, readDuringCall, command } = createCallConsole(consoleUrl);
const output = process.env.VOICE_TEST_OUTPUT || 'build/real-esp32-e2e';
const browserModule = process.env.VOICE_TEST_PLAYWRIGHT;
const checkWake = args.includes('--background-and-screen-off');
const rejectOnly = args.includes('--reject-only');
const reportPath = process.env.VOICE_TEST_REPORT;
const stopFile = process.env.VOICE_TEST_STOP_FILE;
const serial = process.env.VOICE_TEST_SERIAL || 'emulator-5556';
const expectedAvd = process.env.VOICE_TEST_AVD;
let adbArgs = ['-s', serial];
let privateAdb;
if (reportPath && process.env.VOICE_TEST_AVD) {
  // The suite can connect to its own emulator without sharing a system ADB server.
  const configPath = resolve(dirname(reportPath), '..', 'android-adb.json');
  const config = await fs.readFile(configPath, 'utf8').then(JSON.parse).catch(error => {
    if (error.code === 'ENOENT') return null;
    throw error;
  });
  if (config) {
    const consolePort = Number(serial.match(/^emulator-(\d+)$/)?.[1]);
    const transportPort = config.transportPort ?? consolePort + 1;
    if (serial !== config.serial || !Number.isInteger(consolePort) || consolePort < 5554 || consolePort > 5584 ||
        consolePort % 2 || !Number.isInteger(config.port) || config.port < 1024 || config.port > 65535 || config.port === 5037 ||
        !Number.isInteger(transportPort) || transportPort < 1024 || transportPort > 65535 || transportPort === config.port) {
      throw Error('Invalid private ADB configuration for the test emulator');
    }
    adbArgs = ['-P', String(config.port), '-s', `127.0.0.1:${transportPort}`];
    privateAdb = { serverPort: config.port, transportPort };
  }
}
await fs.mkdir(output, { recursive: true });
const results = [], startedAt = new Date().toISOString();
const report = {client: 'android', phase: 'running', started: startedAt, rounds: []};
report.longMediaRecoveryWindowMs = RECOVERY_WINDOW_MS;
if (process.env.VOICE_TEST_FIRMWARE) report.firmwareSha256 = process.env.VOICE_TEST_FIRMWARE;
const save = async () => { if (reportPath) await writeState(reportPath, report); };
const stopping = () => stopFile && existsSync(stopFile);
const checkStop = () => { if (stopping()) throw Error('测试维护暂停'); };
const begin = async name => { checkStop(); report.current = {name: 'App · ' + name, start: new Date().toISOString()}; await save(); };
const finish = async reason => {
  const current = report.current;
  const endedAt = new Date();
  if (reason && (current.appMediaSetupAt || current.deviceTimes?.connected)) {
    const startedAt = Date.parse(current.start);
    const logcat = await adb('logcat', '-d', '-T', (startedAt/1000).toFixed(3), '-v', 'epoch', '-s', 'VoiceIntercom:I').catch(() => '');
    const states = appMediaStates(logcat, startedAt, endedAt.getTime());
    if (states.length) current.appMediaStates = states;
  }
  report.rounds.push({...current, endedAt: endedAt.toISOString(), pass: !reason, ...(reason ? {reason} : {})});
  delete report.current;
  await save();
};
let ownsDevice = false;
let ownsApp = false;
const runAdb = (...values) => new Promise((resolve, reject) => execFile(
  process.env.VOICE_TEST_ADB || 'adb', values,
  { encoding: 'utf8', timeout: 15000 }, (error, out) => error ? reject(error) : resolve(out)));
const adb = (...values) => runAdb(...adbArgs, ...values);
const pause = ms => new Promise(resolve => setTimeout(resolve, ms));
const recoverPrivateAdb = privateAdb ? async () => {
  if (await preparePrivateAvd(runAdb, privateAdb, expectedAvd)) report.androidAdbReattached = true;
} : null;
const ui = () => readAppUi(adb, pause, checkStop, recoverPrivateAdb);
const waitUi = async (match, description = match, deadline = Date.now() + 25000) => {
  while (Date.now() < deadline) {
    const value = await ui();
    const found = typeof match === 'string' ? value.includes('text="' + match + '"')
      : typeof match === 'function' ? match(value) : match.test(value);
    if (found) return value;
    await pause(300);
  }
  throw await appUiTimeout(adb, description);
};
const waitConnectedUi = deadline => waitUi(appCallConnected, '通话主卡片接通并开始计时', deadline);
const button = async (text, notification = false) => {
  const value = await ui();
  const match = value.match(new RegExp('<node[^>]*' + (notification ? '(?:text|content-desc)' : 'text') + '="' + text + '"[^>]*bounds="\\[(\\d+),(\\d+)\\]\\[(\\d+),(\\d+)\\]"'));
  if (!match) throw Error('App button not visible: ' + text);
  const [x1, y1, x2, y2] = match.slice(1).map(Number);
  return [String(Math.round((x1 + x2) / 2)), String(Math.round((y1 + y2) / 2))];
};
const click = async (text, notification) => adb('shell', 'input', 'tap', ...await button(text, notification));
const anchor = async () => (await logs()).at(-1) || '';
const waitLog = async (pattern, after, retainHandshake = false, deadline = Date.now() + 20000) => {
  while (Date.now() < deadline) {
    checkStop();
    const lines = (await logs()).filter(line => line > after);
    const match = lines.find(line => pattern.test(line));
    if (match) return match;
    if (retainHandshake) {
      report.current.serialEvidence = [...new Set([...(report.current.serialEvidence || []),
        ...lines.filter(line => /PeerConnectionState:|DTLS:|Channel [Bb]ind|USB TURN ChannelBind|VOICE_USB_UDP:|Connection OK/.test(line))])].slice(-48);
    }
    await pause(300);
  }
  throw Error('Expected ESP32 log missing: ' + pattern);
};
const image = async name => {
  await adb('shell', 'screencap', '-p', '/sdcard/voice-real-test.png');
  await adb('pull', '/sdcard/voice-real-test.png', `${output}/${name}.png`);
};
const audioPattern = /Send A:(-?\d+) \[(\d+):(\d+)\] Recv A:(-?\d+) \[(\d+):(\d+)\]/;
const APP_MEDIA_SETUP_MS = 30000;
const connected = async (name, after, seconds) => {
  const setupStarted = Date.now();
  report.current.appMediaSetupAt = new Date(setupStarted).toISOString();
  const setupDeadline = setupStarted + APP_MEDIA_SETUP_MS;
  let connection;
  try {
    connection = await waitLog(/reason=webrtc_connected/, after, true, setupDeadline);
    report.current.deviceTimes = {connected: connection.split(' ', 1)[0]};
    await waitConnectedUi(setupDeadline);
  } finally {
    report.current.appMediaSetupWaitMs = Date.now() - setupStarted;
  }
  const samples = new Map(), started = Date.now(), deadline = started + seconds * 1000;
  const trend = new DeviceReceiveTrend();
  let lastMedia = started, cursor = after, lastSave = 0, growing = 0, recovery, previousAudio;
  let remoteEnded = false;
  report.current.samples = [];
  const failMedia = (reason, atMs) => {
    if (recovery) return;
    if (seconds < 1800) throw Error(reason);
    recovery = new MediaRecovery(reason, atMs, 'device');
    report.current.recovery = recovery.summary;
    console.log(`FAIL detected, observing recovery for ${RECOVERY_WINDOW_MS/1000}s: ${reason}`);
  };
  const left = () => recovery ? RECOVERY_WINDOW_MS - (Date.now() - started - recovery.summary.failedAtMs) : deadline - Date.now();
  while (left() > 0) {
    checkStop();
    const { lines, retry } = await readDuringCall(cursor, checkStop);
    if (retry) (report.current.serialReadRetries ??= []).push(retry);
    for (const line of lines) {
      if (line <= cursor) continue;
      checkStop();
      cursor = line;
      const terminal = line > connection
        ? classifyCallDeviceLine(line, remoteEnded) : { remoteEnded, event: null, expectedPeerClose: false };
      remoteEnded = terminal.remoteEnded;
      if (/USB_(?:RX|CELL)_DIAG /.test(line)) (report.current.usbDiagnostics ??= []).push(line);
      if (terminal.expectedPeerClose) {
        report.current.remoteEnd = { at: line.slice(0, 26), event: line.match(/PeerConnectionState: [14]/)?.[0] };
        const reason = '通话由远端提前结束';
        if (recovery) return recovery.finish(Date.now() - started, 'remote-ended').message;
        throw Error(reason + ' during ' + name);
      }
      const failure = terminal.event;
      if (failure) {
        report.current.deviceFailure = {at:line.slice(0,26), event:failure.slice(0,96)};
        if (recovery) {
          const error = recovery.finish(Date.now() - started, 'call-ended');
          // A peer that gives up on an impaired link may still close cleanly.
          // Record the failed call and let finishMediaCall verify both idle states.
          throw error;
        }
        throw Error('ESP32 failed during ' + name);
      }
      const match = line.match(audioPattern);
      if (match) {
        const values = match.slice(1).map(Number);
        const atMs = Date.now() - started;
        const deviceRxPps = deviceReceiveRate(line, previousAudio);
        previousAudio = line;
        let deviceDelayGrowthMs;
        if (values[1] > 0 && values[2] > 0 && values[4] > 0 && values[5] > 0) {
          lastMedia = Date.now();
          samples.set(line.slice(0, 26), {timestamp: line.slice(0, 26), sentPackets: values[1],
            sentBytes: values[2], receivedPackets: values[4], receivedBytes: values[5]});
          deviceDelayGrowthMs = trend.observe(line);
          growing = deviceDelayGrowthMs >= 1000 ? growing + 1 : 0;
          if (growing >= 5) failMedia('ESP32 接收 App 音频的媒体时间持续落后 1 秒', atMs);
        }
        if (recovery || (values[1] > 0 && values[2] > 0 && values[4] > 0 && values[5] > 0)) {
          report.current.samples.push({atMs, tx: [{n: values[1]}], rx: [{n: values[4]}], deviceDelayGrowthMs, deviceRxPps});
        }
        if(recovery) recovery.observe(atMs, deviceRxPps, deviceDelayGrowthMs);
      }
    }
    if (Date.now() - lastMedia >= 20000) failMedia('App 通话期间 ESP32 连续 20 秒未记录双向音频', Date.now() - started);
    if (Date.now() - lastSave >= (recovery ? 2000 : 4000) ||
        (recovery && lastSave < started + recovery.summary.failedAtMs)) {
      lastSave = Date.now();
      await save();
    }
    const remain = left();
    if(remain>0) await pause(Math.min(800,remain));
  }
  if (recovery) return recovery.finish(Date.now() - started, 'window-ended').message;
  if (samples.size < Math.floor(seconds / 4)) throw Error('Insufficient bidirectional audio samples for ' + name);
  report.current.holdMs = Date.now() - started;
  await waitConnectedUi();
  await image(name);
  results.push({ scenario: name, connected: true, observedSeconds: seconds, audioSamples: [...samples.values()] });
  console.log('PASS', name, seconds + 's', samples.size + ' audio samples');
};

async function finishMediaCall(failure, hangup) {
  if (failure) {
    // Keep known media failures as failed cases. Only continue once the
    // board and App have both returned to idle.
    await finish(failure);
    const after = await anchor();
    await command('cmd close');
    await waitLog(/PeerConnectionState: 1\b|当前已经空闲/, after);
    await waitUi('待机');
  } else {
    await hangup();
    await finish();
  }
}

async function waitEdgeAfterDecline(page, after) {
  const setup = {endpoint: 'Edge'};
  (report.current.mediaSetup ??= []).push(setup);
  const deadline = Date.now() + 17000;
  let cursor;
  while (Date.now() < deadline) {
    checkStop();
    const [edge, serial] = await Promise.all([
      bounded(page.evaluate(() => ({peer: pc?.connectionState ?? 'none',
        ice: pc?.iceConnectionState ?? 'none', status: document.querySelector('#callStatus').textContent,
        idle: pc === null && activeCallId === null && pendingCallerId === null})), 'Edge 接听页面没有响应'),
      logs(),
    ]);
    const lines = serial.filter(line => line > after);
    cursor = recordMediaSetupSerial(setup, lines, cursor);
    setup.lastEdge = edge;
    if (lines.some(line => /Guru Meditation|Interrupt wdt timeout|rst:0x|Brownout detector/.test(line))) {
      throw Error('Edge 接听期间主板异常重启或崩溃');
    }
    if (edge.peer === 'connected') return;
    const invalidMac = setup.serialEvidence?.find(line => /\bDTLS: Server handshake return -0x7180\b/.test(line));
    if (invalidMac && edge.idle && edge.status === '语音连接失败') {
      return 'Edge 接听后主板 DTLS 握手校验失败（-0x7180）';
    }
    await pause(150);
  }
  throw Error('Edge 接听后未在 17 秒内建立媒体连接');
}

try {
  if (expectedAvd) {
    if (privateAdb) {
      if (await preparePrivateAvd(runAdb, privateAdb, expectedAvd)) report.androidAdbReattached = true;
    } else {
      const info = await adb('emu', 'avd', 'name');
      if (info.split(/\r?\n/)[0].trim() !== expectedAvd) throw Error('App 测试模拟器未连接或名称不符');
    }
    ownsApp = true;
  }
  const initialPackage = await adb('shell', 'dumpsys', 'package', 'com.youkong.voiceintercom');
  const appVersion = initialPackage.match(/versionName=(\S+)/)?.[1];
  const androidApi = (await adb('shell', 'getprop', 'ro.build.version.sdk')).trim();
  Object.assign(report, {appVersion, androidApi});
  await begin('启动和注册');
  await adb('shell', 'am', 'start', '-n', 'com.youkong.voiceintercom/.MainActivity');
  const initial = await ui();
  if (!initial.includes(device)) await waitUi(new RegExp(`text="[^"]*${device}[^"]*"`));
  await waitUi(/text="呼叫设备"[^>]*enabled="true"/);
  if (args.includes('--preflight-only')) {
    console.log(`READY ${appVersion} Android API ${androidApi}`);
    report.phase = 'complete';
    await finish();
  } else {
    ownsDevice = true;
    if (initial.includes('text="挂断通话"')) await click('挂断通话');
    await command('cmd close'); await waitUi('待机'); await pause(1500);
    await finish();
    if (rejectOnly) await runDeviceReject();
    else await runCalls();
    await finishRun(appVersion, androidApi);
  }
} catch (error) {
  report.phase = stopping() ? 'stopped' : 'interrupted';
  if (!stopping()) {
    if (error instanceof SerialConsoleUnavailable || error instanceof TestAvdUnavailable) {
      const since = new Date().toISOString();
      (report.serviceOutages ??= []).push({ since, scenario: report.current?.name, reason: error.message });
      if (report.current?.recovery) await finish(report.current.recovery.reason);
      else if (report.current) report.environmentStop = { ...report.current, reason: error.message, stoppedAt: since };
    } else if (report.current) await finish(report.current.recovery?.reason ?? (error.message || String(error)));
    else report.interruption = error.message;
  }
  await fs.writeFile(`${output}/results.json`, JSON.stringify({ passed: false, device, startedAt, error: error.message, results }, null, 2));
  if (ownsApp || !process.env.VOICE_TEST_AVD) await image('failure').catch(() => {});
  console.error(error); process.exitCode = 1;
} finally {
  if (ownsDevice) await command('cmd close').catch(() => {});
  if (ownsApp) await adb('shell', 'am', 'force-stop', 'com.youkong.voiceintercom').catch(() => {});
  report.finished = new Date().toISOString();
  delete report.current;
  await save();
}

async function runDeviceReject() {
  await begin('设备拒接 App 呼叫');
  const after = await anchor();
  await click('呼叫设备'); await waitLog(/Offer cached, waiting for user/, after); await command('cmd reject');
  await waitUi('待机'); await waitLog(/Rejecting call from/, after);
  results.push({ scenario: 'esp32-rejects-app', passed: true });
  await finish();
}

async function runCalls() {
  await begin(`设备呼出，通话 ${durationFor('device')} 秒`);
  let after = await anchor();
  await command('cmd ring'); await waitUi('设备来电'); await click('接听来电');
  await finishMediaCall(await connected('esp32-calls-app', after, durationFor('device')), async () => {
    const hangupAfter = await anchor();
    await click('挂断通话'); await waitUi('待机');
    await waitLog(/Received bye, closing connection/, hangupAfter);
    results.push({ scenario: 'app-hangup-received-by-esp32', passed: true });
  });
  await pause(1500);

  await begin(`App 呼出，通话 ${durationFor('app')} 秒`);
  after = await anchor();
  await click('呼叫设备'); await waitLog(/Offer cached, waiting for user/, after); await command('cmd answer');
  await finishMediaCall(await connected('app-calls-esp32', after, durationFor('app')), async () => {
    await command('cmd close'); await waitUi('待机');
    results.push({ scenario: 'esp32-hangup-received-by-app', passed: true });
  });
  await pause(1500);

  if (browserModule) {
    await begin('App 拒接后 Edge 仍能接听');
    // In the demo, any additional endpoint can remain ringing after the App declines.
    const {chromium} = createRequire(import.meta.url)(resolve(browserModule));
    const browser = await chromium.launch({headless: true, channel: 'msedge',
      args: ['--use-fake-ui-for-media-stream', '--use-fake-device-for-media-stream', '--mute-audio']});
    try {
      const page = await browser.newPage();
      await page.goto(`https://voice.2811.top/index2.html?device=${device}`);
      await page.waitForFunction(() => registered && ws?.readyState === WebSocket.OPEN);
      after = await anchor();
      await command('cmd ring'); await waitUi('设备来电');
      const answer = page.locator('#btnAnswer');
      await answer.waitFor();
      await page.waitForFunction(() => !document.querySelector('#btnAnswer').disabled);
      await click('拒接'); await waitUi('待机');
      const beforeAnswer = await anchor();
      await answer.click({timeout: 3000});
      await finishMediaCall(await waitEdgeAfterDecline(page, beforeAnswer), async () => {
        await waitLog(/reason=webrtc_connected/, after);
        await waitLog(/Send A:\d+ \[[1-9]\d*:[1-9]\d*\] Recv A:\d+ \[[1-9]\d*:[1-9]\d*\]/, after);
        await waitUi('待机');
        const beforeHangup = await anchor();
        await page.locator('#btnHangup').click({timeout: 3000});
        await waitLog(/Received bye, closing connection/, beforeHangup);
        results.push({ scenario: 'app-declines-other-endpoint-answers', passed: true });
      });
      await pause(2500);

      await begin('App 和 Edge 同时抢接');
      const signals = [];
      page.on('websocket', ws => ws.on('framereceived', ({payload}) => {
        try { signals.push(JSON.parse(payload)); } catch {}
      }));
      await page.reload();
      await page.waitForFunction(() => registered && ws?.readyState === WebSocket.OPEN);
      after = await anchor();
      await command('cmd ring');
      await Promise.all([waitUi('设备来电'), page.waitForFunction(() => !document.querySelector('#btnAnswer').disabled)]);
      const tap = await button('接听来电');
      await Promise.allSettled([adb('shell','input','tap', ...tap), answer.click({timeout: 3000})]);
      const until = Date.now() + 10000;
      const outcome = () => signals.find(frame => frame.type === 'claim_granted' ||
        frame.type === 'reject' && frame.data === 'answered_elsewhere');
      while (!outcome() && Date.now() < until) await pause(150);
      const decision = outcome();
      if (!decision) throw Error('Edge 未收到抢接结果');
      await waitLog(/reason=webrtc_connected/, after);
      await waitLog(/Send A:-?\d+ \[[1-9]\d*:[1-9]\d*\] Recv A:-?\d+ \[[1-9]\d*:[1-9]\d*\]/, after);
      const edgeWon = decision.type === 'claim_granted';
      const raceHangup = await anchor();
      if (edgeWon) {
        await page.waitForFunction(() => pc?.connectionState === 'connected');
        await waitUi(/text="[^"]*已由[^"]*接听/);
        await page.locator('#btnHangup').click({timeout: 3000});
      } else {
        await waitConnectedUi();
        await page.waitForFunction(() => pc === null && document.querySelector('#callStatus').textContent.includes('接听'));
        await click('挂断通话');
      }
      await waitLog(/Received bye, closing connection/, raceHangup);
      const links = (await logs()).filter(l => l > after && /reason=webrtc_connected/.test(l)).length;
      if (links !== 1) throw Error('抢接没有只建立一路媒体');
      report.current.winner = edgeWon ? 'Edge' : 'App';
      await finish();
    } finally {
      await browser.close();
    }
  } else if (args.includes('--sole-endpoint')) {
    after = await anchor();
    await command('cmd ring'); await waitUi('设备来电'); await click('拒接'); await waitUi('待机');
    await waitLog(/Received message type: reject|Call rejected by peer/, after);
    results.push({ scenario: 'sole-app-rejects-esp32', passed: true });
  } else {
    results.push({scenario: 'app-declines', skipped: 'Set VOICE_TEST_PLAYWRIGHT for a second endpoint or --sole-endpoint when isolated'});
  }
  await pause(2500);

  await runDeviceReject();
  await pause(1500);

  await begin('挂断和拒接后重拨');
  after = await anchor();
  await command('cmd ring'); await waitUi('设备来电'); await click('接听来电');
  await connected('redial-after-hangup-and-reject', after, 15);
  await command('cmd close'); await waitUi('待机');
  await finish();

  if (checkWake) {
    const pkg = 'com.youkong.voiceintercom';
    if ((await adb('shell', 'getprop', 'ro.kernel.qemu')).trim() !== '1') throw Error('Screen-off test requires an emulator');
    const uid = (await adb('shell', 'cmd', 'package', 'list', 'packages', '-U', pkg)).match(/uid:(\d+)\b/)?.[1];
    if (!uid) throw Error('Cannot identify ringtone playback owner');
    const ringtone = async expected => {
      for (let i = 0; i < 10; i++) {
        const dump = await adb('shell', 'dumpsys', 'audio');
        const players = dump.slice(dump.indexOf('PlaybackActivityMonitor dump time')).split('players events:')[0];
        const playing = players.split('\n').some(line => line.includes(`u/pid:${uid}/`) && /state:started\b.*USAGE_NOTIFICATION_RINGTONE\b/.test(line));
        if (playing === expected) return;
        await pause(300);
      }
      throw Error(`Expected ringtone playback=${expected}`);
    };
    const reopen = async () => {
      await adb('shell', 'am', 'start', '-n', `${pkg}/.MainActivity`);
      await waitUi('待机'); await pause(2500);
    };
    await pause(2500);
    await adb('shell', 'input', 'keyevent', '4');
    await pause(1000);
    const svc = await adb('shell', 'dumpsys', 'activity', 'services', pkg);
    if (!svc.includes('isForeground=true')) throw Error('CallService did not stay in the foreground after leaving the App');
    await begin('后台来电，从通知栏接听');
    after = await anchor(); await command('cmd ring'); await ringtone(true);
    await adb('shell', 'cmd', 'statusbar', 'expand-notifications'); await pause(800);
    await click('(?:接听|Answer|ANSWER)', true);
    await connected('background-notification-answer', after, 15);
    await ringtone(false);
    await command('cmd close'); await reopen();
    await finish();

    const lock = (await adb('shell', 'locksettings', 'get-disabled')).trim();
    if (!/^(true|false)$/.test(lock)) throw Error('Cannot read emulator keyguard setting');
    await begin('锁屏来电和接听');
    try {
      if (lock === 'true') await adb('shell', 'locksettings', 'set-disabled', 'false');
      await adb('shell', 'input', 'keyevent', '3');
      await adb('shell', 'input', 'keyevent', '223');
      await pause(1000);
      after = await anchor(); await command('cmd ring'); await ringtone(true);
      await waitUi('设备来电');
      const policy = await adb('shell', 'dumpsys', 'window', 'policy');
      if (!/showing=true|mShowingLockscreen=true|mKeyguardShowing=true/.test(policy)) throw Error('Keyguard was not showing on incoming call');
      await click('接听来电'); await connected('lockscreen-answer', after, 15);
      await ringtone(false);
      await command('cmd close');
    } finally {
      await adb('shell', 'input', 'keyevent', '224');
      if (lock === 'true') await adb('shell', 'locksettings', 'set-disabled', 'true');
      await adb('shell', 'wm', 'dismiss-keyguard');
    }
    await reopen();
    await finish();
  }
}

async function finishRun(appVersion, androidApi) {
  const failures = report.rounds.filter(round => !round.pass).map(({name, reason}) => ({name, reason}));
  const passed = failures.length === 0;
  await fs.writeFile(`${output}/results.json`, JSON.stringify({ passed, device, startedAt, completedAt: new Date().toISOString(),
    appVersion, androidApi, transport: '实机 ESP32-S3，公网信令和 TURN', results, failures,
    ...(passed ? {} : {error: failures[0].reason}) }, null, 2));
  report.phase = 'complete';
  if (!passed) process.exitCode = 1;
  console.log(passed ? 'ALL REAL ESP32 CALL FLOW CHECKS PASSED' : 'REAL ESP32 CALL FLOW CHECKS COMPLETED WITH FAILURES');
}
