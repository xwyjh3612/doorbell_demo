// Fault injection uses isolated Edge contexts with local HTML, no ESP32 or signaling server.
import assert from 'node:assert/strict';
import { createRequire } from 'node:module';
import { test } from 'node:test';
import { recoverPage } from '../tools/voice-stability/browser-health.mjs';

const { chromium } = createRequire(import.meta.url)('../build/radar-browser-tools/node_modules/playwright');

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
