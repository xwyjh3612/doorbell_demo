export class TestAvdUnavailable extends Error {
  constructor(detail, cause) {
    super(`专用 ADB 无法确认 App 测试模拟器：${detail}`, { cause });
    this.name = 'TestAvdUnavailable';
  }
}

const offline = /\bdevice(?: '[^']+')? offline\b/i;
const missing = /\bdevice(?: '[^']+')? not found\b|\bno devices\/emulators found\b/i;
const detail = error => String(error?.stderr || error?.message || error).trim().split(/\r?\n/).at(-1);
const disconnected = text => offline.test(text) || missing.test(text);

export async function preparePrivateAvd(runAdb, { serverPort, transportPort }, expectedName) {
  const server = ['-P', String(serverPort)];
  const endpoint = `127.0.0.1:${transportPort}`;
  const readName = async () => (await runAdb(...server, '-s', endpoint, 'shell', 'getprop',
    'ro.boot.qemu.avd_name')).split(/\r?\n/)[0].trim();
  let name, reattached = false;
  try {
    name = await readName();
  } catch (error) {
    const reason = detail(error);
    if (!disconnected(reason)) throw new TestAvdUnavailable(reason, error);
    try {
      // Reset only this endpoint's stale transport, without restarting any daemon.
      if (offline.test(reason)) await runAdb(...server, 'disconnect', endpoint);
      await runAdb(...server, 'connect', endpoint);
      for (let attempt = 0; ; attempt++) {
        try {
          name = await readName();
          break;
        } catch (retryError) {
          if (attempt >= 2 || !disconnected(detail(retryError))) throw retryError;
          await new Promise(resolve => setTimeout(resolve, 250));
        }
      }
      reattached = true;
    } catch (retryError) {
      throw new TestAvdUnavailable(detail(retryError), retryError);
    }
  }
  if (name !== expectedName) throw new TestAvdUnavailable(`预期 ${expectedName}，实际为 ${name || '未报告名称'}`);
  return reattached;
}
