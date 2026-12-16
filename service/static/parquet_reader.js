// The Parquet reader module (service/parquet_reader): decode.oz, snappy.oz and
// the ZSTD decompressor, compiled once per worker and instantiated on each
// query's memory. It decodes column chunks straight into the buffers of a
// WasmSourceBatchBuilder; a chunk it cannot decode stays with hyparquet.

import { instantiateOnQueryMemory } from './browser_runtime.js';

// parquet.thrift Type and CompressionCodec, by hyparquet's names.
const PhysicalTypes = [
  'BOOLEAN', 'INT32', 'INT64', 'INT96', 'FLOAT', 'DOUBLE', 'BYTE_ARRAY', 'FIXED_LEN_BYTE_ARRAY',
];
const Codecs = ['UNCOMPRESSED', 'SNAPPY', 'GZIP', 'LZO', 'BROTLI', 'LZ4', 'ZSTD', 'LZ4_RAW'];
// The decoder reads uncompressed and SNAPPY pages itself; the module's C code
// decompresses ZSTD.
const ModuleCodecs = new Set(['UNCOMPRESSED', 'SNAPPY', 'ZSTD']);

// The decoder reads whole 8- and 16-byte words past the end of a chunk.
const ChunkPadding = 64;
// Covers DuckDB's data pages of up to 100 MiB; the decoder's buffers for a
// corrupt chunk stay within about 3 times this.
const MaxPageSize = 128 << 20;
const StringPadding = 64;

// Codes of decode.oz; -2 (unsupported) leaves the chunk to hyparquet.
const Unsupported = -2;
const Errors = new Map([
  [-1, 'corrupt data'],
  [-3, 'decompression failed'],
  [-4, 'dictionary index out of range'],
  [-5, 'the column chunk ended early'],
  [-6, 'allocation failed'],
  [-7, 'string data exceeds 2 GiB'],
]);

// Byte offsets of the PqColumn and PqOutput fields the host sets (decode.oz).
// Under wasm32 a pointer takes 4 bytes; in PqColumn each one is followed by
// an 8-byte aligned field, so only PqOutput differs.
function structLayout(pointerSize) {
  return {
    column: {
      size: 392, chunk: 0, chunkSize: 8, codec: 16, codecs: 24, type: 32, maxDef: 40, maxPageSize: 48,
      typeLength: 56, decimalWidth: 64,
    },
    output: pointerSize === 4
      ? { size: 48, data: 0, dataCap: 8, dataSize: 16, offsets: 24, mask: 28, nullCount: 32, row: 40 }
      : { size: 56, data: 0, dataCap: 8, dataSize: 16, offsets: 24, mask: 32, nullCount: 40, row: 48 },
  };
}

// Initial string storage of a chunk; the decoder replaces it when it outgrows it.
// The floor (a byte per row, 16 KiB) covers one-byte dictionary values. The
// footer's uncompressed size is untrusted: 32x the chunk size (a generous
// compression ratio for text) and MaxPageSize bound it.
export function initialStringCapacity(rowCount, chunkSize, uncompressedSize) {
  const claimed = Math.min(Number(uncompressedSize) || 0, chunkSize * 32, MaxPageSize);
  return Math.max(rowCount + (16 << 10), claimed);
}

const modules = new Map();
const readers = new WeakMap();

// Null when the module cannot be loaded: hyparquet then decodes every page.
function loadModule(pointerSize) {
  let module = modules.get(pointerSize);
  if (!module) {
    const url = new URL(`./parquet_decode${pointerSize * 8}.wasm`, import.meta.url);
    module = WebAssembly.compileStreaming(fetch(url)).catch(error => {
      console.warn(`Parquet reader module ${url}: ${error.message || error}`);
      return null;
    });
    modules.set(pointerSize, module);
  }
  return module;
}

// Why this browser cannot use the module, or null; the page tells the user at
// start. The module is the one queries use: pointerSize 4 or 8.
export async function parquetReaderUnavailable(pointerSize) {
  if (!(await loadModule(pointerSize))) {
    return 'the reader module failed to load';
  }
  return null;
}

// The reader of the query that `runtime` (a source's runtime context) runs, or null.
export function parquetReaderFor(runtime) {
  let reader = readers.get(runtime.shared);
  if (!reader) {
    const pointerSize = runtime.layout.pointerSize === 4 ? 4 : 8;
    reader = loadModule(pointerSize).then(async module => module && new ParquetReader(
      await instantiateOnQueryMemory(module, runtime.shared), runtime.shared, pointerSize));
    readers.set(runtime.shared, reader);
  }
  return reader;
}

export class ParquetReader {
  constructor(instance, shared, pointerSize) {
    this.exports = instance.exports;
    this.memory = shared.memory;
    this.arena = shared.arena;
    this.pointerSize = pointerSize;
    this.layout = structLayout(pointerSize);
  }

  // A scan of `file` (with readInto) whose footer hyparquet read as `metadata`.
  // onFallback(column, cause) hears of each column hyparquet reads instead.
  scan(file, metadata, onFallback = null) {
    return new ParquetScan(this, file, metadata, onFallback);
  }

  pointer(value) {
    return this.pointerSize === 4 ? Number(value) : BigInt(value);
  }

  setPointer(dv, offset, value) {
    if (this.pointerSize === 4) {
      dv.setUint32(offset, Number(value), true);
    } else {
      dv.setBigUint64(offset, BigInt(value), true);
    }
  }

  getPointer(dv, offset) {
    return this.pointerSize === 4 ? dv.getUint32(offset, true) : Number(dv.getBigUint64(offset, true));
  }
}

// How a column chunk maps to its target, or the reason (a string) why only
// hyparquet reads it. The decoded values must equal what hyparquet's values become in the
// builder: decimals are the scaled values (INT32, INT64 and big-endian
// FIXED_LEN_BYTE_ARRAY into i64 or BinInt), DATE is days, but timestamps turn
// into milliseconds and JSON into objects.
function decodePlan(element, meta, target) {
  if (!ModuleCodecs.has(meta.codec)) {
    return `codec ${meta.codec}`;
  }
  const repetition = element.repetition_type;
  if (repetition !== 'REQUIRED' && repetition !== 'OPTIONAL') {
    return 'repeated column';
  }
  const physical = meta.type;
  const converted = element.converted_type;
  const logical = element.logical_type?.type;
  const decimal = target.scale >= 0 && converted === 'DECIMAL' && (element.scale || 0) === target.scale;
  const fixed = physical === 'FIXED_LEN_BYTE_ARRAY';
  let width = 0;
  let widen = false;
  switch (target.storage) {
    case 'bool':
      width = physical === 'BOOLEAN' ? 1 : 0;
      break;
    case 'f32':
      width = physical === 'FLOAT' ? 4 : 0;
      break;
    case 'f64':
      width = physical === 'DOUBLE' ? 8 : 0;
      break;
    case 'i32':
      width = physical === 'INT32' && converted !== 'DECIMAL' && target.scale < 0 ? 4 : 0;
      break;
    case 'i64':
      if (target.scale >= 0) {
        width = !decimal ? 0 : physical === 'INT64' || fixed ? 8 : physical === 'INT32' ? 4 : 0;
        widen = width === 4;
      } else {
        const timestamp = converted === 'TIMESTAMP_MILLIS' || converted === 'TIMESTAMP_MICROS'
          || logical === 'TIMESTAMP';
        width = physical === 'INT64' && !timestamp ? 8 : 0;
      }
      break;
    case 'string': {
      const text = (converted === undefined || converted === 'UTF8' || converted === 'ENUM')
        && (logical === undefined || logical === 'STRING' || logical === 'ENUM');
      width = physical === 'BYTE_ARRAY' && text ? -1 : 0;
      break;
    }
    case 'binint':
      width = decimal && fixed ? 16 : 0;
      break;
    default:
      break;
  }
  if (width === 0) {
    return [physical, logical || converted].filter(Boolean).join(' ');
  }
  return {
    type: PhysicalTypes.indexOf(physical),
    codec: Codecs.indexOf(meta.codec),
    maxDef: repetition === 'OPTIONAL' ? 1 : 0,
    // The decoder checks the footer's length: 1 to 16 bytes, else hyparquet.
    typeLength: fixed ? Number(element.type_length) || 0 : 0,
    decimalWidth: fixed ? width : 0,
    width,
    widen,
  };
}

class ParquetScan {
  constructor(reader, file, metadata, onFallback) {
    this.reader = reader;
    this.onFallback = onFallback;
    this.file = file;
    this.metadata = metadata;
    // Top-level leaves by name; leaves are the schema elements with a type,
    // in the order of the column chunks.
    this.leaves = new Map();
    const elements = (metadata.schema || []).filter(element => element.type);
    const chunks = metadata.row_groups?.[0]?.columns || [];
    chunks.forEach((chunk, index) => {
      const path = chunk.meta_data?.path_in_schema;
      if (path?.length === 1 && elements[index]?.name === path[0]) {
        this.leaves.set(path[0], { index, element: elements[index] });
      }
    });
    const { arena } = reader;
    const { column, output } = reader.layout;
    this.columnPtr = arena.alloc(column.size);
    this.outputPtr = arena.alloc(output.size);
    arena.bytes().fill(0, this.columnPtr, this.columnPtr + column.size);
    this.chunkPtr = 0;
    this.chunkCap = 0;
  }

  // Decodes column `name` of row group `rowGroup` into `builder`. False when
  // the module cannot: hyparquet then reads the column of this row group.
  decodeColumn(builder, name, rowGroup, rowCount) {
    const leaf = this.leaves.get(String(name));
    const meta = leaf && this.metadata.row_groups[rowGroup]?.columns?.[leaf.index]?.meta_data;
    const target = meta && builder.columnTarget(name);
    const plan = target ? decodePlan(leaf.element, meta, target) : 'nested column';
    if (typeof plan === 'string') {
      this.onFallback?.(String(name), plan);
      return false;
    }
    const reader = this.reader;
    const { arena, exports, layout } = reader;
    const start = Number(meta.dictionary_page_offset || meta.data_page_offset);
    const size = Number(meta.total_compressed_size);
    const where = `Parquet column ${name}, row group ${rowGroup}`;
    if (!(start >= 0 && size >= 0 && start + size <= this.file.byteLength)) {
      throw new Error(`${where}: the column chunk is outside the file`);
    }

    // Every allocation comes before the views: growing memory detaches them.
    if (size + ChunkPadding > this.chunkCap) {
      arena.free(this.chunkPtr);
      this.chunkCap = size + ChunkPadding;
      this.chunkPtr = arena.alloc(this.chunkCap);
    }
    const maskBytes = Math.max((rowCount + 7) >> 3, 1);
    const mask = plan.maxDef > 0 ? arena.alloc(maskBytes) : 0;
    const strings = plan.width < 0;
    const data = plan.widen ? arena.alloc(Math.max(rowCount, 1) * 4) : strings ? 0 : target.dataPtr;
    const stringCap = strings ? initialStringCapacity(rowCount, size, meta.total_uncompressed_size) : 0;
    const stringData = stringCap > 0 ? arena.alloc(stringCap + StringPadding) : 0;
    this.file.readInto(new Uint8Array(reader.memory.buffer, this.chunkPtr, size), start);
    if (mask) {
      // The decoder writes the bit of every row. As the builder's own masks,
      // the bits past the last row stay set.
      arena.bytes()[mask + maskBytes - 1] = 0xff;
    }

    let dv = arena.view();
    const col = this.columnPtr;
    const out = this.outputPtr;
    const c = layout.column;
    const o = layout.output;
    reader.setPointer(dv, col + c.chunk, this.chunkPtr);
    dv.setBigInt64(col + c.chunkSize, BigInt(size), true);
    dv.setBigInt64(col + c.codec, BigInt(plan.codec), true);
    reader.setPointer(dv, col + c.codecs, 0);
    dv.setBigInt64(col + c.type, BigInt(plan.type), true);
    dv.setBigInt64(col + c.maxDef, BigInt(plan.maxDef), true);
    dv.setBigInt64(col + c.maxPageSize, BigInt(MaxPageSize), true);
    dv.setBigInt64(col + c.typeLength, BigInt(plan.typeLength), true);
    dv.setBigInt64(col + c.decimalWidth, BigInt(plan.decimalWidth), true);
    new Uint8Array(reader.memory.buffer, out, o.size).fill(0);
    reader.setPointer(dv, out + o.data, strings ? stringData : data);
    // A bool column is a bitmap: its buffer is ceil(rowCount / 8) bytes.
    const dataCap = strings ? stringCap : target.storage === 'bool'
      ? Math.max((rowCount + 7) >> 3, 1) : Math.max(rowCount, 1) * plan.width;
    dv.setBigInt64(out + o.dataCap, BigInt(dataCap), true);
    reader.setPointer(dv, out + o.offsets, strings ? target.offsetsPtr : 0);
    reader.setPointer(dv, out + o.mask, mask);

    let status = Number(exports.pq_begin_chunk(reader.pointer(col)));
    if (status === 0) {
      status = Number(exports.pq_decode(reader.pointer(col), reader.pointer(out), BigInt(rowCount)));
    }

    dv = arena.view();
    const nullCount = Number(dv.getBigInt64(out + o.nullCount, true));
    const decodedStrings = strings ? reader.getPointer(dv, out + o.data) : 0;
    if (status < 0) {
      // After an error the chunk is done: its buffers go before the next one.
      exports.pq_release(reader.pointer(col));
      arena.free(decodedStrings);
      arena.free(mask);
      if (plan.widen) {
        arena.free(data);
      }
      if (status === Unsupported) {
        this.onFallback?.(String(name), 'encoding');
        return false;
      }
      throw new Error(`${where}: ${Errors.get(status) || `decoder error ${status}`}`);
    }

    if (plan.widen) {
      const narrow = new Int32Array(reader.memory.buffer, data, rowCount);
      const wide = new BigInt64Array(reader.memory.buffer, target.dataPtr, rowCount);
      for (let i = 0; i < rowCount; ++i) {
        wide[i] = BigInt(narrow[i]);
      }
      arena.free(data);
    }
    if (mask && nullCount === 0) {
      arena.free(mask);
    }
    builder.finishDecodedColumn(target.index, {
      stringData: decodedStrings,
      stringCap: strings ? Number(dv.getBigInt64(out + o.dataCap, true)) : 0,
      stringBytes: strings ? Number(dv.getBigInt64(out + o.dataSize, true)) : 0,
      mask: nullCount > 0 ? mask : 0,
    });
    return true;
  }

  release() {
    const { arena, exports } = this.reader;
    exports.pq_release(this.reader.pointer(this.columnPtr));
    arena.free(this.chunkPtr);
    arena.free(this.columnPtr);
    arena.free(this.outputPtr);
  }
}
