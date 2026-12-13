const REMOTE_END = /MQTT_SIG: Received (?:bye, closing connection|message type: bye)\b/;
const DEVICE_FAILURE = /Guru Meditation|PANIC|PeerConnectionState: [148](?!\d)|reason=webrtc_connect_failed|Ringbuffer.*full/;
const PEER_STATE = /^PeerConnectionState: [14]$/;

// A remote BYE makes the following peer close/reconnect states part of normal
// teardown. Fatal states and failures that happen before the BYE stay failures.
export function classifyCallDeviceLine(line, remoteEnded = false) {
  const nextRemoteEnded = remoteEnded || REMOTE_END.test(line);
  const event = DEVICE_FAILURE.exec(line)?.[0] ?? null;
  const expectedPeerClose = nextRemoteEnded && PEER_STATE.test(event ?? '');
  return {
    remoteEnded: nextRemoteEnded,
    event: expectedPeerClose ? null : event,
    expectedPeerClose,
  };
}
