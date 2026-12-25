import assert from 'node:assert/strict';
import {test} from 'node:test';
import {deviceIdleOutcome,findCachedOffer,findCrossedStop,findMediaClose,offerOrigin,recordMediaSetupSerial} from '../tools/voice-stability/edge-call-evidence.mjs';

test('a delayed offer and bye from the previous call cannot satisfy a new dial', () => {
  const sdp = id => `v=0\r\no=- ${id} 2 IN IP4 127.0.0.1\r\n`;
  const net = m => 'I MQTT_SIG: MQTT SUB [/voice/test/device/down]: '+JSON.stringify(m);
  const old = net({type:'offer',from:'same-client',data:sdp('100')});
  const next = net({type:'offer',from:'same-client',data:sdp('200')});
  const bye = net({type:'bye',from:'same-client'});
  const cached = 'Offer cached, waiting for user to answer/reject';
  const ringing = '通话状态切换: idle -> incoming, reason=remote_offer';
  const seen = [old, cached, ringing, bye, next, '远端挂断收尾完成: 0 ms'];
  const expected = offerOrigin(sdp('200'));
  assert.equal(findCachedOffer(seen, expected), undefined);
  assert.equal(findCachedOffer([...seen, cached], expected), undefined);
  assert.equal(findCachedOffer([...seen, cached, ringing], expected), cached);
  assert.equal(findCachedOffer([...seen, ringing], expected), 'ringing',
    'ringing is valid evidence when the serial tail rotated past the cache line');
});

test('a complete offer with extra serial bytes still requires the right origin and ring', () => {
  const sdp = 'v=0\r\no=- 5931845683824720558 2 IN IP4 127.0.0.1\r\na=x-test:{"end":"}\\\\"}\r\n';
  const mqtt = 'I MQTT_SIG: MQTT SUB [/voice/test/device/down]: ';
  const body = JSON.stringify({type:'offer', data:sdp, metadata:{relay:true}});
  const offer = mqtt + body + 'x'.repeat(512);
  const cached = 'Offer cached, waiting for user to answer/reject';
  const ringing = '通话状态切换: idle -> incoming, reason=remote_offer';
  const expected = offerOrigin(sdp);
  assert.equal(findCachedOffer([offer, cached, ringing], expected), cached);
  assert.equal(findCachedOffer([offer, cached], expected), undefined);
  assert.equal(findCachedOffer([offer, cached, ringing], '100 2'), undefined);
  assert.equal(findCachedOffer([mqtt + body.slice(0,-1), cached, ringing], expected), undefined);
  assert.equal(findCachedOffer([offer, cached, ringing, mqtt + '{"type":"bye"}extra'], expected), undefined);
});

test('a remote bye can finish through the USB socket without the normal close log', () => {
  const bye = '11:44:01.708 MQTT_SIG: Received message type: bye';
  const dtls = '11:44:01.528 DTLS: Detected DTLS connection close ret -30848';
  const usb = '11:44:01.724 VOICE_USB_UDP: USB UDP closed: tx=329 rx=111 tx_dropped=0';
  assert.equal(findMediaClose([dtls, bye, usb]), usb);
  assert.equal(findMediaClose([dtls, usb]), undefined, 'a local disconnect does not prove the remote bye arrived');
  assert.equal(findMediaClose([bye, usb]), undefined, 'closing a different socket is not a call teardown');
  assert.equal(findMediaClose([dtls, bye]), undefined, 'receiving bye does not prove USB was closed');
  const normal = '远端挂断收尾完成: 0 ms';
  assert.equal(findMediaClose([normal]), normal);
});

test('the server reject can precede the crossed-call stop on the ESP32', () => {
  const connecting = '11:36:22.137 outgoing -> outgoing_connecting, reason=peer_accepted';
  const stopped = '11:36:22.732 dI (650685) Canceling crossed incoming and outgoing calls';
  assert.equal(findCrossedStop([connecting]), undefined);
  assert.equal(findCrossedStop([connecting, stopped]), stopped);
});

test('a stale call is closed before the next scenario dials', () => {
  const idle = 'I DOOR_BELL: 当前已经空闲，忽略挂断请求';
  assert.deepEqual(deviceIdleOutcome([idle]), {idle}, 'an idle device confirms readiness');
  const close = ['I DOOR_BELL: User closing call',
    'I DOOR_BELL: 关闭媒体连接，保留 MQTT 信令以便再次通话'];
  assert.deepEqual(deviceIdleOutcome(close), {closed: close[1]},
    'the close command tears the leftover call down');
  const old = 'I DOOR_BELL: 远端挂断收尾完成: 0 ms';
  assert.equal(deviceIdleOutcome([old]), undefined,
    'an older teardown in the serial tail does not prove this close finished');
  const fresh = 'I DOOR_BELL: 远端挂断收尾完成: 5 ms';
  assert.deepEqual(deviceIdleOutcome([old, 'I DOOR_BELL: User closing call', fresh]), {closed: fresh});
});

test('setup evidence retains early cell and TURN events across serial tail rotation', () => {
  const line = (n, text) => `2026-12-06T17:56:17.${String(n).padStart(6,'0')} I (${n}) ${text}`;
  const cell = line(1,'network_4g: USB_CELL_DIAG cell_changed=1 area_changed=0');
  const start = line(2,'AGENT: Send allocate now');
  const noise = line(3,'MQTT_SIG: payload with I (2) AGENT: Send allocate now');
  const retries = Array.from({length:60}, (_,i)=>line(4+i,'AGENT: 1 Failed to receive request'));
  const dtls = line(64,'DTLS: Server handshake success');
  const setup = {};
  let cursor = recordMediaSetupSerial(setup,[cell,start,noise,...retries.slice(0,30)]);
  cursor = recordMediaSetupSerial(setup,[...retries.slice(25,40)],cursor);
  cursor = recordMediaSetupSerial(setup,[...retries.slice(40),dtls],cursor);
  recordMediaSetupSerial(setup,[...retries.slice(40),dtls],cursor);
  assert.deepEqual(setup.serialEvidence.slice(0,2),[cell,start]);
  assert.equal(setup.serialEvidence.at(-1),dtls);
  assert.equal(setup.serialEvidence.length,48);
  assert.equal(new Set(setup.serialEvidence).size,48);
  assert(!setup.serialEvidence.includes(noise));
});
