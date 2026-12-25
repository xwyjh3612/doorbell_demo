import assert from 'node:assert/strict';
import {test} from 'node:test';
import {MediaRecovery,RECOVERY_WINDOW_MS,deviceReceiveRate,edgeJitterBuffer} from '../tools/voice-stability/media-recovery.mjs';

test('a playout backlog can outlast both the target delay and the network minimum', () => {
  const before = [{id:'audio',emitted:96000,buffer:2880,bufferTarget:1920,bufferMinimum:1920}];
  assert.deepEqual(edgeJitterBuffer([
    {id:'audio',emitted:144000,buffer:98784,bufferTarget:2880,bufferMinimum:2880},
    {id:'replaced',emitted:48000,buffer:480000},
  ],before),{browserBufferMs:1998,browserBufferTargetMs:20,browserBufferMinimumMs:20});
  assert.deepEqual(edgeJitterBuffer([{id:'audio',emitted:144000,buffer:7680}],before),{browserBufferMs:100});
  assert.deepEqual(edgeJitterBuffer([{id:'audio',emitted:96000,buffer:2880}],before),{});
});

test('a burst and a single normal sample do not count as stable recovery', () => {
  const recovery = new MediaRecovery('delay threshold', 10000, 'edge');
  for(const [ms,pps,delay] of [[10000,8,2100],[12000,108,1900],[14000,50,1200],
    [16000,51,850],[18000,50,240],[20000,50,600],[22000,49,190],[24000,50,180]])
    recovery.observe(ms,pps,delay);
  assert.equal(recovery.summary.receiveRecoveredAfterMs,4000);
  assert.equal(recovery.summary.delayRecoveredAfterMs,12000);
  assert.equal(recovery.finish(10000+RECOVERY_WINDOW_MS+200,'window-ended').message,'delay threshold');
  assert.equal(recovery.summary.observedMs,300000);
  assert.equal(recovery.summary.finalDelay.stableBelowOneSecond,false);
});

test('stale audio times and samples beyond the window do not confirm recovery', () => {
  const recovery=new MediaRecovery('device stall',10000,'device');
  const line=(t,n)=>`I (${t}) webrtc: Send A:20 [100:4800] Recv A:999 [${n}:40]`;
  assert.equal(deviceReceiveRate(line(4000,50),line(2000,0)),25);
  assert.equal(deviceReceiveRate(line(4200,50),line(4200,50)),undefined);
  recovery.observe(10000+RECOVERY_WINDOW_MS-2000,25,999);
  recovery.observe(10000+RECOVERY_WINDOW_MS+1,25,80);
  recovery.observe(10000+RECOVERY_WINDOW_MS+2000,25,80);
  assert.equal(recovery.summary.receiveRecoveredAfterMs,null);
  assert.equal(recovery.summary.delayRecoveredAfterMs,null);
});

test('five-minute summary distinguishes early recovery, a relapse, and the eventual settled delay', () => {
  const recovery = new MediaRecovery('delay threshold', 10000, 'edge');
  for(const [offset,delay] of [[0,2100],[8000,950],[10000,900],[42000,1700]])
    recovery.observe(10000+offset,50,delay);
  for(let offset=260000; offset<=298000; offset+=2000)
    recovery.observe(10000+offset,50,offset===286000 ? 360 : 150);
  recovery.finish(10000+RECOVERY_WINDOW_MS,'window-ended');
  assert.equal(recovery.summary.subSecondRecoveredAfterMs,8000);
  assert.equal(recovery.summary.subSecondRelapses,1);
  assert.deepEqual(recovery.summary.finalDelay,{lastMs:150,lastSampleAgeMs:2000,peakMs:2100,
    finalWindowMs:30000,samples:15,sampledSpanMs:28000,medianMs:150,p90Ms:150,maxMs:360,
    consecutiveBelowOneSecondMs:38000,stableBelowOneSecond:true});
  assert.equal(recovery.recovered(),true);
});

test('a lag that never came back stays a failure', () => {
  // Batch 00365 spiked to 1380 ms and fell back to 179 ms two seconds later, so
  // the soak may continue. A lag that keeps growing must still fail.
  const recovery=new MediaRecovery('device drift',0,'device');
  for(let offset=0;offset<=298000;offset+=2000)recovery.observe(offset,25,1200+offset/1000);
  recovery.finish(RECOVERY_WINDOW_MS,'window-ended');
  assert.equal(recovery.summary.finalDelay.stableBelowOneSecond,false);
  assert.equal(recovery.recovered(),false);
});

test('a stale final sample does not count as recovery', () => {
  const recovery=new MediaRecovery('device drift',0,'device');
  for(let offset=262000;offset<=270000;offset+=2000)recovery.observe(offset,25,140);
  recovery.finish(RECOVERY_WINDOW_MS,'window-ended');
  assert.equal(recovery.summary.finalDelay.lastSampleAgeMs,30000);
  assert.equal(recovery.recovered(),false);
});

test('a gap in late samples breaks evidence of sustained recovery', () => {
  const recovery = new MediaRecovery('delay threshold', 0, 'device');
  for(let offset=262000; offset<=290000; offset+=2000)recovery.observe(offset,25,140);
  recovery.observe(298000,25,140);
  recovery.finish(RECOVERY_WINDOW_MS,'window-ended');
  assert.equal(recovery.summary.finalDelay.lastMs,140);
  assert.equal(recovery.summary.finalDelay.stableBelowOneSecond,false);
});
