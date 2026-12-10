import assert from 'node:assert/strict';
import { createServer } from 'node:http';
import { test } from 'node:test';
import { createCallConsole, SerialConsoleUnavailable } from './android/call-console.mjs';

const cursor = '2026-12-10T20:31:29.848002 webrtc: Send A:1 [99:4752] Recv A:1 [50:5814]';
const newer = '2026-12-10T20:31:33.851078 webrtc: Send A:2 [100:4800] Recv A:2 [50:5850]';
const checkStop = () => {};

async function bridge(t, respond) {
  const methods = [];
  const server = createServer((req, res) => {
    methods.push(req.method);
    respond(res, methods.length);
  });
  await new Promise(resolve => server.listen(0, '127.0.0.1', resolve));
  t.after(async () => {
    server.closeAllConnections();
    await new Promise(resolve => server.close(resolve));
  });
  const callConsole = createCallConsole(`http://127.0.0.1:${server.address().port}/`, { timeoutMs: 500 });
  return { callConsole, methods };
}

test('a stalled read can recover the buffered samples on an active call', async t => {
  const { callConsole, methods } = await bridge(t, (res, attempt) => {
    if (attempt === 2) res.end(JSON.stringify({ connected: true, lines: [cursor, newer] }));
  });

  const result = await callConsole.readDuringCall(cursor, checkStop);
  assert.deepEqual(result.lines, [cursor, newer]);
  assert.ok(result.retry);
  assert.deepEqual(methods, ['GET', 'GET']);
});

test('an unavailable bridge stops the sample as a test environment error', async t => {
  const { callConsole, methods } = await bridge(t, () => {});

  await assert.rejects(callConsole.readDuringCall(cursor, checkStop), {
    name: 'SerialConsoleUnavailable', message: '本机串口桥读取请求超时',
  });
  assert.deepEqual(methods, ['GET', 'GET']);
});

test('a restarted bridge or a stale tail cannot supply continuous call evidence', async t => {
  for (const lines of [[newer], [cursor]]) {
    await t.test(lines[0] === newer ? 'cursor missing' : 'no new samples', async subtest => {
      const { callConsole } = await bridge(subtest, (res, attempt) => {
        if (attempt === 2) res.end(JSON.stringify({ connected: true, lines }));
      });

      await assert.rejects(callConsole.readDuringCall(cursor, checkStop), /无法接上通话日志/);
    });
  }
});

test('a reported serial disconnect is classified without reading a stale tail again', async t => {
  const { callConsole, methods } = await bridge(t, res => res.end(JSON.stringify({ connected: false, lines: [cursor] })));

  await assert.rejects(callConsole.readDuringCall(cursor, checkStop), SerialConsoleUnavailable);
  assert.deepEqual(methods, ['GET']);
});

test('a lost command response never replays the command', async t => {
  const { callConsole, methods } = await bridge(t, () => {});

  await assert.rejects(callConsole.command('cmd answer'), /命令请求超时/);
  assert.deepEqual(methods, ['POST']);
});
