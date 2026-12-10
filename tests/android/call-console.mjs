export class SerialConsoleUnavailable extends Error {
  constructor(message, options = {}) {
    super(`本机串口桥${message}`, options);
    this.name = 'SerialConsoleUnavailable';
    this.retryable = options.retryable ?? false;
  }
}

export function createCallConsole(url, { timeoutMs = 3000 } = {}) {
  const send = options => fetch(url, { ...options, signal: AbortSignal.timeout(timeoutMs) });
  const requestError = (action, cause) => new SerialConsoleUnavailable(
    cause.name === 'TimeoutError' ? `${action}请求超时` : `${action}请求失败：${cause.message}`,
    { cause, retryable: cause.name === 'TimeoutError' || cause instanceof TypeError });

  async function read() {
    const response = await send().catch(error => { throw requestError('读取', error); });
    if (!response.ok) throw new SerialConsoleUnavailable(`读取返回 HTTP ${response.status}`);
    const state = await response.json().catch(error => { throw requestError('读取', error); });
    if (state?.connected === false) throw new SerialConsoleUnavailable('未连接设备');
    if (!Array.isArray(state?.lines)) throw new SerialConsoleUnavailable('返回的日志格式无效');
    return state.lines;
  }

  async function readDuringCall(cursor, checkStop) {
    const startedAt = Date.now();
    try {
      return { lines: await read() };
    } catch (error) {
      if (!(error instanceof SerialConsoleUnavailable) || !error.retryable) throw error;
    }
    checkStop();
    const lines = await read();
    const previous = lines.lastIndexOf(cursor);
    // A successful HTTP response can still come from a restarted bridge or a
    // rotated tail. Require both the last processed record and fresh evidence.
    if (previous < 0 || previous === lines.length - 1) {
      throw new SerialConsoleUnavailable('恢复响应后无法接上通话日志');
    }
    return { lines, retry: { at: new Date(startedAt).toISOString(), elapsedMs: Date.now() - startedAt } };
  }

  async function command(command) {
    // A timed out POST may already have queued the action. It must not be replayed.
    const response = await send({
      method: 'POST', headers: { 'Content-Type': 'application/json' }, body: JSON.stringify({ command }),
    }).catch(error => { throw requestError('命令', error); });
    if (response.status === 503) throw new SerialConsoleUnavailable('未连接设备');
    if (!response.ok) throw Error('Device command rejected: ' + command);
  }

  return { read, readDuringCall, command };
}
