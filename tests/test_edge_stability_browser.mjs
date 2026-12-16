// Fault injection uses isolated Edge contexts with local HTML, no ESP32 or signaling server.
import assert from 'node:assert/strict';
import { createRequire } from 'node:module';
import { readFile } from 'node:fs/promises';
import { test } from 'node:test';
import { recoverPage } from '../tools/voice-stability/browser-health.mjs';
import { waitForBrowserOffer } from '../tools/voice-stability/browser-dial.mjs';
import { isTransientRelayLookupFailure } from '../tools/voice-stability/edge-failure.mjs';

const { chromium } = createRequire(import.meta.url)('../build/radar-browser-tools/node_modules/playwright');
const pageSource = process.env.VOICE_WEB_TEST_HTML || new URL('../audio_server/src/main/resources/static/index2.html', import.meta.url);

test('Edge reports a DNS relay lookup failure before emitting an offer', {timeout: 25000}, async () => {
  const browser = await chromium.launch({channel:'msedge',headless:true,
    args:['--use-fake-ui-for-media-stream','--use-fake-device-for-media-stream']});
  try {
    const page = await browser.newPage();
    const source = await readFile(pageSource, 'utf8');
    await page.route('https://voice.2811.top/index2.html*', r => r.fulfill({body:source,contentType:'text/html; charset=utf-8'}));
    await page.addInitScript(() => {
      window.__testIceErrors = [];
      window.RTCPeerConnection = new Proxy(window.RTCPeerConnection, {
        construct(target, args, newTarget) {
          const peer = Reflect.construct(target, args, newTarget);
          peer.addEventListener('icecandidateerror', event => window.__testIceErrors.push({
            code: event.errorCode,
            text: event.errorText,
          }));
          return peer;
        },
      });
    });
    const sent = [];
    await page.routeWebSocket(/\/signaling(?:\?|$)/, socket => socket.onMessage(frame => sent.push(JSON.parse(frame).type)));
    await page.goto('https://voice.2811.top/index2.html?device=local-test');
    await page.evaluate(() => {
      registered = true;
      iceServers = [{urls:'turn:turn.invalid:3478?transport=udp',username:'test',credential:'test'}];
      updateCallStatus('idle','准备就绪');
      void startCall();
    });
    const status = () => page.locator('#callStatus').textContent();
    await assert.rejects(waitForBrowserOffer(status, () => sent.includes('offer'), async (check, message, ms) => {
      const end = Date.now() + ms;
      while (Date.now() < end) {
        if (await check()) return;
        await new Promise(resolve => setTimeout(resolve, 100));
      }
      throw Error(message);
    }, 'Edge-A'), /呼叫失败：没有取得可用的中继地址/);
    assert(!sent.includes('offer'));
    const iceErrors = await page.evaluate(() => window.__testIceErrors);
    assert(iceErrors.some(event => event.code === 701 && /^(?:STUN|TURN) host lookup received error\.?$/.test(event.text)));
    assert.equal(isTransientRelayLookupFailure({
      pass: false,
      reason: '呼叫失败：没有取得可用的中继地址',
      iceErrors: [{endpoint: 'Edge-A', events: iceErrors}],
    }), true);
  } finally {
    await browser.close();
  }
});

test('Edge requests one fresh allocation before calling when public TURN gives it a private relay', {timeout: 15000}, async () => {
  const browser = await chromium.launch({channel:'msedge',headless:true});
  try {
    const page = await browser.newPage();
    const source = await readFile(pageSource, 'utf8');
    const url = 'https://voice.2811.top/index2.html?device=local-test';
    await page.route('**/*', r => r.request().url() === url
      ? r.fulfill({body:source,contentType:'text/html; charset=utf-8'}) : r.abort());
    await page.routeWebSocket(() => true, () => {});
    await page.goto(url);
    const [recovered, unavailable] = await page.evaluate(async () => {
      initLocalStream = async () => {};
      iceServers = [{urls:'turn:turn.vcall.75prc.cn:3478'}];
      async function dialWith(addresses) {
        let attempts = 0;
        let closed = 0;
        const sent = [];
        sendSignaling = message => sent.push(message);
        createPeerConnection = async () => {
          const address = addresses[attempts++];
          if (!address) throw new Error('Unexpected extra allocation');
          const sdp = `v=0\r\nm=audio 49026 UDP/TLS/RTP/SAVPF 111\r\nc=IN IP4 ${address}\r\na=candidate:0 1 udp 58269695 ${address} 49026 typ relay\r\n`;
          pc = Object.assign(new EventTarget(), {
            createOffer: async () => ({type:'offer',sdp}),
            async setLocalDescription(description) { this.localDescription = description; },
            iceGatheringState:'complete', close:() => { closed++; },
          });
          return pc;
        };
        await startCall();
        const result = {attempts, closed, sent, status:document.querySelector('#callStatus').textContent};
        closeCall();
        return result;
      }
      return [await dialWith(['172.17.145.129','139.129.34.198']), await dialWith(['172.17.145.129','172.17.145.129'])];
    });
    assert.equal(recovered.attempts, 2);
    assert.equal(recovered.closed, 1);
    assert.deepEqual(recovered.sent.map(m => m.type), ['offer']);
    assert.match(recovered.sent[0].sdp, /^c=IN IP4 139\.129\.34\.198\r?$/m);
    assert.equal(unavailable.attempts, 2);
    assert.equal(unavailable.closed, 2);
    assert.deepEqual(unavailable.sent, []);
    assert.match(unavailable.status, /中继只返回了非公网地址/);
  } finally {
    await browser.close();
  }
});

test('an Edge answer retries the observed private relay without consuming the incoming call', {timeout: 15000}, async () => {
  const browser = await chromium.launch({channel:'msedge',headless:true});
  try {
    const page = await browser.newPage();
    const source = await readFile(pageSource, 'utf8');
    const url = 'https://voice.2811.top/index2.html?device=local-test';
    await page.route('**/*', r => r.request().url() === url
      ? r.fulfill({body:source,contentType:'text/html; charset=utf-8'}) : r.abort());
    await page.routeWebSocket(() => true, () => {});
    await page.goto(url);
    const [recovered, unavailable] = await page.evaluate(async () => {
      initLocalStream = async () => {};
      iceServers = [{urls:'turn:turn.vcall.75prc.cn:3478'}];
      const candidate = 'candidate:0 1 udp 58269695 139.129.34.198 64598 typ relay';
      const offer = {from:'esp-fixture', sdp:`v=0\r\nm=audio 64598 UDP/TLS/RTP/SAVPF 111\r\na=${candidate}\r\n`};
      async function answerWith(addresses) {
        const sent = [], peers = [];
        let selected = null;
        activePeer = offer.from;
        activeCallId = 'incoming-race';
        callOperation = new AbortController();
        updateCallStatus('calling', '正在接听...');
        sendSignaling = message => sent.push({...message, callId:activeCallId});
        waitForCallConnection = peer => { selected = peers.indexOf(peer); };
        createPeerConnection = async () => {
          const i = peers.length;
          const address = addresses[i];
          if (!address) throw new Error('Unexpected extra allocation');
          const sdp = `v=0\r\nm=audio 60481 UDP/TLS/RTP/SAVPF 111\r\nc=IN IP4 ${address}\r\na=candidate:0 1 udp 58269695 ${address} 60481 typ relay\r\n`;
          pc = Object.assign(new EventTarget(), {
            closed:false, candidates:[], iceGatheringState:'complete',
            async setRemoteDescription(description) { this.remoteDescription = description; },
            async addIceCandidate(value) { this.candidates.push(value.candidate); },
            createAnswer: async () => ({type:'answer',sdp}),
            async setLocalDescription(description) {
              this.localDescription = description;
              if (i === 0) await handleCandidate({from:offer.from, callId:activeCallId, candidate});
            },
            close() { this.closed = true; },
          });
          peers.push(pc);
          return pc;
        };
        await processOfferAutomatically(offer, callOperation.signal);
        const result = {selected, sent, status:document.querySelector('#callStatus').textContent,
          peers:peers.map(p => ({closed:p.closed, candidates:p.candidates, remote:p.remoteDescription?.sdp}))};
        closeCall();
        return result;
      }
      return [await answerWith(['172.17.145.129','139.129.34.198']), await answerWith(['172.17.145.129','172.17.145.129'])];
    });
    assert.equal(recovered.peers.length, 2);
    assert.equal(recovered.peers[0].closed, true);
    assert.deepEqual(recovered.peers[0].candidates, []);
    assert.equal(recovered.peers[1].candidates.length, 1);
    assert.equal(recovered.peers[0].remote, recovered.peers[1].remote);
    assert.equal(recovered.selected, 1);
    assert.deepEqual(recovered.sent.map(m => [m.type, m.target, m.callId]), [['answer', 'esp-fixture', 'incoming-race']]);
    assert.match(recovered.sent[0].sdp, /^c=IN IP4 139\.129\.34\.198\r?$/m);
    assert.doesNotMatch(recovered.sent[0].sdp, /172\.17\.145\.129/);
    assert.equal(unavailable.peers.length, 2);
    assert.equal(unavailable.selected, null);
    assert.deepEqual(unavailable.sent.map(m => m.type), ['reject']);
    assert.match(unavailable.status, /中继只返回了非公网地址/);
  } finally {
    await browser.close();
  }
});

test('a wedged renderer fails the original click but cannot contaminate the next case', {timeout: 25000}, async () => {
  const browser = await chromium.launch({ channel: 'msedge', headless: true });
  try {
    async function open(client) {
      client.context = await browser.newContext();
      client.page = await client.context.newPage();
      await client.page.setContent('<button id="btnCall" onclick="window.called=true">Call</button>');
    }
    const a = {name: 'Edge-A'}, b = {name: 'Edge-B'}, c = {name: 'Edge-C'};
    await Promise.all([a,b,c].map(open));
    const [originalA,originalB,originalC] = [a.page,b.page,c.page];
    const cdp = await b.context.newCDPSession(b.page);
    await cdp.send('Debugger.enable');
    const paused = new Promise(resolve => cdp.once('Debugger.paused', resolve));
    const blocked = cdp.send('Runtime.evaluate', {expression: 'debugger; void 0'}).catch(() => {});
    await paused;
    await assert.rejects(b.page.locator('#btnCall').click({timeout: 2200}), /Timeout 2200ms exceeded/);

    const record = [];
    for (const endpoint of [a,b,c]) await recoverPage(endpoint, open, event => record.push(event), 800);
    assert.equal(record.length, 1);
    assert.equal(record[0].endpoint, 'Edge-B');
    assert.equal(record[0].recovered, true);
    assert.equal(a.page, originalA);
    assert.equal(c.page, originalC);
    assert.notEqual(b.page, originalB);
    assert.equal(originalB.isClosed(), true);
    await blocked;
    await Promise.all([a,b,c].map(endpoint => endpoint.page.locator('#btnCall').click({timeout: 2200})));
    assert.deepEqual(await Promise.all([a,b,c].map(endpoint => endpoint.page.evaluate(() => window.called))), [true,true,true]);
  } finally {
    await browser.close();
  }
});
