import assert from 'node:assert/strict';
import {test} from 'node:test';
import {MediaRecovery,deviceReceiveRate} from '../tools/voice-stability/media-recovery.mjs';

test('a burst and a single normal sample do not count as stable recovery', () => {
  const recovery = new MediaRecovery('delay threshold', 10000, 'edge');
  for(const [ms,pps,delay] of [[10000,8,2100],[12000,108,1900],[14000,50,1200],
    [16000,51,850],[18000,50,240],[20000,50,600],[22000,49,190],[24000,50,180]])
    recovery.observe(ms,pps,delay);
  assert.equal(recovery.summary.receiveRecoveredAfterMs,4000);
  assert.equal(recovery.summary.delayRecoveredAfterMs,12000);
  assert.equal(recovery.finish(40200,'window-ended').message,'delay threshold');
  assert.equal(recovery.summary.observedMs,30000);
});

test('stale audio times and samples beyond the window do not confirm recovery', () => {
  const recovery=new MediaRecovery('device stall',10000,'device');
  const line=(t,n)=>`I (${t}) webrtc: Send A:20 [100:4800] Recv A:999 [${n}:40]`;
  assert.equal(deviceReceiveRate(line(4000,50),line(2000,0)),25);
  assert.equal(deviceReceiveRate(line(4200,50),line(4200,50)),undefined);
  recovery.observe(38000,25,999);
  recovery.observe(40001,25,80);
  recovery.observe(42000,25,80);
  assert.equal(recovery.summary.receiveRecoveredAfterMs,null);
  assert.equal(recovery.summary.delayRecoveredAfterMs,null);
});
