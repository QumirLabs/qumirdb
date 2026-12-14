#include <qdb/kernel/parquet_decoder.h>

#include <qdb/kernel/compiler.h>
#include <qdb/kernel/lib.h>

#include <qumir/runner/runner_llvm.h>

#include <utility>

namespace NQdb::NKernel {

const std::vector<std::string>& ParquetDecoderEntrypoints() {
    static const std::vector<std::string> entrypoints = {"pq_begin_chunk", "pq_decode", "pq_release"};
    return entrypoints;
}

std::expected<NQumir::NAst::TExprPtr, NQumir::TError> ParquetDecoderProgram(
    NQumir::NAst::TTypeFactory& types,
    const std::string& source)
{
    auto library = ParseFunctionLibrary(types, source, false);
    if (!library) {
        return std::unexpected(std::move(library.error()));
    }
    return NQumir::MakeIntrusive<NQumir::NAst::TBlockExpr>(NQumir::TLocation{}, std::move(*library));
}

std::expected<std::string, NQumir::TError> CompileParquetDecoderWasm(
    NQumir::NAst::TTypeFactory& types,
    std::shared_ptr<const TModuleBase> base,
    int wasmBits)
{
    auto program = ParquetDecoderProgram(types, ReadKernel("parquet", "decode.oz"));
    if (!program) {
        return std::unexpected(std::move(program.error()));
    }
    auto options = KernelRunnerOptions();
    options.NativeCode = false;
    options.TargetTriple = wasmBits == 32 ? "wasm32-unknown-unknown" : "wasm64-unknown-unknown";
    NQumir::TLLVMRunner runner(options, nullptr, &types);
    TQueryModules modules(types, std::move(base));
    return CompileKernelAstToObject(runner, modules, {.Ast = std::move(*program)}, ParquetDecoderEntrypoints());
}

} // namespace NQdb::NKernel
