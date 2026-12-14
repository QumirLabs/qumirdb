#pragma once

#include <qdb/kernel/query_modules.h>

#include <qumir/error.h>
#include <qumir/parser/ast.h>
#include <qumir/parser/type_factory.h>

#include <expected>
#include <memory>
#include <string>
#include <vector>

namespace NQdb::NKernel {

// The Parquet column-chunk decoder of kernel/parquet: decode.oz and the Snappy
// decompressor it calls. Native execution reads Parquet with Arrow; the browser
// runs the decoder as a static wasm module (service/parquet_reader), and
// test_parquet_decode compares it with Arrow.

const std::vector<std::string>& ParquetDecoderEntrypoints();

// The decoder's files in kernel/parquet.
const std::vector<std::string>& ParquetDecoderFiles();

// The texts of the decoder's files (ReadKernel("parquet", name)) as one program.
std::expected<NQumir::NAst::TExprPtr, NQumir::TError> ParquetDecoderProgram(
    NQumir::NAst::TTypeFactory& types,
    const std::vector<std::string>& sources);

// The decoder as a wasm32 or wasm64 object (wasmBits 32 or 64), compiled as wasm kernels are.
std::expected<std::string, NQumir::TError> CompileParquetDecoderWasm(
    NQumir::NAst::TTypeFactory& types,
    std::shared_ptr<const TModuleBase> base,
    int wasmBits);

} // namespace NQdb::NKernel
