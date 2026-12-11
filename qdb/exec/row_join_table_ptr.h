#pragma once

#include <memory>

namespace NQdb {

// For headers that only hold the table: row_join_exec.h pulls in the kernel compiler.
class TRowJoinTable;
using TRowJoinTablePtr = std::shared_ptr<TRowJoinTable>;

} // namespace NQdb
