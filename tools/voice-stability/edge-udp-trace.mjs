import {mkdtemp, readFile, rm, rmdir, writeFile} from 'node:fs/promises';
import {dirname, join, resolve} from 'node:path';

const TURN_PORT = 3478;
const TIMING_FILE = 'edge-turn-udp.json';

export function turnUdpTiming(log, calls, port = TURN_PORT) {
 const types = log.constants?.logEventTypes;
 const epochOffset = Number(log.constants?.timeTickOffset);
 if (!Number.isSafeInteger(types?.UDP_BYTES_RECEIVED) ||
     !Number.isSafeInteger(types?.UDP_BYTES_SENT) || !Number.isSafeInteger(epochOffset)) {
  throw Error('Edge NetLog 缺少 UDP 事件或时钟基准');
 }
 const windows = calls.flatMap(call => {
  const start = call?.mediaStartedAtMs;
  const elapsed = call?.samples?.at(-1)?.atMs;
  return Number.isSafeInteger(start) && Number.isSafeInteger(elapsed)
   ? [[start - 3000, start + elapsed + 2000]] : [];
 });
 const packets = [];
 for (const event of log.events) {
  const direction = event.type === types.UDP_BYTES_RECEIVED ? 'rx' : event.type === types.UDP_BYTES_SENT ? 'tx' : null;
  if (!direction || !event.params?.address?.endsWith(`:${port}`)) continue;
  const at = Number(event.time) + epochOffset;
  const socket = event.source?.id;
  const length = event.params.byte_count;
  if (Number.isSafeInteger(at) && Number.isSafeInteger(socket) && Number.isSafeInteger(length) && length >= 0 &&
      windows.some(([start, end]) => at >= start && at <= end)) {
   packets.push([at, socket, direction, length]);
  }
 }
 return packets;
}

export async function openEdgeUdpTrace(reportPath, port = TURN_PORT) {
 const batch = dirname(resolve(reportPath));
 const scratch = await mkdtemp(join(batch, '.edge-netlog-'));
 const raw = join(scratch, 'netlog.json');
 return {
  args: [`--log-net-log=${raw}`, '--net-log-capture-mode=Default', '--net-log-max-size-mb=48'],
  async finish(calls) {
   try {
    if (!calls.some(call => call?.mediaStartedAtMs && call.samples?.length)) return {status: 'no-long-call'};
    const packets = turnUdpTiming(JSON.parse(await readFile(raw, 'utf8')), calls, port);
    const rx = packets.filter(packet => packet[2] === 'rx').length;
    await writeFile(join(batch, TIMING_FILE), JSON.stringify({
     columns: ['unixMs', 'socket', 'direction', 'datagramBytes'], packets,
    }));
    return {status: packets.length ? 'recorded' : 'no-turn-udp', file: TIMING_FILE, rx, tx: packets.length - rx};
   } finally {
    await rm(raw, {force: true});
    await rmdir(scratch);
   }
  },
 };
}
