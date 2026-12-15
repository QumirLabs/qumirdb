// The browser's Parquet reader module (service/parquet_reader) as the browser
// uses it: its imports and memory range, and column chunks decoded through
// service/static/parquet_reader.js into a WasmSourceBatchBuilder.
//
// usage: node test/parquet_reader.mjs <module dir> <service/static dir> [--xml <junit.xml>]

import assert from 'node:assert/strict';
import { readFileSync } from 'node:fs';
import path from 'node:path';
import { pathToFileURL } from 'node:url';
import zlib from 'node:zlib';

import { errorText, runTests, takeXmlOption } from './js_harness.mjs';

const args = process.argv.slice(2);
const xml = takeXmlOption(args);
if (args.length !== 2) {
  throw new Error('usage: parquet_reader.mjs <module dir> <service/static dir> [--xml <junit.xml>]');
}
const [moduleDir, staticDir] = args;
const staticModule = name => import(pathToFileURL(path.join(staticDir, name)).href);
const { ParquetReader, initialStringCapacity } = await staticModule('parquet_reader.js');
const { WasmSourceBatchBuilder } = await staticModule('browser_runtime.js');
const { openOpfsFile } = await staticModule('browser_storage.js');
const { BucketAllocator } = await staticModule('wasm_allocator.js');

const KiB = 1024;
const Rows = 1000;

function loadModule(bits) {
  return new WebAssembly.Module(readFileSync(path.join(moduleDir, `parquet_decode${bits}.wasm`)));
}

// The query memory of a wasm32 or wasm64 kernel module with its allocator above 1 MiB.
function queryMemory(bits) {
  const memory = bits === 64
    ? new WebAssembly.Memory({ initial: 32n, address: 'i64' })
    : new WebAssembly.Memory({ initial: 32 });
  // Query buffers start as garbage: a row the reader forgets to write shows up.
  new Uint8Array(memory.buffer).fill(0xa5, 1 << 20);
  const allocator = new BucketAllocator(memory, 1 << 20);
  const arena = {
    memory,
    alloc: size => allocator.malloc(size),
    free: ptr => allocator.free(ptr),
    view: () => new DataView(memory.buffer),
    bytes: () => new Uint8Array(memory.buffer),
  };
  const pointer = value => (bits === 64 ? BigInt(value) : Number(value));
  const env = {
    memory,
    qdb_alloc: size => pointer(arena.alloc(Number(size))),
    qdb_free: ptr => arena.free(Number(ptr)),
  };
  return { memory, arena, env };
}

// ---- A Parquet writer for single pages: thrift compact headers, RLE/bit-packed runs ----

function varint(out, value) {
  while (value >= 0x80) {
    out.push((value & 0x7f) | 0x80);
    value = Math.floor(value / 128);
  }
  out.push(value);
}

// A struct of i32 and struct fields: [[id, number | fields], ...].
function thriftStruct(out, fields) {
  let last = 0;
  for (const [id, value] of fields) {
    if (typeof value === 'number') {
      out.push(((id - last) << 4) | 5);
      varint(out, ((value << 1) ^ (value >> 31)) >>> 0);
    } else {
      out.push(((id - last) << 4) | 12);
      thriftStruct(out, value);
    }
    last = id;
  }
  out.push(0);
}

// One bit-packed run of `values`, `width` bits each.
function bitPacked(values, width) {
  const groups = Math.ceil(values.length / 8);
  const out = [];
  varint(out, (groups << 1) | 1);
  const bytes = new Uint8Array(groups * width);
  values.forEach((value, i) => {
    for (let bit = 0; bit < width; ++bit) {
      if ((value >> bit) & 1) {
        const at = i * width + bit;
        bytes[at >> 3] |= 1 << (at & 7);
      }
    }
  });
  return Uint8Array.from([...out, ...bytes]);
}

function concat(parts) {
  const out = new Uint8Array(parts.reduce((sum, part) => sum + part.length, 0));
  let at = 0;
  for (const part of parts) {
    out.set(part, at);
    at += part.length;
  }
  return out;
}

function le32(value) {
  const bytes = new Uint8Array(4);
  new DataView(bytes.buffer).setInt32(0, value, true);
  return bytes;
}

function le64(values) {
  const bytes = new Uint8Array(values.length * 8);
  values.forEach((value, i) => new DataView(bytes.buffer).setBigInt64(i * 8, BigInt(value), true));
  return bytes;
}

// FIXED_LEN_BYTE_ARRAY decimals: big-endian two's complement of `length` bytes.
function bigEndian(values, length) {
  const bytes = new Uint8Array(values.length * length);
  values.forEach((value, i) => {
    for (let k = 0; k < length; ++k) {
      bytes[i * length + k] = Number(BigInt.asUintN(8, value >> BigInt(8 * (length - 1 - k))));
    }
  });
  return bytes;
}

function plainStrings(values) {
  return concat(values.flatMap(value => {
    const bytes = new TextEncoder().encode(value);
    return [le32(bytes.length), bytes];
  }));
}

// PLAIN booleans: one bit per value, least significant bit first.
function plainBools(values) {
  const bytes = new Uint8Array((values.length + 7) >> 3);
  values.forEach((value, i) => {
    bytes[i >> 3] |= (value ? 1 : 0) << (i & 7);
  });
  return bytes;
}

// Definition levels of a v1 page: a 4-byte length, then the runs.
function definitionLevels(valid) {
  const runs = bitPacked(valid.map(Number), 1);
  return concat([le32(runs.length), runs]);
}

// A raw Snappy block: literals of up to 60 bytes and copies with two offset
// bytes from a greedy match of 4-byte sequences, overlapping ones included.
function snappy(bytes) {
  const out = [];
  varint(out, bytes.length);
  const literal = (from, to) => {
    for (let at = from; at < to; at += 60) {
      const length = Math.min(60, to - at);
      out.push((length - 1) << 2, ...bytes.subarray(at, at + length));
    }
  };
  const last = new Map();
  let pending = 0;
  let i = 0;
  while (i + 4 <= bytes.length) {
    const key = bytes[i] | (bytes[i + 1] << 8) | (bytes[i + 2] << 16) | (bytes[i + 3] << 24);
    const from = last.get(key);
    last.set(key, i);
    if (from === undefined || i - from > 0xffff) {
      ++i;
      continue;
    }
    let length = 4;
    while (length < 64 && i + length < bytes.length && bytes[from + length] === bytes[i + length]) {
      ++length;
    }
    literal(pending, i);
    out.push(2 | ((length - 1) << 2), (i - from) & 0xff, (i - from) >> 8);
    i += length;
    pending = i;
  }
  literal(pending, bytes.length);
  return Uint8Array.from(out);
}

function compress(codec, body) {
  if (codec === 'ZSTD') {
    return new Uint8Array(zlib.zstdCompressSync(body));
  }
  return codec === 'SNAPPY' ? snappy(body) : body;
}

// type: 0 data page v1, 2 dictionary page; encoding by parquet.thrift.
function page(type, body, count, encoding, codec, uncompressedSize = body.length) {
  const stored = compress(codec, body);
  const header = [];
  const pageHeader = type === 2
    ? [7, [[1, count], [2, encoding]]]
    : [5, [[1, count], [2, encoding], [3, 3], [4, 3]]];
  thriftStruct(header, [[1, type], [2, uncompressedSize], [3, stored.length], pageHeader]);
  return concat([Uint8Array.from(header), stored]);
}

// A file of one row group: columns [{ element, codec, pages, claimedSize }];
// claimedSize, when set, is the footer's total_uncompressed_size.
function parquetFile(columns) {
  const parts = [Uint8Array.from([0x50, 0x41, 0x52, 0x31])];
  let offset = 4;
  const chunks = columns.map(({ element, codec, pages, claimedSize }) => {
    const bytes = concat(pages);
    parts.push(bytes);
    const meta = {
      type: element.type,
      codec,
      path_in_schema: [element.name],
      num_values: BigInt(Rows),
      data_page_offset: BigInt(offset),
      total_compressed_size: BigInt(bytes.length),
    };
    if (claimedSize !== undefined) {
      meta.total_uncompressed_size = claimedSize;
    }
    offset += bytes.length;
    return { meta_data: meta };
  });
  const bytes = concat(parts);
  return {
    file: {
      byteLength: bytes.length,
      readInto(view, at) {
        view.set(bytes.subarray(at, at + view.length));
      },
    },
    metadata: {
      schema: [{ name: 'schema', num_children: columns.length }, ...columns.map(column => column.element)],
      num_rows: BigInt(Rows),
      row_groups: [{ num_rows: BigInt(Rows), columns: chunks }],
    },
  };
}

const rows = Array.from({ length: Rows }, (_, i) => i);
const prices = [1999n, -5n, 123456789012n, 0n];
// Unscaled DECIMAL(18,2) and (38,2) values past 2^53 and 2^64 (#1039).
const wide = [123456789012345678n, -999999999999999999n, 1n, -1n];
const huge = [10n ** 37n + 12345n, -(10n ** 37n), (1n << 64n) + 5n, -7n];
const words = ['', 'ZSTD', 'строка', 'a longer value of more than sixteen bytes'];
const valid = rows.map(i => i % 7 !== 3);

// The columns of the test file, by name: the decoded values each must give.
const columns = [
  {
    // dictionary-encoded DECIMAL(15,2) over INT64, two data pages
    spec: { name: 'price', type: 'decimal(15,2)', precision: 15, scale: 2 },
    element: { name: 'price', type: 'INT64', repetition_type: 'REQUIRED',
      converted_type: 'DECIMAL', scale: 2, precision: 15 },
    codec: 'ZSTD',
    pages: [
      page(2, le64(prices), prices.length, 0, 'ZSTD'),
      page(0, concat([Uint8Array.of(2), bitPacked(rows.slice(0, 600).map(i => i % 4), 2)]), 600, 8, 'ZSTD'),
      page(0, concat([Uint8Array.of(2), bitPacked(rows.slice(600).map(i => i % 4), 2)]), 400, 8, 'ZSTD'),
    ],
    expected: rows.map(i => prices[i % 4]),
  },
  {
    // PLAIN UTF-8 strings with nulls
    spec: { name: 'word', type: 'Nullable<string>', storageType: 'string', nullable: true },
    element: { name: 'word', type: 'BYTE_ARRAY', repetition_type: 'OPTIONAL', converted_type: 'UTF8' },
    codec: 'ZSTD',
    pages: [page(0, concat([definitionLevels(valid),
      plainStrings(rows.filter(i => valid[i]).map(i => words[i % 4]))]), Rows, 0, 'ZSTD')],
    expected: rows.map(i => (valid[i] ? words[i % 4] : null)),
  },
  {
    // an uncompressed nullable DATE without nulls: no mask
    spec: { name: 'day', type: 'Nullable<i32>', storageType: 'i32', nullable: true },
    element: { name: 'day', type: 'INT32', repetition_type: 'OPTIONAL', converted_type: 'DATE' },
    codec: 'UNCOMPRESSED',
    pages: [page(0, concat([definitionLevels(rows.map(() => true)), ...rows.map(i => le32(18000 + i))]),
      Rows, 0, 'UNCOMPRESSED')],
    expected: rows.map(i => 18000 + i),
  },
  {
    // PLAIN nullable booleans, written as a bitmap
    spec: { name: 'flag', type: 'Nullable<bool>', storageType: 'bool', nullable: true },
    element: { name: 'flag', type: 'BOOLEAN', repetition_type: 'OPTIONAL' },
    codec: 'UNCOMPRESSED',
    pages: [page(0, concat([definitionLevels(valid),
      plainBools(rows.filter(i => valid[i]).map(i => i % 3 === 0))]), Rows, 0, 'UNCOMPRESSED')],
    expected: rows.map(i => (valid[i] ? i % 3 === 0 : null)),
  },
  {
    // DECIMAL(9,2) over INT32 is widened to the i64 of the column
    spec: { name: 'small', type: 'decimal(9,2)', precision: 9, scale: 2 },
    element: { name: 'small', type: 'INT32', repetition_type: 'REQUIRED',
      converted_type: 'DECIMAL', scale: 2, precision: 9 },
    codec: 'ZSTD',
    pages: [page(0, concat(rows.map(i => le32(i - 500))), Rows, 0, 'ZSTD')],
    expected: rows.map(i => BigInt(i - 500)),
  },
  {
    // dictionary-encoded nullable DECIMAL(15,2) in 7 bytes, as pyarrow writes it
    spec: { name: 'dec7', type: 'decimal', storageType: 'i64', precision: 15, scale: 2, nullable: true },
    element: { name: 'dec7', type: 'FIXED_LEN_BYTE_ARRAY', type_length: 7, repetition_type: 'OPTIONAL',
      converted_type: 'DECIMAL', scale: 2, precision: 15 },
    codec: 'SNAPPY',
    pages: [
      page(2, bigEndian(prices, 7), prices.length, 0, 'SNAPPY'),
      page(0, concat([definitionLevels(valid), Uint8Array.of(2),
        bitPacked(rows.filter(i => valid[i]).map(i => i % 4), 2)]), Rows, 8, 'SNAPPY'),
    ],
    expected: rows.map(i => (valid[i] ? prices[i % 4] : null)),
  },
  {
    // PLAIN DECIMAL(18,2) in 8 bytes, exact past 2^53
    spec: { name: 'dec18', type: 'decimal', storageType: 'i64', precision: 18, scale: 2 },
    element: { name: 'dec18', type: 'FIXED_LEN_BYTE_ARRAY', type_length: 8, repetition_type: 'REQUIRED',
      converted_type: 'DECIMAL', scale: 2, precision: 18 },
    codec: 'ZSTD',
    pages: [page(0, bigEndian(rows.map(i => wide[i % 4]), 8), Rows, 0, 'ZSTD')],
    expected: rows.map(i => wide[i % 4]),
  },
  {
    // PLAIN DECIMAL(38,2) in 16 bytes into the BinInt of the column
    spec: { name: 'dec38', type: 'decimal', storageType: 'binint', precision: 38, scale: 2 },
    element: { name: 'dec38', type: 'FIXED_LEN_BYTE_ARRAY', type_length: 16, repetition_type: 'REQUIRED',
      converted_type: 'DECIMAL', scale: 2, precision: 38 },
    codec: 'UNCOMPRESSED',
    pages: [page(0, bigEndian(rows.map(i => huge[i % 4]), 16), Rows, 0, 'UNCOMPRESSED')],
    expected: rows.map(i => huge[i % 4]),
  },
  {
    // a FIXED_LEN_BYTE_ARRAY decimal of 17 bytes: the decoder returns -2
    spec: { name: 'dec17', type: 'decimal', storageType: 'binint', precision: 38, scale: 2 },
    element: { name: 'dec17', type: 'FIXED_LEN_BYTE_ARRAY', type_length: 17, repetition_type: 'REQUIRED',
      converted_type: 'DECIMAL', scale: 2, precision: 38 },
    codec: 'ZSTD',
    pages: [page(0, bigEndian(rows.map(() => 1n), 17), Rows, 0, 'ZSTD')],
    fallback: 'encoding',
  },
  {
    // a scale other than the column's: hyparquet reads it
    spec: { name: 'dec7s3', type: 'decimal', storageType: 'i64', precision: 15, scale: 2 },
    element: { name: 'dec7s3', type: 'FIXED_LEN_BYTE_ARRAY', type_length: 7, repetition_type: 'REQUIRED',
      converted_type: 'DECIMAL', scale: 3, precision: 15 },
    codec: 'ZSTD',
    pages: [page(0, bigEndian(rows.map(i => prices[i % 4]), 7), Rows, 0, 'ZSTD')],
    fallback: 'FIXED_LEN_BYTE_ARRAY DECIMAL',
  },
  {
    // a UUID is no decimal: hyparquet reads it
    spec: { name: 'uuid', type: 'string', storageType: 'string' },
    element: { name: 'uuid', type: 'FIXED_LEN_BYTE_ARRAY', type_length: 16, repetition_type: 'REQUIRED',
      logical_type: { type: 'UUID' } },
    codec: 'ZSTD',
    pages: [page(0, bigEndian(rows.map(BigInt), 16), Rows, 0, 'ZSTD')],
    fallback: 'FIXED_LEN_BYTE_ARRAY UUID',
  },
  {
    // SNAPPY, decompressed by the decoder
    spec: { name: 'snappy', type: 'i64' },
    element: { name: 'snappy', type: 'INT64', repetition_type: 'REQUIRED' },
    codec: 'SNAPPY',
    pages: [page(0, le64(rows.map(i => i % 300)), Rows, 0, 'SNAPPY')],
    expected: rows.map(i => BigInt(i % 300)),
  },
  {
    // DELTA_BINARY_PACKED: the decoder returns -2 and hyparquet reads the chunk
    spec: { name: 'delta', type: 'i64' },
    element: { name: 'delta', type: 'INT64', repetition_type: 'REQUIRED' },
    codec: 'ZSTD',
    pages: [page(0, le64(rows), Rows, 5, 'ZSTD')],
    fallback: 'encoding',
  },
  {
    // hyparquet turns timestamps into milliseconds: it keeps them
    spec: { name: 'stamp', type: 'i64' },
    element: { name: 'stamp', type: 'INT64', repetition_type: 'REQUIRED', converted_type: 'TIMESTAMP_MICROS' },
    codec: 'ZSTD',
    pages: [page(0, le64(rows), Rows, 0, 'ZSTD')],
    fallback: 'INT64 TIMESTAMP_MICROS',
  },
  {
    // a codec the module lacks
    spec: { name: 'lz4', type: 'i64' },
    element: { name: 'lz4', type: 'INT64', repetition_type: 'REQUIRED' },
    codec: 'LZ4',
    pages: [page(0, le64(rows), Rows, 0, 'LZ4')],
    fallback: 'codec LZ4',
  },
  {
    // a page over the host's MaxPageSize (128 MiB) is corrupt data
    spec: { name: 'huge', type: 'i64' },
    element: { name: 'huge', type: 'INT64', repetition_type: 'REQUIRED' },
    codec: 'ZSTD',
    pages: [page(0, le64(rows), Rows, 0, 'ZSTD', (128 << 20) + 1)],
    error: /Parquet column huge, row group 0: corrupt data/,
  },
  {
    // a ZSTD frame that is not one fails the query
    spec: { name: 'broken', type: 'i64' },
    element: { name: 'broken', type: 'INT64', repetition_type: 'REQUIRED' },
    codec: 'ZSTD',
    pages: [(() => {
      const bytes = page(0, le64(rows), Rows, 0, 'ZSTD');
      bytes.fill(0x5a, bytes.length - 40);
      return bytes;
    })()],
    error: /Parquet column broken, row group 0: decompression failed/,
  },
  {
    // a SNAPPY stream whose length is not the page's fails the query
    spec: { name: 'snappy_broken', type: 'i64' },
    element: { name: 'snappy_broken', type: 'INT64', repetition_type: 'REQUIRED' },
    codec: 'SNAPPY',
    pages: [page(0, le64(rows), Rows, 0, 'SNAPPY', Rows * 8 - 8)],
    error: /Parquet column snappy_broken, row group 0: decompression failed/,
  },
];

// Strings of about 43 KiB, past the 16 KiB floor: the decoder outgrows the
// initial storage unless the footer's claim is large enough. The claims are the
// footer's, so they are untrusted: hostile ones must neither fail nor allocate.
const longWords = rows.map(i => `${'x'.repeat(40)}${i}`);
const longColumn = (name, claimedSize) => ({
  spec: { name, type: 'string', storageType: 'string' },
  element: { name, type: 'BYTE_ARRAY', repetition_type: 'REQUIRED', converted_type: 'UTF8' },
  codec: 'ZSTD',
  pages: [page(0, plainStrings(longWords), Rows, 0, 'ZSTD')],
  claimedSize,
  expected: longWords,
});
columns.push(
  { ...longColumn('long_missing'), grown: true },
  longColumn('long_exact', BigInt(plainStrings(longWords).length)),
  longColumn('long_huge', 2n ** 40n),
  longColumn('long_negative', -5n),
  longColumn('long_overflow', 2n ** 70n),
);

function readColumn(memory, builder, index, column) {
  const buffer = memory.buffer;
  const mask = builder.maskPtrs[index];
  const isNull = row => mask !== 0 && ((new Uint8Array(buffer)[mask + (row >> 3)] >> (row & 7)) & 1) === 0;
  if (column.spec.storageType === 'string') {
    const offsets = new Int32Array(buffer, builder.offsetsPtrs[index], Rows + 1);
    const data = builder.dataPtrs[index];
    return rows.map(row => (isNull(row) ? null : new TextDecoder().decode(
      new Uint8Array(buffer, data + offsets[row], offsets[row + 1] - offsets[row]))));
  }
  if (column.spec.storageType === 'bool') {
    const bits = new Uint8Array(buffer, builder.dataPtrs[index], Rows >> 3);
    return rows.map(row => (isNull(row) ? null : ((bits[row >> 3] >> (row & 7)) & 1) === 1));
  }
  if (column.spec.storageType === 'i32') {
    return Array.from(new Int32Array(buffer, builder.dataPtrs[index], Rows));
  }
  if (column.spec.storageType === 'binint') {
    const words = new BigInt64Array(buffer, builder.dataPtrs[index], Rows * 2);
    return rows.map(row => (BigInt.asUintN(64, words[2 * row]) | (words[2 * row + 1] << 64n)));
  }
  const values = new BigInt64Array(buffer, builder.dataPtrs[index], Rows);
  return rows.map(row => (isNull(row) ? null : values[row]));
}

function capacityTest() {
  return {
    name: 'initial_string_capacity',
    async run() {
      const floor = Rows + 16 * KiB;
      assert.equal(initialStringCapacity(Rows, 500, undefined), floor);
      assert.equal(initialStringCapacity(Rows, 500, 0n), floor);
      assert.equal(initialStringCapacity(Rows, 500, -5n), floor);
      assert.equal(initialStringCapacity(Rows, 5000, 100000n), 100000);
      // bounded by 32x the chunk and by MaxPageSize
      assert.equal(initialStringCapacity(Rows, 5000, 2n ** 40n), 160000);
      assert.equal(initialStringCapacity(Rows, 2 ** 30, 2n ** 70n), 128 << 20);
    },
  };
}

function decodeTest(bits) {
  return {
    name: `decode_wasm${bits}`,
    async run() {
      const { memory, arena, env } = queryMemory(bits);
      const instance = await WebAssembly.instantiate(loadModule(bits), { env });
      const reader = new ParquetReader(instance, { memory, arena }, bits / 8);
      const { file, metadata } = parquetFile(columns);
      const layout = { column: { size: 56 }, rowset: { size: 64 } };
      const builder = new WasmSourceBatchBuilder(arena, layout, columns.map(column => column.spec), Rows);
      const fallbacks = [];
      const scan = reader.scan(file, metadata, (name, cause) => fallbacks.push([name, cause]));
      columns.forEach((column, index) => {
        const name = column.spec.name;
        if (column.error) {
          assert.throws(() => scan.decodeColumn(builder, name, 0, Rows), column.error);
          return;
        }
        const decoded = scan.decodeColumn(builder, name, 0, Rows);
        assert.equal(decoded, !column.fallback, name);
        if (column.fallback) {
          assert.equal(builder.nextRows[index], 0, `${name}: rows left for hyparquet`);
          return;
        }
        assert.equal(builder.nextRows[index], Rows, name);
        if (column.grown) {
          assert.ok(builder.dataCaps[index] > Rows + 16 * KiB, `${name}: the decoder grew the host buffer`);
        }
        assert.deepEqual(readColumn(memory, builder, index, column), column.expected, name);
        assert.equal(builder.maskPtrs[index] !== 0, column.expected.includes(null), `${name}: mask`);
      });
      scan.release();
      // Only the columns hyparquet read are reported, each with its cause.
      assert.deepEqual(fallbacks, columns.filter(column => column.fallback)
        .map(column => [column.spec.name, column.fallback]));
    },
  };
}

// Without a read-only sync handle (Safari) a file's readInto copies out of the File
// with FileReaderSync; here a stub over the same bytes stands in for both.
function fileCopyTest() {
  return {
    name: 'file_copy_read_into',
    async run() {
      const { file: source } = parquetFile(columns);
      const bytes = new Uint8Array(source.byteLength);
      source.readInto(bytes, 0);
      const stubFile = {
        size: bytes.length,
        slice: (start, end) => bytes.slice(start, end),
      };
      const stubs = {
        FileReaderSync: class {
          readAsArrayBuffer(blob) {
            return blob.buffer.slice(blob.byteOffset, blob.byteOffset + blob.length);
          }
        },
        navigator: { storage: { getDirectory: async () => {
          const directory = { getDirectoryHandle: async () => directory,
            getFileHandle: async () => ({ getFile: async () => stubFile }) };
          return directory;
        } } },
      };
      const saved = Object.getOwnPropertyDescriptors(globalThis);
      Object.defineProperties(globalThis, Object.fromEntries(Object.entries(stubs)
        .map(([name, value]) => [name, { value, configurable: true, writable: true }])));
      try {
        const opened = await openOpfsFile('dataset', 'file.parquet');
        assert.equal(opened.byteLength, bytes.length);
        const view = new Uint8Array(100);
        opened.readInto(view, 7);
        assert.deepEqual(view, bytes.subarray(7, 107));
        // Past the end the copy is short, as a failed sync-handle read is.
        assert.throws(() => opened.readInto(new Uint8Array(100), bytes.length - 10), /short read/);
        opened.close();
      } finally {
        for (const name of Object.keys(stubs)) {
          if (saved[name]) {
            Object.defineProperty(globalThis, name, saved[name]);
          } else {
            delete globalThis[name];
          }
        }
      }
    },
  };
}

// The module imports the kernels' memory and allocator only, and its data
// and stack stay in [256 KiB, 1 MiB) of the query memory.
function moduleTest(bits) {
  return {
    name: `module_wasm${bits}`,
    async run() {
      const module = loadModule(bits);
      const imports = WebAssembly.Module.imports(module)
        .map(item => `${item.module}.${item.name}:${item.kind}`).sort();
      assert.deepEqual(imports, ['env.memory:memory', 'env.qdb_alloc:function', 'env.qdb_free:function']);
      const exports = WebAssembly.Module.exports(module).map(item => item.name).sort();
      assert.deepEqual(exports, ['__heap_base', 'pq_begin_chunk', 'pq_decode', 'pq_release']);
      const instance = await WebAssembly.instantiate(module, { env: queryMemory(bits).env });
      const heapBase = Number(instance.exports.__heap_base.value);
      assert.ok(heapBase > 256 * KiB && heapBase <= 1024 * KiB, `__heap_base ${heapBase}`);
    },
  };
}

try {
  const tests = [capacityTest(), ...[32, 64].flatMap(bits => [moduleTest(bits), decodeTest(bits)]), fileCopyTest()];
  if (await runTests('parquet-reader', tests, { xml }) > 0) {
    process.exitCode = 1;
  }
} catch (error) {
  console.error(`parquet_reader.mjs: ${errorText(error)}`);
  process.exitCode = 1;
}
