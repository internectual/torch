#!/usr/bin/env node
// Remove KHR_meshopt_compression from GLB companions so native clients that
// do not ship a meshopt decoder can read MapGenius's generated tree models.
import fs from "node:fs/promises";
import { pathToFileURL } from "node:url";

const [inputPath, outputPath, decoderPath] = process.argv.slice(2);
if (!inputPath || !outputPath || !decoderPath) {
  throw new Error("usage: decode_mapgenius_glb.mjs input.glb output.glb meshopt_decoder.mjs");
}
const { MeshoptDecoder } = await import(pathToFileURL(decoderPath).href);
await MeshoptDecoder.ready;

const input = await fs.readFile(inputPath);
if (input.readUInt32LE(0) !== 0x46546c67 || input.readUInt32LE(4) !== 2)
  throw new Error(`${inputPath}: expected a GLB v2 file`);
let offset = 12;
let document;
let binary;
while (offset + 8 <= input.length) {
  const length = input.readUInt32LE(offset);
  const kind = input.readUInt32LE(offset + 4);
  offset += 8;
  if (offset + length > input.length) throw new Error(`${inputPath}: truncated GLB chunk`);
  if (kind === 0x4e4f534a) document = JSON.parse(input.toString("utf8", offset, offset + length));
  if (kind === 0x004e4942) binary = input.subarray(offset, offset + length);
  offset += length;
}
if (!document || !binary) throw new Error(`${inputPath}: missing JSON or BIN chunk`);

const pieces = [];
let binaryLength = 0;
const append = (bytes) => {
  const padding = (4 - (binaryLength & 3)) & 3;
  if (padding) {
    pieces.push(Buffer.alloc(padding));
    binaryLength += padding;
  }
  const byteOffset = binaryLength;
  pieces.push(Buffer.from(bytes));
  binaryLength += bytes.length;
  return byteOffset;
};

let decodedAny = false;
for (const view of document.bufferViews ?? []) {
  const meshopt = view.extensions?.KHR_meshopt_compression;
  if (meshopt) {
    if (meshopt.buffer !== 0)
      throw new Error(`${inputPath}: meshopt source buffer ${meshopt.buffer} is not embedded`);
    const start = meshopt.byteOffset ?? 0;
    const end = start + meshopt.byteLength;
    if (start < 0 || end > binary.length)
      throw new Error(`${inputPath}: meshopt data is outside the BIN chunk`);
    const source = new Uint8Array(binary.buffer, binary.byteOffset + start, meshopt.byteLength);
    const decoded = await MeshoptDecoder.decodeGltfBufferAsync(
      meshopt.count,
      meshopt.byteStride,
      source,
      meshopt.mode,
      meshopt.filter ?? "NONE",
    );
    if (decoded.byteLength !== view.byteLength)
      throw new Error(`${inputPath}: decoded buffer view has unexpected length`);
    view.buffer = 0;
    view.byteOffset = append(decoded);
    delete view.extensions.KHR_meshopt_compression;
    if (Object.keys(view.extensions).length === 0) delete view.extensions;
    decodedAny = true;
  } else if (view.buffer === 0) {
    const start = view.byteOffset ?? 0;
    const end = start + view.byteLength;
    if (start < 0 || end > binary.length)
      throw new Error(`${inputPath}: buffer view is outside the BIN chunk`);
    view.byteOffset = append(binary.subarray(start, end));
  } else {
    throw new Error(`${inputPath}: unsupported uncompressed external buffer ${view.buffer}`);
  }
}

if (!decodedAny) {
  await fs.writeFile(outputPath, input);
  console.log(`Copied ${inputPath}`);
  process.exit(0);
}

document.buffers = [{ byteLength: binaryLength }];
for (const key of ["extensionsUsed", "extensionsRequired"]) {
  if (Array.isArray(document[key])) {
    document[key] = document[key].filter((name) => name !== "KHR_meshopt_compression");
    if (!document[key].length) delete document[key];
  }
}

const json = Buffer.from(JSON.stringify(document));
const jsonPadding = (4 - (json.length & 3)) & 3;
const jsonChunk = Buffer.concat([json, Buffer.alloc(jsonPadding, 0x20)]);
const binChunk = Buffer.concat([Buffer.concat(pieces), Buffer.alloc((4 - (binaryLength & 3)) & 3)]);
const totalLength = 12 + 8 + jsonChunk.length + 8 + binChunk.length;
const output = Buffer.alloc(totalLength);
output.writeUInt32LE(0x46546c67, 0);
output.writeUInt32LE(2, 4);
output.writeUInt32LE(totalLength, 8);
output.writeUInt32LE(jsonChunk.length, 12);
output.writeUInt32LE(0x4e4f534a, 16);
jsonChunk.copy(output, 20);
let at = 20 + jsonChunk.length;
output.writeUInt32LE(binChunk.length, at);
output.writeUInt32LE(0x004e4942, at + 4);
binChunk.copy(output, at + 8);
await fs.writeFile(outputPath, output);
console.log(`${decodedAny ? "Decoded" : "Copied"} ${inputPath}`);
