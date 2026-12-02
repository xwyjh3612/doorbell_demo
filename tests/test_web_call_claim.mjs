import assert from 'node:assert/strict';
import {readFileSync} from 'node:fs';
import test from 'node:test';
import {runInNewContext} from 'node:vm';

const page = readFileSync(new URL('../audio_server/src/main/resources/static/index2.html', import.meta.url), 'utf8');
function scenario() {
  const nodes = new Map(), frames = [], media = [], timers = new Map();
  let tick = 0;
  const ctx = {
    document: {getElementById(id) {
      if (!nodes.has(id)) nodes.set(id, {textContent: '', disabled: false, value: 'browser'});
      return nodes.get(id);
    }},
    WebSocket: {OPEN: 1}, ws: {readyState: 1, send: value => frames.push(JSON.parse(value))},
    clearTimeout: id => timers.delete(id), setTimeout: fn => {timers.set(++tick, fn); return tick;},
    AbortController, log() {}, remoteCandidates: [], stopMediaTest() {}, stopAudioMeters() {}, playRingtone() {},
    pc: null, localStream: null, remoteAudio: null, pendingClaim: null, pendingCallerId: null, connectTimer: null,
    callOperation: null, currentCallState: 'idle', activeCallId: null, activePeer: null, incomingOffer: null,
    processOfferAutomatically: (offer, signal) => media.push({offer, signal})
  };
  ctx.updateCallStatus = (phase, text) => { ctx.currentCallState = phase; ctx.status = text; };
  ctx.resetCallState = () => ctx.updateCallStatus('idle', '');
  const functions = [
    ['sendSignaling(', '// ==================== 信令处理'],
    ['answerRing(', '// 拒接振铃'],
    ['handleIncomingOffer(', '// 自动处理offer'],
    ['closeCall(', '// ==================== WebRTC 基础功能'],
    ['matchesCall(', '  async function handleAnswer('],
    ['handleReject(', '  function handleTimeout(']
  ];
  for (const [start, end] of functions) {
    const from = page.indexOf('  function ' + start);
    const to = page.indexOf(end, from);
    assert(from >= 0 && to > from, start);
    runInNewContext(page.slice(from, to), ctx);
  }
  return {ctx, frames, media, timers, offer: callId => ctx.handleIncomingOffer({from:'esp', data:'offer', callId})};
}

test('declines a stale grant after another client answered, then starts media only for a fresh grant', () => {
  const {ctx, frames, media, timers, offer} = scenario();
  offer('first'); ctx.answerRing(); ctx.answerRing();
  assert.deepEqual(frames.map(({type,callId})=>[type,callId]), [['claim','first']]);
  assert.equal(media.length, 0);
  ctx.handleReject({from:'esp',data:'answered_elsewhere',callId:'first',answeredBy:'手机甲'});
  assert.equal(ctx.status, '已由「手机甲」接听');
  offer('next'); ctx.answerRing();
  ctx.handleClaimGranted({from:'esp',callId:'first'});
  ctx.handleClaimGranted({from:'wrong',callId:'next'});
  assert.equal(media.length, 0);
  ctx.handleClaimGranted({from:'esp',callId:'next'});
  ctx.handleClaimGranted({from:'esp',callId:'next'});
  assert.equal(media.length, 1);
  assert.equal(timers.size, 0);
  ctx.closeCall();
  assert.equal(media[0].signal.aborted, true);
});

test('times out a pending claim without starting media or affecting the next call', () => {
  const {ctx, frames, media, timers, offer} = scenario();
  offer('past'); ctx.answerRing();
  [...timers.values()][0]();
  ctx.handleClaimGranted({from:'esp',callId:'past'});
  assert.equal(ctx.status, '接听确认超时，请重试');
  assert.deepEqual(frames.map(({type,callId})=>[type,callId]), [['claim','past'],['bye','past']]);
  assert.equal(media.length, 0);
  offer(); ctx.answerRing();
  assert.equal(media.length, 1, 'a legacy untagged offer can still be answered');
});
