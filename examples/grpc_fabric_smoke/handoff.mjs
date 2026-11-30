import { createHash } from 'node:crypto';
import { connect, performServerHandshake } from 'node:http2';

export const MAX_DATA = 16 * 1024 * 1024;
const MAX_WIRE = MAX_DATA + 512;
const METHOD = '/pdc.experimental.v1.Handoff/Put';
const mime = 'application/grpc+proto';
const utf8 = new TextDecoder('utf-8', { fatal: true });

function varint(value) {
  const a = [];
  do {
    const digit = value % 128;
    value = Math.floor(value / 128);
    a.push(digit | (value ? 128 : 0));
  } while (value);
  return Buffer.from(a);
}

function lengthField(id, bytes) {
  return [Buffer.from([(id << 3) | 2]), varint(bytes.length), bytes];
}

function readVarint(bytes, at) {
  let value = 0;
  for (let i = 0; i < 5 && at + i < bytes.length; i++) {
    const x = bytes[at + i];
    value += (x & 127) * 128 ** i;
    if (x < 128 && (i !== 4 || x < 16)) return [value, at + i + 1];
  }
  throw new Error('invalid protobuf varint');
}

function readFields(bytes, allowed) {
  const fields = new Map();
  let at = 0;
  while (at < bytes.length) {
    const [tag, next] = readVarint(bytes, at);
    const [length, start] = readVarint(bytes, next);
    if ((tag & 7) !== 2 || start + length > bytes.length) {
      throw new Error('unsupported or truncated protobuf field');
    }
    const id = tag >>> 3;
    if (allowed.has(id)) {
      if (fields.has(id)) throw new Error('duplicate protobuf field');
      fields.set(id, bytes.subarray(start, start + length));
    }
    at = start + length;
  }
  return fields;
}

function checkMetadata(codec, objectId) {
  if (!/^[a-z0-9_.-]{1,32}$/.test(codec) ||
      !/^[A-Za-z0-9_.-]{1,96}$/.test(objectId)) {
    throw new Error('invalid metadata');
  }
}

function encodeObject(codec, objectId, data) {
  checkMetadata(codec, objectId);
  if (!Buffer.isBuffer(data) || data.length > MAX_DATA) throw new Error('data exceeds limit');
  return Buffer.concat([
    ...lengthField(1, Buffer.from(codec)),
    ...lengthField(2, Buffer.from(objectId)),
    ...lengthField(3, data),
  ]);
}

function decodeObject(bytes) {
  const fields = readFields(bytes, new Set([1, 2, 3]));
  if (fields.size !== 3) throw new Error('missing object field');
  if (fields.get(1).length > 32 || fields.get(2).length > 96) throw new Error('metadata exceeds limit');
  const codec = utf8.decode(fields.get(1));
  const objectId = utf8.decode(fields.get(2));
  checkMetadata(codec, objectId);
  const data = fields.get(3);
  if (data.length > MAX_DATA) throw new Error('data exceeds limit');
  return { codec, objectId, data };
}

function grpcFrame(message) {
  const header = Buffer.alloc(5);
  header.writeUInt32BE(message.length, 1);
  return Buffer.concat([header, message]);
}

async function readGrpcFrame(stream, limit) {
  const chunks = [];
  let received = 0;
  for await (const chunk of stream) {
    received += chunk.length;
    if (received > limit + 5) throw new Error('gRPC message exceeds limit');
    chunks.push(chunk);
  }
  const frame = Buffer.concat(chunks, received);
  if (received < 5 || frame[0] !== 0 || frame.readUInt32BE(1) !== received - 5) {
    throw new Error('expected exactly one uncompressed message');
  }
  return frame.subarray(5);
}

export function openServer(socket, rxCodecs, put) {
  const session = performServerHandshake(socket);
  session.on('stream', (stream, headers) => {
    stream.on('error', () => {});
    void handle(stream, headers, rxCodecs, put);
  });
  return session;
}

async function handle(stream, headers, rxCodecs, put) {
  let status = '0';
  let frame;
  try {
    if (headers[':method'] !== 'POST' || headers[':path'] !== METHOD) {
      status = '12';
      throw new Error('unknown method');
    }
    if (!['application/grpc', mime].includes(headers['content-type'])) {
      throw new Error('unsupported content-type');
    }
    const { codec, objectId, data } = decodeObject(await readGrpcFrame(stream, MAX_WIRE));
    const plugin = rxCodecs.get(codec);
    if (!plugin) {
      status = '12';
      throw new Error('unknown RX codec');
    }
    const decoded = await plugin.deserialize(data);
    try {
      await put(objectId, decoded, { codec, wire: data });
    } catch (error) {
      status = '13';
      throw error;
    }
    frame = grpcFrame(Buffer.concat(lengthField(1, createHash('sha256').update(data).digest())));
  } catch {
    if (status === '0') status = '3';
    // Drain a rejected stream without retaining its bytes.
    stream.resume();
  }
  if (stream.destroyed || stream.closed) return;
  stream.respond({ ':status': 200, 'content-type': mime }, { waitForTrailers: true });
  stream.once('wantTrailers', () => stream.sendTrailers({ 'grpc-status': status }));
  stream.end(frame);
}

export function openClient(socket) {
  return connect('http://pdc-fabric', { createConnection: () => socket });
}

export async function putObject(session, { objectId, codec, value }, txCodecs) {
  const plugin = txCodecs.get(codec);
  if (!plugin) throw new Error('unknown TX codec');
  const data = await plugin.serialize(value);
  const frame = grpcFrame(encodeObject(codec, objectId, data));
  const stream = session.request({
    ':method': 'POST', ':path': METHOD, 'content-type': mime, te: 'trailers',
  });
  let trailers, headers;
  stream.once('trailers', value => { trailers = value; });
  stream.once('response', value => { headers = value; });
  stream.end(frame);
  const response = await readGrpcFrameOrError(stream, () => ({ headers, trailers }));
  const fields = readFields(response, new Set([1]));
  const digest = createHash('sha256').update(data).digest();
  if (!fields.get(1)?.equals(digest)) throw new Error('RPC receipt mismatch');
  return digest.toString('hex');
}

async function readGrpcFrameOrError(stream, status) {
  let body;
  try {
    body = await readGrpcFrame(stream, 64);
  } catch (error) {
    const { headers, trailers } = status();
    const grpcStatus = trailers?.['grpc-status'] ?? headers?.['grpc-status'];
    if (grpcStatus && grpcStatus !== '0') throw new Error('gRPC status ' + grpcStatus);
    throw error;
  }
  const { headers, trailers } = status();
  if (headers?.[':status'] !== 200 || trailers?.['grpc-status'] !== '0') {
    throw new Error('missing successful gRPC status');
  }
  return body;
}
