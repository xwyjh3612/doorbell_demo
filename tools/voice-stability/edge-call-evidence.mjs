const normalMediaClose = /远端挂断收尾完成|VOICE_AFE: stop result=0|当前已经空闲|reason=(?:remote_bye|local_close|remote_reject|call_timeout)/;
const crossedStop = /Canceling crossed incoming and outgoing calls|Received reject, closing connection/;

export function findMediaClose(lines) {
  let receivedBye = false;
  let dtlsClosed = false;
  let usbClosed = false;
  for (const line of lines) {
    if (normalMediaClose.test(line)) return line;
    // A peer DTLS close can start teardown before the queued MQTT event
    // runs. The latter then observes an idle call and skips its usual log.
    if (/MQTT_SIG: Received message type: bye\b/.test(line)) receivedBye = true;
    if (/DTLS: Detected DTLS connection close/.test(line)) dtlsClosed = true;
    if (dtlsClosed && /VOICE_USB_UDP: USB UDP closed:/.test(line)) usbClosed = true;
    if (receivedBye && usbClosed) return line;
  }
}

export function findCrossedStop(lines) {
  return lines.find(line => crossedStop.test(line));
}
