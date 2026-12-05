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

export function offerOrigin(sdp) {
  const origin = typeof sdp === 'string' && /^o=\S+ (\d+ \d+) /m.exec(sdp);
  return origin ? origin[1] : undefined;
}

// The device logs the MQTT message before handling it. Identify the cached
// offer by its SDP origin rather than accepting a ring from an earlier dial.
export function findCachedOffer(lines, expected) {
  if (!expected) return;
  let matching = false, cached, ringing = false;
  for (const line of lines) {
    const start = line.indexOf('MQTT SUB [');
    if (start >= 0) {
      const payload = line.indexOf(']: ', start);
      if (payload < 0) continue;
      let message;
      try { message = JSON.parse(line.slice(payload + 3)); } catch { continue; }
      if (message?.type === 'offer' || message?.type === 'bye') {
        matching = message.type === 'offer' && offerOrigin(message.data) === expected;
        cached = undefined;
        ringing = false;
      }
    } else if (matching) {
      if (/Offer cached, waiting for user/.test(line)) cached = line;
      if (/-> incoming, reason=remote_offer\b/.test(line)) ringing = true;
    }
  }
  if (ringing) return cached;
}
