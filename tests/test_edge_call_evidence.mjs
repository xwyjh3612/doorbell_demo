import assert from 'node:assert/strict';
import {test} from 'node:test';
import {findCrossedStop,findMediaClose} from '../tools/voice-stability/edge-call-evidence.mjs';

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
