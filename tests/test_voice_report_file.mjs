import assert from 'node:assert/strict';
import {mkdtemp, readFile, rm, writeFile} from 'node:fs/promises';
import {tmpdir} from 'node:os';
import {join} from 'node:path';
import {test} from 'node:test';
import {writeReport} from '../tools/voice-stability/report-file.mjs';

test('writes a complete report without replacing the destination file', async () => {
  const directory = await mkdtemp(join(tmpdir(), 'voice-report-'));
  const path = join(directory, 'report.json');
  try {
    await writeFile(path, 'old snapshot', 'utf8');
    await writeReport(path, {phase: 'complete', rounds: [{pass: true}]});
    assert.deepEqual(JSON.parse(await readFile(path, 'utf8')), {
      phase: 'complete',
      rounds: [{pass: true}],
    });
  } finally {
    await rm(directory, {recursive: true, force: true});
  }
});

test('retries a transient Windows sharing violation', async () => {
  const directory = await mkdtemp(join(tmpdir(), 'voice-report-'));
  const path = join(directory, 'report.json');
  let attempts = 0;
  const waits = [];
  try {
    await writeReport(path, {phase: 'running'}, {
      writeFile: async (target, content, encoding) => {
        if (++attempts < 3) {
          const error = new Error('operation not permitted');
          error.code = 'EPERM';
          throw error;
        }
        await writeFile(target, content, encoding);
      },
      wait: async milliseconds => waits.push(milliseconds),
    });
    assert.equal(attempts, 3);
    assert.deepEqual(waits, [100, 100]);
    assert.equal(JSON.parse(await readFile(path, 'utf8')).phase, 'running');
  } finally {
    await rm(directory, {recursive: true, force: true});
  }
});

test('does not hide report serialization failures', async () => {
  const circular = {};
  circular.self = circular;
  await assert.rejects(writeReport('unused.json', circular), /circular/i);
});
