// Compare advancement of the ESP32 receive media clock to its uptime.
// This detects a change in delay, not absolute one-way latency or playback.
export class DeviceReceiveTrend {
  last;
  elapsed = 0;
  ticks = 0;
  rate;

  observe(line) {
    const fields = line?.match(/I \((\d+)\) webrtc: Send A:-?\d+ \[\d+:\d+\] Recv A:(-?\d+) \[/);
    if (!fields) return;
    const point = {clock: Number(fields[1]), pts: Number(fields[2]) >>> 0};
    const previous = this.last;
    if (previous && point.clock <= previous.clock) return;
    this.last = point;
    if (!previous) return;
    const observed = point.clock - previous.clock;
    // Treat signed or unsigned 32-bit RTP wrap as normal progression.
    const media = (point.pts - previous.pts) >>> 0;
    if (media > 48 * (observed + 5000)) {
      this.elapsed = this.ticks = 0;
      this.rate = undefined;
      return;
    }
    this.elapsed += observed;
    this.ticks += media;
    if (!this.rate && this.elapsed >= 20000) {
      const pace = this.ticks / this.elapsed;
      // Libraries report milliseconds or scaled audio RTP ticks. The demo
      // sends 48 kHz Opus and the 16 kHz device currently logs 3 ticks/ms.
      this.rate = [1, 3, 48].find(rate => Math.abs(pace / rate - 1) <= .025);
    }
    if (this.rate) return Math.round(this.elapsed - this.ticks / this.rate);
  }
}
