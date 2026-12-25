const normalMediaClose = /远端挂断收尾完成|VOICE_AFE: stop result=0|当前已经空闲|reason=(?:remote_bye|local_close|remote_reject|call_timeout)/;
const crossedStop = /Canceling crossed incoming and outgoing calls|Received reject, closing connection/;
const mediaSetupLine = /^\S+ (?:esp> )?[IWEVD] \(\d+\) (?:network_4g: (?:USB_CELL_DIAG |网络状态: 已断开)|webrtc: PeerConnectionState: |AGENT: (?:[01] )?(?:Send allocate now|Failed to receive request|Failed to recv retry|Failed to send Permission Request|Connection OK|Channel bind success|Not find pair for Channel bind response)|DTLS: (?:Start to do|Server handshake|Client handshake|SRTP connected)|udp_socket: (?:USB TURN (?:Allocate|ChannelBind)|ICE 控制包接收队列满|DTLS 控制包接收队列满)|VOICE_USB_UDP: USB UDP (?:socket opened|closed))/;

// The serial bridge only keeps a recent tail. Keep the start and the latest
// events from each setup even when a burst of logs pushes the start out.
export function recordMediaSetupSerial(setup, lines, cursor) {
  if (!lines.length) return cursor;
  const evidence = setup.serialEvidence ??= [];
  const start = cursor ? lines.lastIndexOf(cursor) + 1 : 0;
  for (let i = start; i < lines.length; ++i) {
    if (mediaSetupLine.test(lines[i])) evidence.push(lines[i]);
  }
  if (evidence.length > 48) evidence.splice(16, evidence.length - 48);
  return lines.at(-1);
}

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

// The close command confirms an idle device, or tears the leftover call down.
// Only teardown lines after "User closing call" prove that this close finished;
// an older teardown still in the serial tail belongs to a previous call.
export function deviceIdleOutcome(lines) {
  const idle = lines.find(line => /当前已经空闲，忽略挂断请求/.test(line));
  if (idle) return {idle};
  const start = lines.findIndex(line => /User closing call/.test(line));
  if (start < 0) return;
  const after = lines.slice(start);
  const closed = after.find(line => /关闭媒体连接/.test(line)) ?? findMediaClose(after);
  return closed ? {closed} : undefined;
}

export function offerOrigin(sdp) {
  const origin = typeof sdp === 'string' && /^o=\S+ (\d+ \d+) /m.exec(sdp);
  return origin ? origin[1] : undefined;
}

function parseMqttLogObject(text) {
  text = text.trimStart();
  if (text[0] !== '{') return;
  // A complete JSON object can be followed by stray serial bytes. Ignore
  // braces inside strings, including the escaped SDP in an offer.
  let depth = 0, quoted = false;
  for (let i = 0; i < text.length; ++i) {
    const c = text[i];
    if (quoted) {
      if (c === '\\') ++i;
      else if (c === '"') quoted = false;
    } else if (c === '"') quoted = true;
    else if (c === '{') ++depth;
    else if (c === '}' && --depth === 0) {
      try { return JSON.parse(text.slice(0, i + 1)); } catch { return; }
    }
  }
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
      const message = parseMqttLogObject(line.slice(payload + 3));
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
  if (ringing) return cached ?? 'ringing';
}
