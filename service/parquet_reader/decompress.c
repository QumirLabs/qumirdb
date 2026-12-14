// The host primitive of decode.oz in the browser's Parquet reader module:
// ZSTD by the reference decompressor. There is no libc: zstd allocates from
// the query's allocator, and memcpy/memset compile to bulk-memory instructions.

#include <stddef.h>
#include <stdint.h>
#include <string.h>

#include <zstd.h>

// The kernels' allocator (createQdbEnv in service/static/browser_runtime.js).
__attribute__((import_module("env"), import_name("qdb_alloc"))) void* qdb_alloc(int64_t size);
__attribute__((import_module("env"), import_name("qdb_free"))) void qdb_free(void* ptr);

void* malloc(size_t size) {
    return qdb_alloc((int64_t)size);
}

void* calloc(size_t count, size_t size) {
    if (size != 0 && count > SIZE_MAX / size) {
        return NULL;
    }
    void* ptr = qdb_alloc((int64_t)(count * size));
    if (ptr) {
        memset(ptr, 0, count * size);
    }
    return ptr;
}

void free(void* ptr) {
    if (ptr) {
        qdb_free(ptr);
    }
}

// parquet.thrift CompressionCodec.
enum {
    CodecZstd = 6,
};

// An instance serves one query, so its one context lives as long as the query's memory.
static ZSTD_DCtx* Context;

int64_t qdb_parquet_decompress(
    void* codecs, int64_t codec, const uint8_t* src, int64_t srcSize, uint8_t* dst, int64_t dstSize)
{
    (void)codecs;
    if (codec != CodecZstd || srcSize < 0 || dstSize < 0) {
        return -1;
    }
    if (!Context) {
        Context = ZSTD_createDCtx();
        if (!Context) {
            return -1;
        }
    }
    const size_t produced = ZSTD_decompressDCtx(Context, dst, (size_t)dstSize, src, (size_t)srcSize);
    return ZSTD_isError(produced) ? -1 : (int64_t)produced;
}
