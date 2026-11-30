import assert from 'node:assert/strict';
import { spawn } from 'node:child_process';
import { readFile } from 'node:fs/promises';
import { randomBytes } from 'node:crypto';
import { Duplex, PassThrough } from 'node:stream';
import { openClient, openServer, putObject } from './handoff.mjs';
import { commandCodec } from './codec-command.mjs';

function memoryTransport() {
  const a = new PassThrough(), b = new PassThrough();
  return [Duplex.from({ readable: a, writable: b }), Duplex.from({ readable: b, writable: a })];
}

function childTransport(executable, args) {
  const child = spawn(executable, args, { stdio: ['pipe', 'pipe', 'inherit'] });
  const socket = Duplex.from({ readable: child.stdout, writable: child.stdin });
  child.on('error', error => socket.destroy(error));
  child.on('exit', code => {
    if (code) socket.destroy(new Error('transport helper exit ' + code));
  });
  return [socket, child];
}

const payloadPath = process.env.PDC_TEST_PAYLOAD;
const size = Number(process.env.PDC_SMOKE_BYTES ?? 4 * 1024 * 1024);
if (!Number.isSafeInteger(size) || size <= 0 || size > 15 * 1024 * 1024) {
  throw new Error('PDC_SMOKE_BYTES must be between 1 and 15 MiB');
}
const opaque = payloadPath ? await readFile(payloadPath) : randomBytes(size);
let clientSocket, serverSocket, children = [];
const helper = process.env.PDC_TRANSPORT_HELPER;
if (helper) {
  const setup = JSON.parse(process.env.PDC_TRANSPORT_ARGS);
  const [s, peer] = childTransport(helper, setup.server);
  const [c, local] = childTransport(helper, setup.client);
  [clientSocket, serverSocket, children] = [c, s, [peer, local]];
} else {
  [clientSocket, serverSocket] = memoryTransport();
}

const tx = new Map([
  ['opaque', { serialize: bytes => bytes }],
  ['separate-hooks', { serialize: bytes => Buffer.concat([Buffer.from([0x5a]), bytes]) }],
]);
const rx = new Map([
  ['opaque', { deserialize: bytes => bytes }],
  ['separate-hooks', {
    deserialize: bytes => {
      assert.equal(bytes[0], 0x5a);
      return bytes.subarray(1);
    },
  }],
]);
const txCommand = process.env.PDC_TX_CODEC_COMMAND;
const rxCommand = process.env.PDC_RX_CODEC_COMMAND;
if (Boolean(txCommand) !== Boolean(rxCommand)) throw new Error('configure both TX and RX hooks');
if (txCommand) {
  tx.set('external', { serialize: commandCodec(JSON.parse(txCommand)) });
  rx.set('external', { deserialize: commandCodec(JSON.parse(rxCommand)) });
}
const received = new Map();
const storeCommand = process.env.PDC_STORE_COMMAND;
const storeArgv = storeCommand ? JSON.parse(storeCommand) : null;
if (storeArgv && (!Array.isArray(storeArgv) || storeArgv.length === 0)) {
  throw new Error('PDC_STORE_COMMAND must be a JSON argv array');
}
const objectPrefix = process.env.PDC_OBJECT_PREFIX || '';
const server = openServer(serverSocket, rx, async (id, data, { wire }) => {
  if (storeArgv) await commandCodec([...storeArgv, objectPrefix + id])(wire);
  received.set(id, data);
});
const client = openClient(clientSocket);
client.on('error', error => console.error(error.message));
server.on('error', error => console.error(error.message));
const timeout = setTimeout(() => {
  console.error('transport smoke timeout');
  client.destroy();
  server.destroy();
  for (const child of children) child.kill();
  process.exitCode = 1;
}, 15000);
try {
  const digest = await putObject(client, { objectId: 'object-1', codec: 'opaque', value: opaque }, tx);
  assert.deepEqual(received.get('object-1'), opaque);
  await putObject(client, { objectId: 'object-2', codec: 'separate-hooks', value: opaque }, tx);
  assert.deepEqual(received.get('object-2'), opaque);
  await assert.rejects(
    putObject(client, { objectId: 'bad', codec: 'tx-only', value: opaque }, new Map([['tx-only', tx.get('opaque')]])),
    /gRPC status 12/,
  );
  if (txCommand) {
    await putObject(client, { objectId: 'object-native', codec: 'external', value: opaque }, tx);
    assert.deepEqual(received.get('object-native'), opaque);
  }
  assert.equal(received.size, txCommand ? 3 : 2);
  console.log(JSON.stringify({
    transport: helper ? 'external-helper' : 'in-memory-control',
    payload_bytes: opaque.length, sha256: digest, successful_calls: received.size, rejected_unknown_codec: 1,
  }));
} finally {
  clearTimeout(timeout);
  client.destroy();
  server.destroy();
  for (const child of children) child.kill();
}
