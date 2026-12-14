#include <qdb/kernel/parquet_decoder.h>

#include <qdb/kernel/compiler.h>
#include <qdb/kernel/lib.h>

#include <qumir/runner/runner_llvm.h>

#include <algorithm>
#include <iterator>
#include <utility>

namespace NQdb::NKernel {

const std::vector<std::string>& ParquetDecoderEntrypoints() {
    static const std::vector<std::string> entrypoints = {"pq_begin_chunk", "pq_decode", "pq_release"};
    return entrypoints;
}

const std::vector<std::string>& ParquetDecoderFiles() {
    static const std::vector<std::string> files = {"decode.oz", "snappy.oz"};
    return files;
}

std::expected<NQumir::NAst::TExprPtr, NQumir::TError> ParquetDecoderProgram(
    NQumir::NAst::TTypeFactory& types,
    const std::vector<std::string>& sources)
{
    std::vector<NQumir::NAst::TExprPtr> program;
    for (const auto& source : sources) {
        auto library = ParseFunctionLibrary(types, source, false);
        if (!library) {
            return std::unexpected(std::move(library.error()));
        }
        std::ranges::move(*library, std::back_inserter(program));
    }
    return NQumir::MakeIntrusive<NQumir::NAst::TBlockExpr>(NQumir::TLocation{}, std::move(program));
}

std::expected<std::string, NQumir::TError> CompileParquetDecoderWasm(
    NQumir::NAst::TTypeFactory& types,
    std::shared_ptr<const TModuleBase> base,
    int wasmBits)
{
    std::vector<std::string> sources;
    for (const auto& name : ParquetDecoderFiles()) {
        sources.push_back(ReadKernel("parquet", name));
    }
    auto program = ParquetDecoderProgram(types, sources);
    if (!program) {
        return std::unexpected(std::move(program.error()));
    }
    auto options = KernelRunnerOptions();
    options.NativeCode = false;
    options.TargetTriple = wasmBits == 32 ? "wasm32-unknown-unknown" : "wasm64-unknown-unknown";
    // Chrome has wasm SIMD since version 91: 16-byte copies become v128 loads and stores.
    options.TargetFeatures = "+simd128";
    NQumir::TLLVMRunner runner(options, nullptr, &types);
    TQueryModules modules(types, std::move(base));
    return CompileKernelAstToObject(runner, modules, {.Ast = std::move(*program)}, ParquetDecoderEntrypoints());
}

} // namespace NQdb::NKernel
