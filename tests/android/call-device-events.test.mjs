import assert from 'node:assert/strict';
import {test} from 'node:test';
import {classifyCallDeviceLine} from './call-device-events.mjs';

const time = '2026-12-13T21:13:00.176578';

test('a remote BYE makes the following peer close normal teardown', () => {
  const bye = classifyCallDeviceLine(
    `${time} I MQTT_SIG: Received bye, closing connection`);
  assert.equal(bye.remoteEnded, true);
  assert.equal(bye.event, null);

  for (const state of [1, 4]) {
    const close = classifyCallDeviceLine(
      `${time} I (278473000) webrtc: PeerConnectionState: ${state}`, bye.remoteEnded);
    assert.equal(close.remoteEnded, true);
    assert.equal(close.expectedPeerClose, true);
    assert.equal(close.event, null);
  }
});

test('the alternate remote BYE log has the same teardown semantics', () => {
  const received = classifyCallDeviceLine(
    `${time} I MQTT_SIG: Received message type: bye`);
  assert.equal(received.remoteEnded, true);
  const close = classifyCallDeviceLine(
    `${time} I (278473000) webrtc: PeerConnectionState: 1`, received.remoteEnded);
  assert.equal(close.expectedPeerClose, true);
  assert.equal(close.event, null);
});

test('an unexplained peer close remains a device failure', () => {
  for (const state of [1, 4, 8]) {
    const close = classifyCallDeviceLine(
      `${time} I (278473000) webrtc: PeerConnectionState: ${state}`);
    assert.equal(close.remoteEnded, false);
    assert.equal(close.expectedPeerClose, false);
    assert.equal(close.event, `PeerConnectionState: ${state}`);
  }
});

test('a remote BYE does not hide fatal device failures', () => {
  for (const [lineText, event] of [['Guru Meditation', 'Guru Meditation'], ['PANIC', 'PANIC'],
    ['reason=webrtc_connect_failed', 'reason=webrtc_connect_failed'],
    ['AFE Ringbuffer is full', 'Ringbuffer is full']]) {
    const line = classifyCallDeviceLine(
      `${time} I (278473000) webrtc: ${lineText}`, true);
    assert.equal(line.expectedPeerClose, false);
    assert.equal(line.event, event);
  }
});

test('a peer state before the remote BYE is not retroactively ignored', () => {
  const before = classifyCallDeviceLine(
    `${time} I (278473000) webrtc: PeerConnectionState: 1`);
  assert.equal(before.event, 'PeerConnectionState: 1');
  const bye = classifyCallDeviceLine(
    `${time} I MQTT_SIG: Received bye, closing connection`, false);
  assert.equal(bye.remoteEnded, true);
});
