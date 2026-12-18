export const firmwareFailure =
  /Brownout detector|rst:0x|Ringbuffer.*full|Error create task.*afe_open|VOICE_AFE: start result=-|Guru Meditation|Interrupt wdt timeout|DTLS: Server handshake return -0x7080|reason=webrtc_connect_failed|网络状态: 已断开|WIFI.*disconnect/i;

const peerClosed = /PeerConnectionState: [18](?!\d)/;
const relayUnavailable = /^(?:呼叫|接听)失败：没有取得可用的中继地址$/;
const relayHostLookupError = /^(?:STUN|TURN) host lookup received error\.?$/i;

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

export function isTransientRelayLookupFailure(result) {
  if (result?.pass !== false || !relayUnavailable.test(String(result.reason ?? ''))) return false;
  return result.iceErrors?.some(endpoint => endpoint.events?.some(event =>
    Number(event.code) === 701 && relayHostLookupError.test(String(event.text ?? '').trim()))) ?? false;
}

export function relayPreflightFailure(result) {
  if (result?.candidates?.length) return null;
  const lookupFailure = result?.errors?.some(event =>
    Number(event?.code) === 701 && relayHostLookupError.test(String(event?.text ?? '').trim()));
  return lookupFailure
    ? '兼容 TURN 中继不可用：STUN/TURN 主机解析失败'
    : '网页 ICE 预检未取得公网中继地址';
}
