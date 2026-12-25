import assert from 'node:assert/strict';
import net from 'node:net';
import {test} from 'node:test';
import {MqttDeviceRelay} from '../tools/voice-stability/mqtt-device-relay.mjs';

function fakeBroker(onConnection) {
  const server = net.createServer(socket => {
    socket.on('error', () => {});
    onConnection(socket);
  });
  return server;
}

function mqttBroker(socket) {
  socket.on('data', chunk => {
    const type = chunk[0] >> 4;
    if (type === 1) socket.write(Buffer.from([0x20, 0x02, 0x00, 0x00]));
    else if (type === 8) socket.write(Buffer.from([0x90, 0x03, 0x00, 0x01, 0x00]));
    else if (type === 3) {
      let offset = 1, multiplier = 1, digit;
      do {
        digit = chunk[offset++];
        multiplier *= 128;
      } while (digit & 0x80);
      const topic = chunk.readUInt16BE(offset);
      offset += 2 + topic;
      socket.write(Buffer.from([0x40, 0x02, chunk[offset], chunk[offset + 1]]));
    }
  });
}

async function listen(server) {
  await new Promise(resolve => server.listen(0, '127.0.0.1', resolve));
  return server.address().port;
}

test('a broker that drops the first handshake is retried instead of aborting the batch', async () => {
  let connections = 0;
  const server = fakeBroker(socket => {
    connections += 1;
    if (connections === 1) socket.destroy();
    else mqttBroker(socket);
  });
  const port = await listen(server);
  const relay = new MqttDeviceRelay('127.0.0.1', 'device', {port, timeoutMs: 2000, retryDelayMs: 50});
  try {
    await relay.connect();
    await relay.publish('{"type":"offer"}');
    assert.equal(connections, 2);
  } finally {
    relay.close();
    server.close();
  }
});

test('a broker that never answers still fails after the configured attempts', async () => {
  let connections = 0;
  const server = fakeBroker(socket => {
    connections += 1;
    socket.on('data', () => {});
  });
  const port = await listen(server);
  const relay = new MqttDeviceRelay('127.0.0.1', 'device',
    {port, timeoutMs: 150, retryDelayMs: 20, connectAttempts: 2});
  try {
    await assert.rejects(relay.connect(), /MQTT fallback connection timeout/);
    assert.equal(connections, 2);
  } finally {
    relay.close();
    server.close();
  }
});

test('a reconnected relay publishes again after a dropped session', async () => {
  let connections = 0;
  let live;
  const server = fakeBroker(socket => {
    connections += 1;
    live = socket;
    mqttBroker(socket);
  });
  const port = await listen(server);
  const relay = new MqttDeviceRelay('127.0.0.1', 'device', {port, timeoutMs: 2000, retryDelayMs: 20});
  try {
    await relay.connect();
    live.destroy();
    await new Promise(resolve => setTimeout(resolve, 50));
    await relay.connect();
    await relay.publish('{"type":"answer"}');
    assert.equal(connections, 2);
  } finally {
    relay.close();
    server.close();
  }
});
