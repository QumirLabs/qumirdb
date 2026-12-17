#pragma once

#include <qdb/plan/ops/operator.h>
#include <qdb/plan/types/decimal_range.h>

namespace NQdb {

// The ranges of the DECIMAL columns of the rows of `input`: a column read unchanged from a
// Parquet column, through renaming projections, the operators that pass input columns on,
// UNION ALL, group keys and MIN/MAX, has the range of that column's min/max statistics.
TDecimalColumnRanges DecimalInputRanges(const TOperatorPtr& input);

} // namespace NQdb
