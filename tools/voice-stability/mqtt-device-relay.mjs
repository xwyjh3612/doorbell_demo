import net from 'node:net';

const encoder = new TextEncoder();

function field(value) {
  const bytes = encoder.encode(value);
  const length = Buffer.alloc(2);
  length.writeUInt16BE(bytes.length);
  return Buffer.concat([length, Buffer.from(bytes)]);
}

function packet(header, body) {
  let remaining = body.length;
  const length = [];
  do {
    let digit = remaining % 128;
    remaining = Math.floor(remaining / 128);
    if (remaining) digit |= 0x80;
    length.push(digit);
  } while (remaining);
  return Buffer.concat([Buffer.from([header, ...length]), body]);
}

export class MqttDeviceRelay {
  constructor(host, device, {timeoutMs = 5000} = {}) {
    this.host = host;
    this.device = device;
    this.timeoutMs = timeoutMs;
    this.socket = null;
    this.buffer = Buffer.alloc(0);
    this.ready = null;
    this.resolveReady = null;
    this.rejectReady = null;
    this.pendingAcks = new Map();
    this.waiters = new Set();
    this.messageHandlers = new Set();
    this.nextPacketId = 2;
    this.connectTimer = null;
    this.ping = null;
  }

  get downTopic() {
    return `/voice/project/${this.device}/down`;
  }

  get upTopic() {
    return `/voice/project/${this.device}/up`;
  }

  async connect() {
    if (this.ready) return this.ready;
    this.ready = new Promise((resolve, reject) => {
      this.resolveReady = resolve;
      this.rejectReady = reject;
    });
    const socket = net.createConnection({host:this.host, port:1883});
    this.socket = socket;
    socket.setNoDelay(true);
    this.connectTimer = setTimeout(
      () => this.disconnect(Error('MQTT fallback connection timeout')),
      this.timeoutMs
    );
    socket.once('connect', () => {
      const clientId = `voice-http-fallback-${this.device}-${process.pid}-${Date.now()}`;
      this.write(
        0x10,
        Buffer.concat([
          field('MQTT'),
          Buffer.from([4, 2, 0, 60]),
          field(clientId)
        ])
      );
    });
    socket.on('data', chunk => this.read(chunk));
    socket.on('error', error => {
      if (this.socket === socket) this.disconnect(error);
    });
    socket.on('close', () => {
      if (this.socket === socket) this.disconnect(Error('MQTT fallback connection closed'));
    });
    await this.ready;
    clearTimeout(this.connectTimer);
    this.connectTimer = null;
    this.ping = setInterval(() => {
      if (this.socket?.writable) this.write(0xc0, Buffer.alloc(0));
    }, 20000);
    this.ping.unref();
    return this.ready;
  }

  write(kind, body) {
    if (!this.socket?.writable) throw Error('MQTT fallback is not connected');
    this.socket.write(packet(kind, body));
  }

  read(chunk) {
    this.buffer = Buffer.concat([this.buffer, chunk]);
    while (this.buffer.length >= 2) {
      let remaining = 0;
      let multiplier = 1;
      let offset = 1;
      let digit;
      do {
        if (offset >= this.buffer.length) return;
        digit = this.buffer[offset++];
        remaining += (digit & 0x7f) * multiplier;
        multiplier *= 128;
      } while (digit & 0x80);
      if (this.buffer.length < offset + remaining) return;
      const header = this.buffer[0];
      const body = this.buffer.subarray(offset, offset + remaining);
      this.buffer = this.buffer.subarray(offset + remaining);
      this.handlePacket(header, body);
    }
  }

  handlePacket(header, body) {
    const type = header >> 4;
    if (type === 2) {
      if (body[1]) {
        this.disconnect(Error(`MQTT fallback rejected with code ${body[1]}`));
        return;
      }
      this.write(
        0x82,
        Buffer.concat([
          Buffer.from([0, 1]),
          field(this.upTopic),
          Buffer.from([1])
        ])
      );
      return;
    }
    if (type === 9) {
      const granted = body.at(-1);
      if (granted === 0x80) {
        this.disconnect(Error('MQTT fallback subscription rejected'));
        return;
      }
      this.resolveReady?.();
      this.resolveReady = null;
      this.rejectReady = null;
      return;
    }
    if (type === 4) {
      const id = body.readUInt16BE(0);
      this.pendingAcks.get(id)?.resolve();
      this.pendingAcks.delete(id);
      return;
    }
    if (type === 3) {
      const topicLength = body.readUInt16BE(0);
      let offset = 2 + topicLength;
      const qos = (header >> 1) & 3;
      if (qos) {
        const id = body.subarray(offset, offset + 2);
        offset += 2;
        this.write(0x40, id);
      }
      let message;
      try {
        message = JSON.parse(body.subarray(offset).toString('utf8'));
      } catch {
        return;
      }
      for (const handler of this.messageHandlers) {
        try {
          handler(message);
        } catch {}
      }
      for (const waiter of [...this.waiters]) {
        if (!waiter.match(message)) continue;
        clearTimeout(waiter.timer);
        this.waiters.delete(waiter);
        waiter.resolve(message);
      }
    }
  }

  waitFor(match, timeoutMs = this.timeoutMs) {
    let waiter;
    const promise = new Promise((resolve, reject) => {
      waiter = {
        match,
        resolve,
        reject,
        timer: setTimeout(() => {
          this.waiters.delete(waiter);
          reject(Error('MQTT fallback response timeout'));
        }, timeoutMs)
      };
      this.waiters.add(waiter);
    });
    return {
      promise,
      cancel() {
        clearTimeout(waiter.timer);
        this.waiters.delete(waiter);
      }
    };
  }

  onMessage(handler) {
    this.messageHandlers.add(handler);
    return () => this.messageHandlers.delete(handler);
  }

  async publish(frame) {
    await this.connect();
    const payload = Buffer.from(frame, 'utf8');
    const id = this.nextPacketId++;
    if (this.nextPacketId > 0xffff) this.nextPacketId = 2;
    const acknowledged = new Promise((resolve, reject) => {
      const timer = setTimeout(() => {
        this.pendingAcks.delete(id);
        reject(Error('MQTT fallback publish timeout'));
      }, this.timeoutMs);
      this.pendingAcks.set(id, {
        resolve() {
          clearTimeout(timer);
          resolve();
        },
        reject(error) {
          clearTimeout(timer);
          reject(error);
        }
      });
    });
    const packetId = Buffer.alloc(2);
    packetId.writeUInt16BE(id);
    try {
      this.write(
        0x32,
        Buffer.concat([field(this.downTopic), packetId, payload])
      );
    } catch (error) {
      this.pendingAcks.get(id)?.reject(error);
      this.pendingAcks.delete(id);
    }
    await acknowledged;
  }

  async speakerState() {
    const request = `fallback_${Date.now()}_${Math.random().toString(16).slice(2)}`;
    const account = `codex_relay_${process.pid}`;
    const pending = this.waitFor(
      message => message?.type === 'speaker_state' && message.data?.request === request,
      9000
    );
    const response = pending.promise.catch(error => {
      pending.cancel();
      throw error;
    });
    try {
      await this.publish(JSON.stringify({
        type: 'speaker_control',
        from: account,
        target: this.device,
        data: {request}
      }));
    } catch (error) {
      pending.cancel();
      throw error;
    }
    try {
      return await response;
    } catch (error) {
      pending.cancel();
      throw error;
    }
  }

  disconnect(error) {
    clearTimeout(this.connectTimer);
    this.connectTimer = null;
    clearInterval(this.ping);
    this.ping = null;
    const socket = this.socket;
    this.socket = null;
    socket?.destroy();
    this.buffer = Buffer.alloc(0);
    this.ready = null;
    this.rejectReady?.(error);
    this.resolveReady = null;
    this.rejectReady = null;
    for (const waiter of this.waiters) {
      clearTimeout(waiter.timer);
      waiter.reject(error);
    }
    this.waiters.clear();
    for (const [id, pending] of this.pendingAcks) {
      this.pendingAcks.delete(id);
      pending.reject(error);
    }
  }

  close() {
    if (!this.socket) return;
    if (this.socket.writable) {
      try {
        this.write(0xe0, Buffer.alloc(0));
      } catch {}
    }
    this.disconnect(Error('MQTT fallback closed'));
  }
}
