export const RECOVERY_WINDOW_MS = 5 * 60 * 1000;
const NORMAL_DELAY_MS = 250;
const USABLE_DELAY_MS = 1000;
const FINAL_WINDOW_MS = 30000;
// Allow for an occasional polling delay while requiring continuous evidence.
const MAX_SAMPLE_GAP_MS = 5000;

const bufferCounters = [
  ['buffer', 'browserBufferMs'],
  ['bufferTarget', 'browserBufferTargetMs'],
  ['bufferMinimum', 'browserBufferMinimumMs'],
];

export function edgeJitterBuffer(current, previous) {
  const result = {};
  for (const row of current) {
    const old = previous?.find(p => p.id === row.id);
    const emitted = row.emitted - old?.emitted;
    if (!(emitted > 0)) continue;
    for (const [counter, field] of bufferCounters) {
      const delta = row[counter] - old[counter];
      if (Number.isFinite(delta) && delta >= 0) {
        result[field] = Math.max(result[field] ?? 0, Math.round(1000 * delta / emitted));
      }
    }
  }
  return result;
}

// Measures are relative to the failure decision, not the onset of the glitch.
export class MediaRecovery {
  constructor(reason, failedAtMs, side) {
    this.summary = {reason, failedAtMs, side, windowMs: RECOVERY_WINDOW_MS,
      normalDelayMs: NORMAL_DELAY_MS, receiveRecoveredAfterMs: null, delayRecoveredAfterMs: null,
      subSecondRecoveredAfterMs: null, subSecondRelapses: 0};
    this.pending = {};
    this.delayPoints = [];
    this.lastBelow = undefined;
    this.belowSince = undefined;
  }

  observe(atMs, packetsPerSecond, delayMs) {
    const offset = atMs - this.summary.failedAtMs;
    if (offset < 0 || offset > RECOVERY_WINDOW_MS) return;
    const normalRate = this.summary.side === 'edge'
      ? packetsPerSecond >= 40 && packetsPerSecond <= 65
      : packetsPerSecond >= 20 && packetsPerSecond <= 32;
    this.check('receive', normalRate, offset);
    const validDelay = Number.isFinite(delayMs) && packetsPerSecond > 0;
    this.check('delay', validDelay && delayMs <= NORMAL_DELAY_MS, offset);
    this.check('subSecond', validDelay && delayMs < USABLE_DELAY_MS, offset);
    if (!validDelay) {
      this.belowSince = undefined;
      return;
    }
    const previous = this.delayPoints.at(-1);
    const below = delayMs < USABLE_DELAY_MS;
    if (this.lastBelow && !below) this.summary.subSecondRelapses++;
    if (!below) this.belowSince = undefined;
    else if (this.belowSince === undefined || !previous || offset - previous.atMs > MAX_SAMPLE_GAP_MS) this.belowSince = offset;
    this.lastBelow = below;
    this.delayPoints.push({atMs: offset, delayMs});
  }

  check(metric, normal, atMs) {
    const field = `${metric}RecoveredAfterMs`;
    if (this.summary[field] !== null) return;
    if (!normal) delete this.pending[metric];
    else if (this.pending[metric] !== undefined) this.summary[field] = this.pending[metric];
    else this.pending[metric] = atMs;
  }

  // A cumulative lag that comes back to its normal baseline is a burst, not a
  // drift: a real clock drift never returns on its own. The observed window
  // only counts as recovered when it settled below one second with a fresh
  // sample and the media rate restored.
  recovered() {
    const final = this.summary.finalDelay;
    return Boolean(final?.stableBelowOneSecond && final.lastSampleAgeMs <= MAX_SAMPLE_GAP_MS &&
      this.summary.receiveRecoveredAfterMs !== null);
  }

  finish(atMs, outcome) {
    const observedMs = Math.min(atMs - this.summary.failedAtMs, RECOVERY_WINDOW_MS);
    this.summary.observedMs = observedMs;
    this.summary.outcome = outcome;
    const last = this.delayPoints.at(-1);
    if (last) {
      const tail = this.delayPoints.filter(p => p.atMs >= observedMs - FINAL_WINDOW_MS);
      const values = tail.map(p => p.delayMs).sort((a,b) => a-b);
      const p = fraction => values[Math.ceil(values.length * fraction) - 1];
      const age = observedMs - last.atMs;
      const belowMs = this.belowSince !== undefined && age <= MAX_SAMPLE_GAP_MS ? last.atMs - this.belowSince : 0;
      this.summary.finalDelay = {lastMs: last.delayMs, lastSampleAgeMs: age, peakMs: Math.max(...this.delayPoints.map(x=>x.delayMs)),
        finalWindowMs: FINAL_WINDOW_MS, samples: values.length, sampledSpanMs: tail.length ? tail.at(-1).atMs - tail[0].atMs : 0,
        medianMs: p(.5) ?? null, p90Ms: p(.90) ?? null, maxMs: values.at(-1) ?? null,
        consecutiveBelowOneSecondMs: belowMs, stableBelowOneSecond: belowMs >= FINAL_WINDOW_MS};
    }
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
