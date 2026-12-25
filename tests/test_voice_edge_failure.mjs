import assert from 'node:assert/strict';
import {test} from 'node:test';
import {
  classifyLongCallTermination,
  isTransientRelayLookupFailure,
  relayPreflightFailure,
  signalingFailure,
  unexpectedTransportFailure,
} from '../tools/voice-stability/edge-failure.mjs';

test('a peer close after media loss is not reported as an ESP32 restart', () => {
  const result = classifyLongCallTermination([
    '2026-12-16T12:53:10.982830 I (507887777) webrtc: Send A:1020341 [100:4800] Recv A:2594876 [0:0]',
    '2026-12-16T12:53:25.615400 I (507902405) webrtc: PeerConnectionState: 1',
  ]);
  assert.equal(result.firmware, null);
  assert.match(result.peerClosed, /PeerConnectionState: 1/);
  assert.equal(unexpectedTransportFailure(0), '长通话期间 WebRTC 媒体链路断开（ESP32 串口仍在运行）');
});

test('an explicit panic remains a firmware failure', () => {
  const result = classifyLongCallTermination([
    'I (123) webrtc: PeerConnectionState: 8',
    'Guru Meditation Error: Core 0 panic',
  ]);
  assert.match(result.firmware, /Guru Meditation/);
  assert.match(result.peerClosed, /PeerConnectionState: 8/);
});

test('ordinary media lines do not produce a terminal classification', () => {
  assert.deepEqual(classifyLongCallTermination([
    'I (123) webrtc: Send A:20 [100:4800] Recv A:20 [50:2450]',
  ]), {firmware: null, peerClosed: null});
});

test('a recovered fragmented DTLS handshake is not a long-call failure', () => {
  const result = classifyLongCallTermination([
    'E (123) DTLS: Server handshake return -0x7080',
    'I (124) WIFI_ICE: Joined fragmented DTLS ClientHello: 267 -> 1442 bytes',
    'I (125) DTLS: SRTP connected OK',
    'I (126) webrtc: PeerConnectionState: 7',
  ]);
  assert.equal(result.firmware, null);
  assert.equal(result.peerClosed, null);
});

test('a relay failure caused by a 701 host lookup error can be retried', () => {
  assert.equal(isTransientRelayLookupFailure({
    pass: false,
    reason: '呼叫失败：没有取得可用的中继地址',
    iceErrors: [
      {endpoint: 'Edge-A', events: []},
      {endpoint: 'Edge-B', events: [
        {code: 701, text: 'STUN host lookup received error.'},
        {code: 701, text: 'TURN host lookup received error.'},
      ]},
    ],
  }), true);
});

test('relay allocation and media failures are not hidden by the DNS retry', () => {
  assert.equal(isTransientRelayLookupFailure({
    pass: false,
    reason: '呼叫失败：没有取得可用的中继地址',
    iceErrors: [{endpoint: 'Edge-A', events: [{code: 701, text: 'TURN allocate timeout.'}]}],
  }), false);
  assert.equal(isTransientRelayLookupFailure({
    pass: false,
    reason: 'ESP32 在媒体连接阶段报错',
    iceErrors: [{endpoint: 'Edge-A', events: [{code: 701, text: 'TURN host lookup received error.'}]}],
  }), false);
});

test('relay preflight stops before calls when the compatibility host cannot resolve', () => {
  assert.equal(relayPreflightFailure({
    candidates: [],
    errors: [{code: 701, text: 'TURN host lookup received error.'}],
  }), '兼容 TURN 中继不可用：STUN/TURN 主机解析失败');
});

test('relay preflight accepts a public relay candidate and rejects an empty result', () => {
  assert.equal(relayPreflightFailure({
    candidates: [{protocol: 'udp', address: '139.129.34.198', port: 50000}],
    errors: [],
  }), null);
  assert.equal(relayPreflightFailure({
    candidates: [],
    errors: [{code: 701, text: 'TURN allocate timeout.'}],
  }), '网页 ICE 预检未取得公网中继地址');
});

test('a reconnected broker clears the signaling failure', () => {
  assert.equal(signalingFailure([
    'I (123) WIFI_MQTT: MQTT connect failed',
    'I (124) WIFI_MQTT: 连接服务失败，将退避重试（1）',
    'I (125) WIFI_MQTT: 语音对讲服务已连接',
    'I (126) MQTT_SIG: MQTT connected; restoring signaling on worker',
  ]), null);
});

test('a dropped signaling session is reported as a broker outage', () => {
  for (const down of [
    'I (127) WIFI_MQTT: MQTT connect failed',
    'E (128) WIFI_MQTT: No PING_RESP, disconnected',
    'I (129) WIFI_MQTT: 连接服务失败，将退避重试（2）',
    'E (130) MQTT_SIG: 通话中 MQTT 重连失败',
  ]) {
    assert.equal(signalingFailure([
      'I (125) WIFI_MQTT: 语音对讲服务已连接',
      down,
    ]), '设备信令未连接（MQTT 正在重连）');
  }
});

test('a serial tail without signaling history is left to the other checks', () => {
  assert.equal(signalingFailure([
    'I (200) webrtc: Send A:20 [100:4800] Recv A:20 [50:2450]',
    'I (201) WIFI_ICE: Joined fragmented DTLS ClientHello: 267 -> 1442 bytes',
  ]), null);
});
