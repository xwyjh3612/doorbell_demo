export const firmwareFailure =
  /Brownout detector|rst:0x|Ringbuffer.*full|Error create task.*afe_open|VOICE_AFE: start result=-|Guru Meditation|Interrupt wdt timeout|DTLS: Server handshake return -0x7080|reason=webrtc_connect_failed|网络状态: 已断开|WIFI.*disconnect/i;

const peerClosed = /PeerConnectionState: [18](?!\d)/;

export function classifyLongCallTermination(lines) {
  return {
    firmware: lines.find(line => firmwareFailure.test(line)) ?? null,
    peerClosed: lines.find(line => peerClosed.test(line)) ?? null,
  };
}

export function unexpectedTransportFailure(deviceAgeMs) {
  return deviceAgeMs < 20000
    ? '长通话期间 WebRTC 媒体链路断开（ESP32 串口仍在运行）'
    : '长通话期间 WebRTC 媒体链路断开';
}
