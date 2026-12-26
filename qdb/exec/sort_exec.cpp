#include <qdb/exec/sort_exec.h>

#include <qdb/exec/sort_key_ops.h>
#include <qdb/modules/qumirdb_runtime.h>

#include <algorithm>
#include <cmath>
#include <cstring>
#include <queue>
#include <stdexcept>
#include <string_view>
#include <utility>

namespace NQdb {

struct TGatheredColumn {
    std::vector<char> Data;
    std::vector<int64_t> Offsets;
    std::vector<uint8_t> Mask;
    TColumn Column{};
};

namespace {

struct TSortedRowSetData {
    std::vector<TGatheredColumn> Gathered;
    std::vector<TColumn> Columns;
};

struct TLimitRowSetData {
    TRowSet Input{};
    std::vector<uint8_t> Selection;
};

void DestroySortedRowSet(TRowSet* rowSet) {
    delete static_cast<TSortedRowSetData*>(rowSet->Private);
}

void DestroyLimitRowSet(TRowSet* rowSet) {
    auto* data = static_cast<TLimitRowSetData*>(rowSet->Private);
    Release(&data->Input);
    delete data;
}

bool IsBitSet(const uint8_t* data, int64_t bit) {
    return ((data[bit / 8] >> (bit % 8)) & 1) != 0;
}

void ClearBit(std::vector<uint8_t>& mask, size_t i) {
    mask[i / 8] &= ~(uint8_t(1) << (i % 8));
}

bool SourceValid(const TColumn& col, int32_t row) {
    if (!col.Mask) {
        return true;
    }
    return IsBitSet(col.Mask, col.MaskBitOffset + row);
}

int64_t OffsetAt(const TColumn& col, int32_t i) {
    if (col.OffsetWidth == 8) {
        return static_cast<const int64_t*>(col.Offsets)[i];
    }
    return static_cast<const int32_t*>(col.Offsets)[i];
}

std::string_view StringAt(const TColumn& col, int32_t row) {
    const int64_t begin = OffsetAt(col, row);
    const int64_t end = OffsetAt(col, row + 1);
    return std::string_view(col.Data + begin, static_cast<size_t>(end - begin));
}

bool BoolAt(const TColumn& col, int32_t row) {
    return IsBitSet(reinterpret_cast<const uint8_t*>(col.Data), col.DataBitOffset + row);
}

template <class T>
int CompareScalar(T lhs, T rhs) {
    if (lhs < rhs) {
        return -1;
    }
    if (rhs < lhs) {
        return 1;
    }
    return 0;
}

// The order of the kernel sort: NaN equals NaN and is above every number, and
// -0 equals +0, as in PostgreSQL.
// TODO(#759): a second copy of that order until the merge is a kernel.
template <class T>
int CompareFloat(T lhs, T rhs)
{
    if (std::isnan(lhs) || std::isnan(rhs)) {
        return CompareScalar(std::isnan(lhs), std::isnan(rhs));
    }
    return CompareScalar(lhs, rhs);
}

template <class T>
T Load(const TColumn& col, int32_t row) {
    T value{};
    std::memcpy(&value, col.Data + static_cast<int64_t>(row) * sizeof(T), sizeof(T));
    return value;
}

int CompareSigned(const TColumn& left, int32_t leftRow,
    const TColumn& right, int32_t rightRow, int32_t width)
{
    switch (width) {
        case 1:
            return CompareScalar(Load<int8_t>(left, leftRow), Load<int8_t>(right, rightRow));
        case 2:
            return CompareScalar(Load<int16_t>(left, leftRow), Load<int16_t>(right, rightRow));
        case 4:
            return CompareScalar(Load<int32_t>(left, leftRow), Load<int32_t>(right, rightRow));
        case 8:
            return CompareScalar(Load<int64_t>(left, leftRow), Load<int64_t>(right, rightRow));
        case 16: {
            const auto lhs = Load<qdb_bin_int>(left, leftRow);
            const auto rhs = Load<qdb_bin_int>(right, rightRow);
            if (qdb_decimal_lt(lhs, rhs)) {
                return -1;
            }
            if (qdb_decimal_gt(lhs, rhs)) {
                return 1;
            }
            return 0;
        }
    }
    throw std::logic_error("sort: unsupported signed key width " + std::to_string(width));
}

int CompareUnsigned(const TColumn& left, int32_t leftRow,
    const TColumn& right, int32_t rightRow, int32_t width)
{
    switch (width) {
        case 1:
            return CompareScalar(Load<uint8_t>(left, leftRow), Load<uint8_t>(right, rightRow));
        case 2:
            return CompareScalar(Load<uint16_t>(left, leftRow), Load<uint16_t>(right, rightRow));
        case 4:
            return CompareScalar(Load<uint32_t>(left, leftRow), Load<uint32_t>(right, rightRow));
        case 8:
            return CompareScalar(Load<uint64_t>(left, leftRow), Load<uint64_t>(right, rightRow));
    }
    throw std::logic_error("sort: unsupported unsigned key width " + std::to_string(width));
}

// Dates, timestamps, intervals and decimals compare as the signed integers they are stored as.
int CompareValues(const TColumn& left, int32_t leftRow,
    const TColumn& right, int32_t rightRow,
    const TValueType& value)
{
    switch (value.Kind) {
        case EValueKind::Signed:
        case EValueKind::Date:
        case EValueKind::Timestamp:
        case EValueKind::Interval:
        case EValueKind::Decimal:
            return CompareSigned(left, leftRow, right, rightRow, value.Width);
        case EValueKind::Unsigned:
            return CompareUnsigned(left, leftRow, right, rightRow, value.Width);
        case EValueKind::Float:
            if (value.Width == sizeof(float)) {
                return CompareFloat(Load<float>(left, leftRow), Load<float>(right, rightRow));
            }
            return CompareFloat(Load<double>(left, leftRow), Load<double>(right, rightRow));
        case EValueKind::Bool:
            return CompareScalar(BoolAt(left, leftRow), BoolAt(right, rightRow));
        case EValueKind::String:
            return StringAt(left, leftRow).compare(StringAt(right, rightRow));
        case EValueKind::DictString:
            // Dictionary codes are not ordered: they are decoded before a sort.
            break;
    }
    throw std::logic_error("sort: unsupported key kind");
}

bool LessByKey(const TRowStore& store, TRowId leftId, TRowId rightId,
    const TSortKey& key, const TSortColumnRef& keyColumn)
{
    const auto& leftBatch = store.Batch(BatchIndex(leftId));
    const auto& rightBatch = store.Batch(BatchIndex(rightId));
    const auto& leftColumn = leftBatch.Columns[keyColumn.Index];
    const auto& rightColumn = rightBatch.Columns[keyColumn.Index];
    const int32_t leftRow = RowIndex(leftId);
    const int32_t rightRow = RowIndex(rightId);

    const bool leftValid = SourceValid(leftColumn, leftRow);
    const bool rightValid = SourceValid(rightColumn, rightRow);
    if (!leftValid || !rightValid) {
        if (leftValid == rightValid) {
            return false;
        }
        return EffectiveSortNulls(key.Direction, key.Nulls) == ESortNulls::First ? !leftValid : leftValid;
    }

    int cmp = CompareValues(leftColumn, leftRow, rightColumn, rightRow, keyColumn.Value);
    if (key.Direction == ESortDirection::Desc) {
        cmp = -cmp;
    }
    return cmp < 0;
}

bool EqualByKey(const TRowStore& store, TRowId leftId, TRowId rightId,
    const TSortColumnRef& keyColumn)
{
    const auto& leftBatch = store.Batch(BatchIndex(leftId));
    const auto& rightBatch = store.Batch(BatchIndex(rightId));
    const auto& leftColumn = leftBatch.Columns[keyColumn.Index];
    const auto& rightColumn = rightBatch.Columns[keyColumn.Index];
    const int32_t leftRow = RowIndex(leftId);
    const int32_t rightRow = RowIndex(rightId);

    const bool leftValid = SourceValid(leftColumn, leftRow);
    const bool rightValid = SourceValid(rightColumn, rightRow);
    if (leftValid != rightValid) {
        return false;
    }
    if (!leftValid) {
        return true;
    }
    return CompareValues(leftColumn, leftRow, rightColumn, rightRow, keyColumn.Value) == 0;
}

bool SortRowsLess(const TRowStore& store, const std::vector<TSortKey>& keys,
    const std::vector<TSortColumnRef>& keyColumns, TRowId leftId, TRowId rightId)
{
    for (size_t i = 0; i < keys.size(); ++i) {
        if (LessByKey(store, leftId, rightId, keys[i], keyColumns[i])) {
            return true;
        }
        if (!EqualByKey(store, leftId, rightId, keyColumns[i])) {
            return false;
        }
    }
    return false;
}

void GatherColumn(const TRowStore& store, const std::vector<TRowId>& rowIds,
    int32_t srcColIdx, const TValueLayout& layout, TGatheredColumn& out)
{
    const size_t n = rowIds.size();
    const bool isBool = layout.Bitmap;
    const bool isString = layout.IsString();
    const size_t width = static_cast<size_t>(layout.Width);

    out.Data.clear();
    out.Offsets.clear();
    out.Mask.assign((n + 7) / 8, 0xff);
    bool anyNull = false;

    auto markNull = [&](size_t j) {
        ClearBit(out.Mask, j);
        anyNull = true;
    };

    if (isString) {
        out.Offsets.resize(n + 1);
        out.Offsets[0] = 0;
        for (size_t j = 0; j < n; ++j) {
            const TRowId id = rowIds[j];
            const TColumn& col = store.Column(id, srcColIdx);
            const int32_t row = RowIndex(id);
            int64_t len = 0;
            if (!SourceValid(col, row)) {
                markNull(j);
            } else {
                len = OffsetAt(col, row + 1) - OffsetAt(col, row);
            }
            out.Offsets[j + 1] = out.Offsets[j] + len;
        }
        out.Data.resize(static_cast<size_t>(out.Offsets[n]));
        for (size_t j = 0; j < n; ++j) {
            const TRowId id = rowIds[j];
            const TColumn& col = store.Column(id, srcColIdx);
            const int32_t row = RowIndex(id);
            if (!SourceValid(col, row)) {
                continue;
            }
            const int64_t begin = OffsetAt(col, row);
            const int64_t len = OffsetAt(col, row + 1) - begin;
            if (len > 0) {
                std::memcpy(out.Data.data() + out.Offsets[j], col.Data + begin, len);
            }
        }
        out.Column = TColumn{
            .Data = out.Data.data(),
            .Mask = anyNull ? out.Mask.data() : nullptr,
            .Offsets = out.Offsets.data(),
            .OffsetWidth = 8,
        };
    } else if (isBool) {
        out.Data.assign((n + 7) / 8, 0);
        for (size_t j = 0; j < n; ++j) {
            const TRowId id = rowIds[j];
            const TColumn& col = store.Column(id, srcColIdx);
            const int32_t row = RowIndex(id);
            if (!SourceValid(col, row)) {
                markNull(j);
                continue;
            }
            if (BoolAt(col, row)) {
                out.Data[j / 8] |= char(uint8_t(1) << (j % 8));
            }
        }
        out.Column = TColumn{
            .Data = out.Data.data(),
            .DataBitOffset = 0,
            .Mask = anyNull ? out.Mask.data() : nullptr,
        };
    } else {
        out.Data.assign(n * width, 0);
        for (size_t j = 0; j < n; ++j) {
            const TRowId id = rowIds[j];
            const TColumn& col = store.Column(id, srcColIdx);
            const int32_t row = RowIndex(id);
            if (!SourceValid(col, row)) {
                markNull(j);
                continue;
            }
            std::memcpy(out.Data.data() + j * width, col.Data + static_cast<int64_t>(row) * width, width);
        }
        out.Column = TColumn{
            .Data = out.Data.data(),
            .Mask = anyNull ? out.Mask.data() : nullptr,
        };
    }

    if (!anyNull) {
        out.Mask.clear();
    }
}

} // namespace

TMergeProcessor::TMergeProcessor(
    std::vector<TValueLayout> outputLayouts,
    std::vector<TSortKey> keys,
    std::vector<TSortColumnRef> keyColumns,
    size_t runCount,
    int64_t batchRows)
    : OutputLayouts_(std::move(outputLayouts))
    , Keys_(std::move(keys))
    , KeyColumns_(std::move(keyColumns))
    , BatchRows_(batchRows)
    , Runs_(runCount)
{}

void TMergeProcessor::Add(TRowSet& rowSet, size_t run)
{
    if (Materialized_) {
        throw std::logic_error("merge processor is already finished");
    }
    const int32_t batchIdx = Store_.PushBatch(rowSet);
    const TRowSet& batch = Store_.Batch(batchIdx);
    for (int32_t row = 0; row < batch.RowCount; ++row) {
        if (RowSelected(batch, row)) {
            Runs_[run].push_back(MakeRowId(batchIdx, row));
        }
    }
    rowSet = {};
}

void TMergeProcessor::Finish()
{
    if (Materialized_) {
        return;
    }

    // TODO(browser-path): this k-way merge runs the sort comparator
    // (SortRowsLess) and the output gather (GatherColumn) in C++. Like the window
    // operator, it should move to a generated oz kernel - any C++ compute on the
    // data path complicates the JIT/browser (WASM) execution path, which runs the
    // oz kernels. Remove this C++ fallback once a merge kernel exists.
    size_t total = 0;
    for (const auto& run : Runs_) {
        total += run.size();
    }
    Merged_.reserve(total);

    // Min-heap over the current head of each run. std::priority_queue is a
    // max-heap, so the comparator returns true when `a` should sit below `b`,
    // i.e. when a's key is greater than b's (b < a).
    using THead = std::pair<TRowId, size_t>;
    auto worse = [&](const THead& a, const THead& b) {
        return SortRowsLess(Store_, Keys_, KeyColumns_, b.first, a.first);
    };
    std::priority_queue<THead, std::vector<THead>, decltype(worse)> heap(worse);

    std::vector<size_t> pos(Runs_.size(), 0);
    for (size_t i = 0; i < Runs_.size(); ++i) {
        if (!Runs_[i].empty()) {
            heap.push({Runs_[i][0], i});
            pos[i] = 1;
        }
    }
    while (!heap.empty()) {
        const THead top = heap.top();
        heap.pop();
        Merged_.push_back(top.first);
        const size_t run = top.second;
        if (pos[run] < Runs_[run].size()) {
            heap.push({Runs_[run][pos[run]], run});
            ++pos[run];
        }
    }

    Materialized_ = true;
}

bool TMergeProcessor::Next(TRowSet& rowSet)
{
    Finish();
    if (Cursor_ >= Merged_.size()) {
        return false;
    }

    const size_t n = std::min<size_t>(
        static_cast<size_t>(BatchRows_), Merged_.size() - Cursor_);
    const std::vector<TRowId> slice(
        Merged_.begin() + Cursor_, Merged_.begin() + Cursor_ + n);

    auto* data = new TSortedRowSetData;
    data->Gathered.resize(OutputLayouts_.size());
    data->Columns.resize(OutputLayouts_.size());
    for (size_t c = 0; c < OutputLayouts_.size(); ++c) {
        GatherColumn(Store_, slice, static_cast<int32_t>(c),
            OutputLayouts_[c], data->Gathered[c]);
        data->Columns[c] = data->Gathered[c].Column;
    }

    rowSet = TRowSet{
        .ColumnCount = static_cast<int64_t>(data->Columns.size()),
        .RowCount = static_cast<int64_t>(n),
        .Columns = data->Columns.data(),
        .Selection = nullptr,
        .Destroy = DestroySortedRowSet,
        .Private = data,
        .RefCount = 1,
    };
    Cursor_ += n;
    return true;
}

TLimitProcessor::TLimitProcessor(int64_t limit, int64_t offset)
    : Limit_(limit)
    , Offset_(offset)
{}

bool TLimitProcessor::Finished() const
{
    if (Limit_ <= 0 || Emitted_ >= Limit_) {
        return true;
    }
    return false;
}

bool TLimitProcessor::Process(TRowSet& input, TRowSet& rowSet)
{
    if (Finished()) {
        Release(&input);
        return false;
    }

    auto* data = new TLimitRowSetData;
    data->Input = input;
    data->Selection.assign(static_cast<size_t>(input.RowCount), uint8_t{0});

    bool any = false;
    for (int32_t row = 0; row < input.RowCount && Emitted_ < Limit_; ++row) {
        if (!RowSelected(input, row)) {
            continue;
        }
        if (Skipped_ < Offset_) {
            ++Skipped_;
            continue;
        }
        data->Selection[row] = 1;
        ++Emitted_;
        any = true;
    }

    if (!any) {
        Release(&data->Input);
        delete data;
        return false;
    }

    rowSet = TRowSet{
        .ColumnCount = input.ColumnCount,
        .RowCount = input.RowCount,
        .Columns = input.Columns,
        .Selection = data->Selection.data(),
        .Destroy = DestroyLimitRowSet,
        .Private = data,
        .RefCount = 1,
    };
    return true;
}

} // namespace NQdb
