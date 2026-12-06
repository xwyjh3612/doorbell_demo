export const RECOVERY_WINDOW_MS = 30000;
const NORMAL_DELAY_MS = 250;

// Measures are relative to the failure decision, not the onset of the glitch.
export class MediaRecovery {
  constructor(reason, failedAtMs, side) {
    this.summary = {reason, failedAtMs, side, windowMs: RECOVERY_WINDOW_MS,
      normalDelayMs: NORMAL_DELAY_MS, receiveRecoveredAfterMs: null, delayRecoveredAfterMs: null};
    this.pending = {};
  }

  observe(atMs, packetsPerSecond, delayMs) {
    const offset = atMs - this.summary.failedAtMs;
    if (offset < 0 || offset > RECOVERY_WINDOW_MS) return;
    const normalRate = this.summary.side === 'edge'
      ? packetsPerSecond >= 40 && packetsPerSecond <= 65
      : packetsPerSecond >= 20 && packetsPerSecond <= 32;
    this.check('receive', normalRate, offset);
    this.check('delay', Number.isFinite(delayMs) && delayMs <= NORMAL_DELAY_MS && packetsPerSecond > 0, offset);
  }

  check(metric, normal, atMs) {
    const field = `${metric}RecoveredAfterMs`;
    if (this.summary[field] !== null) return;
    if (!normal) delete this.pending[metric];
    else if (this.pending[metric] !== undefined) this.summary[field] = this.pending[metric];
    else this.pending[metric] = atMs;
  }

  finish(atMs, outcome) {
    this.summary.observedMs = Math.min(atMs - this.summary.failedAtMs, RECOVERY_WINDOW_MS);
    this.summary.outcome = outcome;
    return new Error(this.summary.reason);
  }
}

export function deviceReceiveRate(line, previousLine) {
  const pattern = /I \((\d+)\) webrtc: Send A:-?\d+ \[\d+:\d+\] Recv A:-?\d+ \[(\d+):\d+\]/;
  const current = line?.match(pattern), previous = previousLine?.match(pattern);
  if (!current || !previous) return;
  const time = Number(current[1]) - Number(previous[1]);
  if (time > 0 && time <= 3000) return 1000 * Number(current[2]) / time;
}
