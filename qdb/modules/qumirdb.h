#pragma once

#include <qumir/parser/type_factory.h>

#include <string_view>

namespace NQumir {
namespace NRegistry {

// The type `name` that qumirdb.oz declares. `types` is a query's factory, whose base holds the
// types of the parsed module (NQdb::NKernel::TModuleBase).
NAst::TTypePtr QumirDbNamedType(NAst::TTypeFactory& types, std::string_view name);
void EnsureQumirDbRuntimeSymbolsLinked();

} // namespace NRegistry
} // namespace NQumir
