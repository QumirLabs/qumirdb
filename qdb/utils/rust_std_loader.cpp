#include <qdb/utils/rust_std_loader.h>

#include <dlfcn.h>

#include <cstdio>
#include <filesystem>
#include <memory>
#include <string>
#include <string_view>

namespace NQdb::NUtils {

namespace {

std::expected<std::string, NQumir::TError> RustTargetLibDir() {
    using TPipe = std::unique_ptr<FILE, decltype(&::pclose)>;
    TPipe pipe(::popen("rustc --print target-libdir", "r"), &::pclose);
    if (!pipe) {
        return std::unexpected(NQumir::TError("cannot execute rustc"));
    }

    std::string result;
    char buffer[4096];
    while (std::fgets(buffer, sizeof(buffer), pipe.get())) {
        result += buffer;
    }
    const int status = ::pclose(pipe.release());
    if (status != 0) {
        return std::unexpected(NQumir::TError("rustc --print target-libdir failed"));
    }

    while (!result.empty() &&
        (result.back() == '\n' || result.back() == '\r'))
    {
        result.pop_back();
    }
    if (result.empty()) {
        return std::unexpected(NQumir::TError("rustc returned an empty target library directory"));
    }
    return result;
}

std::expected<std::filesystem::path, NQumir::TError> FindRustStd() {
#if defined(__APPLE__)
    constexpr std::string_view suffix = ".dylib";
#else
    constexpr std::string_view suffix = ".so";
#endif

    const auto libDir = RustTargetLibDir();
    if (!libDir) {
        return std::unexpected(libDir.error());
    }
    const std::string& targetLibDir = *libDir;
    std::error_code ec;
    // increment(ec) keeps a directory error from throwing out of the loop.
    for (std::filesystem::directory_iterator it(targetLibDir, ec), end; !ec && it != end; it.increment(ec)) {
        const std::string name = it->path().filename().string();
        if (name.starts_with("libstd-") && name.ends_with(suffix)) {
            return it->path();
        }
    }
    return std::unexpected(NQumir::TError(
        "cannot find the Rust std dynamic library in " + targetLibDir +
        (ec ? ": " + ec.message() : "")));
}

} // namespace

std::expected<std::shared_ptr<TRustStdLoader>, NQumir::TError> TRustStdLoader::Load() {
    const auto rustStd = FindRustStd();
    if (!rustStd) {
        return std::unexpected(rustStd.error());
    }
    ::dlerror();
    void* handle = ::dlopen(rustStd->c_str(), RTLD_NOW | RTLD_GLOBAL);
    if (!handle) {
        const char* error = ::dlerror();
        return std::unexpected(NQumir::TError(
            "cannot load " + rustStd->string() + ": " +
            (error ? std::string(error) : "unknown dlopen error")));
    }
    return std::shared_ptr<TRustStdLoader>(new TRustStdLoader(handle));
}

TRustStdLoader::~TRustStdLoader() {
    if (Handle_) {
        ::dlclose(Handle_);
    }
}

} // namespace NQdb::NUtils
