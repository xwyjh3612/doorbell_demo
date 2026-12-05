// Retain only timestamped WebRTC states, omitting other logcat data.
export function appMediaStates(log, start, end) {
  return log.split(/\r?\n/).flatMap(line => {
    const match = /^\s*(\d+\.\d+)\s+.*\bVoiceIntercom\s*:\s*音频连接：(NEW|CONNECTING|CONNECTED|DISCONNECTED|FAILED|CLOSED)\s*$/.exec(line);
    if (!match) return [];
    const at = Math.round(Number(match[1]) * 1000);
    return at >= start && at <= end ? [{at:new Date(at).toISOString(), state:match[2]}] : [];
  });
}
