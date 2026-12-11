import assert from 'node:assert/strict';
import test from 'node:test';
import { preparePrivateAvd, TestAvdUnavailable } from './private-adb.mjs';

const ports = { serverPort: 15040, transportPort: 15561 };
const name = 'VoiceStability_API35';
const endpoint = '127.0.0.1:15561';
const readName = ['-s', endpoint, 'shell', 'getprop', 'ro.boot.qemu.avd_name'];
const notFound = () => Error(`Command failed: adb shell getprop ro.boot.qemu.avd_name\r\nadb.exe: device '${endpoint}' not found\r\n`);
const offline = () => Error('adb.exe: device offline');

function fixture(...responses) {
  const calls = [];
  const adb = async (...args) => {
    assert.deepEqual(args.slice(0, 2), ['-P', String(ports.serverPort)]);
    calls.push(args.slice(2));
    assert.ok(responses.length, 'unexpected additional ADB call');
    const response = responses.shift();
    if (response instanceof Error) throw response;
    return response;
  };
  return { adb, calls };
}

test('a healthy test emulator only needs an identity check', async () => {
  const { adb, calls } = fixture(name + '\r\n');
  assert.equal(await preparePrivateAvd(adb, ports, name), false);
  assert.deepEqual(calls, [readName]);
});

test('reattaches the configured endpoint after the private daemon loses its devices', async () => {
  const { adb, calls } = fixture(notFound(), `connected to ${endpoint}`, name);
  assert.equal(await preparePrivateAvd(adb, ports, name), true);
  assert.deepEqual(calls, [readName, ['connect', endpoint], readName]);
});

test('replaces only the stale transport and waits for the identity query to work', async () => {
  const { adb, calls } = fixture(offline(), 'disconnected', 'connected', offline(), name);
  assert.equal(await preparePrivateAvd(adb, ports, name), true);
  assert.deepEqual(calls, [readName, ['disconnect', endpoint], ['connect', endpoint], readName, readName]);
});

test('an attached endpoint with the wrong emulator name remains unavailable', async () => {
  const { adb, calls } = fixture(notFound(), 'connected', 'DifferentAVD');
  await assert.rejects(preparePrivateAvd(adb, ports, name), { name: 'TestAvdUnavailable', message: /实际为 DifferentAVD/ });
  assert.deepEqual(calls, [readName, ['connect', endpoint], readName]);
});

test('an endpoint still missing after reconnecting fails before any App actions', async () => {
  const { adb, calls } = fixture(notFound(), `cannot connect to ${endpoint}`, notFound(), notFound(), notFound());
  await assert.rejects(preparePrivateAvd(adb, ports, name), TestAvdUnavailable);
  assert.deepEqual(calls, [readName, ['connect', endpoint], readName, readName, readName]);
});
