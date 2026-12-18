import assert from 'node:assert/strict';
import {readFileSync} from 'node:fs';
import test from 'node:test';
import {runInNewContext} from 'node:vm';

const page = readFileSync(new URL('../audio_server/src/main/resources/static/index2.html', import.meta.url), 'utf8');
const browserIceFrom = page.indexOf('  function browserIceServers(');
const browserIceTo = page.indexOf('  function browserRemoteSdp(', browserIceFrom);
assert(browserIceFrom >= 0 && browserIceTo > browserIceFrom, 'Could not locate the production browser ICE function');
const browserIceSandbox = {};
runInNewContext(page.slice(browserIceFrom, browserIceTo), browserIceSandbox);
const from = page.indexOf('  function audioRelayDescription(');
const to = page.indexOf('  async function flushRemoteCandidates(', from);
assert(from >= 0 && to > from, 'Could not locate the production ICE gathering functions');
const sandbox = {setTimeout, clearTimeout, pc: null};
runInNewContext(page.slice(from, to), sandbox);
const {audioRelayDescription, voiceOnlyRemoteSdp, gatherRelayDescription} = sandbox;

const rtcp = 'a=candidate:0 2 UDP 92217342 192.0.2.10 50002 typ relay raddr 0.0.0.0 rport 0';
const rtp = 'a=candidate:0 1 UDP 92217343 192.0.2.10 50001 typ relay raddr 0.0.0.0 rport 0';
const privateRelay = rtp.replace('192.0.2.10 50001', '172.17.145.129 49026');
const publicRelay = rtp.replace('192.0.2.10', '139.129.34.198');
const makeSdp = (port, ...lines) => ['v=0', `m=audio ${port} UDP/TLS/RTP/SAVPF 109`, 'a=rtcp-mux', ...lines, ''].join('\r\n');

test('uses the TURN endpoint issued by signaling without rewriting it', () => {
  const servers = [{
    urls: ['stun:turn.vcall.75prc.cn:3478', 'turn:turn.vcall.75prc.cn:3478'],
    username: 'youkongcall',
    credential: 'test-credential',
  }];
  assert.deepEqual(browserIceSandbox.browserIceServers(servers), servers);
  assert.equal(page.includes('turn:voice.2811.top:3478?transport=udp'), false);
});

test('keeps only the advertised audio MID in a voice-only device reply', () => {
  const answer = makeSdp(9, 'a=mid:0', rtp).replace('v=0\r\n', 'v=0\r\na=group:BUNDLE 0 1\r\n');
  assert.equal(voiceOnlyRemoteSdp(answer), answer.replace('BUNDLE 0 1', 'BUNDLE 0'));
  const twoSections = answer + 'm=application 9 UDP/DTLS/SCTP webrtc-datachannel\r\na=mid:1\r\n';
  assert.equal(voiceOnlyRemoteSdp(twoSections), twoSections);
});

class GatheringPeer extends EventTarget {
  constructor(sdp) {
    super();
    this.localDescription = {sdp};
    this.iceGatheringState = 'gathering';
  }
  async setLocalDescription(description) { this.appliedDescription = description; }
  candidate(sdp) {
    this.localDescription = {sdp};
    this.dispatchEvent(new Event('icecandidate'));
  }
  complete() {
    this.iceGatheringState = 'complete';
    this.dispatchEvent(new Event('icegatheringstatechange'));
  }
}

test('waits for the component 1 relay when Firefox gathers RTCP first', async () => {
  const peer = sandbox.pc = new GatheringPeer(makeSdp(9, rtcp));
  const result = gatherRelayDescription(peer, {type:'offer'}, new AbortController().signal);
  let settled = false;
  result.then(() => { settled = true; });
  await new Promise(setImmediate);
  assert.equal(settled, false);
  peer.candidate(makeSdp(50001, rtcp, rtp));
  assert.equal(await result, makeSdp(50001, rtp));
});

test('a relay in video, in inactive audio, or on the wrong transport cannot satisfy an audio offer', () => {
  assert.equal(audioRelayDescription(makeSdp(9, rtcp, 'm=video 50001 UDP/TLS/RTP/SAVPF 96', rtp)), null);
  assert.equal(audioRelayDescription(makeSdp(0, rtp)), null);
  assert.equal(audioRelayDescription(makeSdp(9, rtp.replace(' UDP ', ' TCP '))), null);
});

test('waits for a public relay, then replaces the discarded default endpoint in the offer', async () => {
  const privateSdp = makeSdp(49026, privateRelay).replace('a=rtcp-mux', 'c=IN IP4 172.17.145.129\r\na=rtcp-mux');
  assert.equal(audioRelayDescription(privateSdp), privateSdp, 'LAN deployments may use private TURN');
  const peer = sandbox.pc = new GatheringPeer(privateSdp);
  const result = gatherRelayDescription(peer, {type:'offer'}, new AbortController().signal, true);
  let settled = false;
  result.then(() => { settled = true; });
  await new Promise(setImmediate);
  assert.equal(settled, false);
  peer.candidate(privateSdp + publicRelay + '\r\n');
  assert.equal(await result, makeSdp(50001, publicRelay).replace('a=rtcp-mux', 'c=IN IP4 139.129.34.198\r\na=rtcp-mux'));
});

test('does not send a broken offer if gathering completes with only an RTCP relay', async () => {
  const peer = sandbox.pc = new GatheringPeer(makeSdp(9, rtcp));
  const result = gatherRelayDescription(peer, {type:'offer'}, new AbortController().signal);
  await new Promise(setImmediate);
  peer.complete();
  await assert.rejects(result, /没有取得可用的中继地址/);
});

test('hangup aborts gathering even if a usable candidate arrives later', async () => {
  const peer = sandbox.pc = new GatheringPeer(makeSdp(9, rtcp));
  const controller = new AbortController();
  const result = gatherRelayDescription(peer, {type:'offer'}, controller.signal);
  await new Promise(setImmediate);
  controller.abort(new Error('call cancelled'));
  peer.candidate(makeSdp(50001, rtp));
  await assert.rejects(result, /call cancelled/);
});

test('retries once when gathering completes without any relay candidate', async () => {
  class CompletePeer extends EventTarget {
    constructor(sdp) {
      super();
      this.localDescription = {sdp};
      this.iceGatheringState = 'complete';
      this.closed = false;
    }
    async setLocalDescription() {}
    close() { this.closed = true; }
  }
  const unavailableSdp = makeSdp(9);
  const recoveredSdp = makeSdp(50001, rtp);
  const first = new CompletePeer(unavailableSdp);
  const second = new CompletePeer(recoveredSdp);
  let attempts = 0;
  sandbox.pc = null;
  sandbox.iceServers = [{urls:'turn:turn.example.test:3478'}];
  sandbox.browserPublicTurn = () => false;
  sandbox.log = () => {};
  sandbox.createPeerConnection = async () => {
    const peer = attempts++ === 0 ? first : second;
    sandbox.pc = peer;
    return peer;
  };
  const result = await sandbox.gatherWithFreshRelay(
    new AbortController().signal,
    peer => Promise.resolve({type:'offer', sdp:peer.localDescription.sdp})
  );
  assert.equal(attempts, 2);
  assert.equal(first.closed, true);
  assert.equal(result.peer, second);
  assert.equal(result.description, recoveredSdp);
});
