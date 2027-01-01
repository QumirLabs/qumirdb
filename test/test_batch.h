#pragma once

#include "test_types.h"
#include "test_util.h"

#include <qdb/io/rowset.h>
#include <qdb/plan/types/decimal.h>
#include <qdb/plan/types/nullable.h>

#include <gtest/gtest.h>
#include <qumir/parser/type.h>

#include <algorithm>
#include <cstdint>
#include <cstring>
#include <iterator>
#include <optional>
#include <string>
#include <tuple>
#include <type_traits>
#include <utility>
#include <vector>

namespace NQdb {

// A column of a test batch: its type and the values it owns.
struct TTestColumn {
    NQumir::NAst::TTypePtr Type;
    int64_t Rows = 0;
    std::vector<char> Data = {};
    int32_t DataBitOffset = 0;
    std::vector<char> Offsets = {}; // of a string
    uint8_t OffsetWidth = 0;
    std::vector<uint8_t> Mask = {};
    int32_t MaskBitOffset = 0;

    // Makes these rows NULL. Each keeps the value written for it, which nothing may read.
    // Row 0 is bit `offset` of the mask.
    TTestColumn Null(const std::vector<int64_t>& rows, int32_t offset = 0) &&
    {
        Type = MakeNullableType(TestTypes(), Type);
        Mask.assign((offset + Rows + 7) / 8, 0xff);
        MaskBitOffset = offset;
        for (const auto row : rows) {
            Mask[(offset + row) / 8] &= static_cast<uint8_t>(~(1u << ((offset + row) % 8)));
        }
        return std::move(*this);
    }
};

template <class T>
std::vector<char> ValueBytes(const std::vector<T>& values)
{
    const auto* data = reinterpret_cast<const char*>(values.data());
    return {data, data + values.size() * sizeof(T)};
}

inline TTestColumn I32(const std::vector<int32_t>& values)
{
    return {
        .Type = TestTypes().MakeInteger(NQumir::NAst::TIntegerType::I32),
        .Rows = std::ssize(values),
        .Data = ValueBytes(values),
    };
}

inline TTestColumn I64(const std::vector<int64_t>& values)
{
    return {
        .Type = TestTypes().MakeInteger(NQumir::NAst::TIntegerType::I64),
        .Rows = std::ssize(values),
        .Data = ValueBytes(values),
    };
}

inline TTestColumn F32(const std::vector<float>& values)
{
    return {
        .Type = TestTypes().MakeFloat(NQumir::NAst::TFloatType::F32),
        .Rows = std::ssize(values),
        .Data = ValueBytes(values),
    };
}

inline TTestColumn F64(const std::vector<double>& values)
{
    return {
        .Type = TestTypes().MakeFloat(NQumir::NAst::TFloatType::F64),
        .Rows = std::ssize(values),
        .Data = ValueBytes(values),
    };
}

// Unscaled values: Dec({15, 2}, {150}) holds 1.50. They are i64 up to 18 digits and i128 above.
template <class T = int64_t>
TTestColumn Dec(TDecimalSpec spec, const std::vector<T>& values)
{
    return {
        .Type = MakeDecimalType(TestTypes(), spec),
        .Rows = std::ssize(values),
        .Data = spec.Precision <= 18
            ? ValueBytes(std::vector<int64_t>(values.begin(), values.end()))
            : ValueBytes(std::vector<__int128>(values.begin(), values.end())),
    };
}

// Row 0 is bit `offset` of the first byte.
inline TTestColumn Bits(const std::vector<bool>& values, int32_t offset = 0)
{
    TTestColumn column{
        .Type = TestTypes().Make<NQumir::NAst::TBoolType>(),
        .Rows = std::ssize(values),
        .Data = std::vector<char>((offset + values.size() + 7) / 8),
        .DataBitOffset = offset,
    };
    for (size_t row = 0; row < values.size(); ++row) {
        column.Data[(offset + row) / 8] |= static_cast<char>(values[row] << ((offset + row) % 8));
    }
    return column;
}

// `first` is the first offset, which is not 0 in a slice of a larger buffer.
template <class TOffset = int64_t>
TTestColumn Str(const std::vector<std::string>& values, TOffset first = 0)
{
    TTestColumn column{.Type = TestTypes().Make<NQumir::NAst::TStringType>(), .Rows = std::ssize(values)};
    std::vector<TOffset> offsets = {first};
    for (const auto& value : values) {
        column.Data.insert(column.Data.end(), value.begin(), value.end());
        offsets.push_back(first + static_cast<TOffset>(column.Data.size()));
    }
    column.Offsets = ValueBytes(offsets);
    column.OffsetWidth = sizeof(TOffset);
    return column;
}

// f(0), f(1), ... f(count - 1).
template <class F>
auto Each(int64_t count, F f)
{
    std::vector<decltype(f(count))> values;
    for (int64_t i = 0; i < count; ++i) {
        values.push_back(f(i));
    }
    return values;
}

// `count` values from `start` on, `step` apart.
inline std::vector<int64_t> Range(int64_t start, int64_t count, int64_t step = 1)
{
    return Each(count, [&](int64_t i) {
        return start + i * step;
    });
}

// A batch that owns its columns, e.g. TBatch(I64({1, 2}), Str({"a", "b"})). It converts to a TRowSet
// that borrows them, so the batch outlives the run that reads it.
class TBatch {
public:
    template <class... TColumns>
    explicit TBatch(TColumns... columns)
        : Columns_{std::move(columns)...}
    {
    }

    explicit TBatch(std::vector<TTestColumn> columns)
        : Columns_(std::move(columns))
    {
    }

    // Keeps row i when selection[i] is not 0; an empty selection keeps all.
    TBatch Select(std::vector<uint8_t> selection) &&
    {
        Selection_ = std::move(selection);
        return std::move(*this);
    }

    operator TRowSet()
    {
        Views_.clear();
        for (auto& column : Columns_) {
            Views_.push_back(TColumn{
                .Data = column.Data.data(),
                .DataBitOffset = column.DataBitOffset,
                .Mask = column.Mask.empty() ? nullptr : column.Mask.data(),
                .MaskBitOffset = column.MaskBitOffset,
                .Offsets = column.Offsets.empty() ? nullptr : column.Offsets.data(),
                .OffsetWidth = column.OffsetWidth,
            });
        }
        return {
            .ColumnCount = std::ssize(Views_),
            .RowCount = Columns_.front().Rows,
            .Columns = Views_.data(),
            .Selection = Selection_.empty() ? nullptr : Selection_.data(),
            .RefCount = 1,
        };
    }

    // The batch for one run: when it is given back, it counts that in `released` and overwrites
    // its values, so a kernel that still reads them gives wrong rows.
    TRowSet Once(int& released)
    {
        Released_ = &released;
        TRowSet rows = *this;
        rows.Private = this;
        rows.Destroy = [](TRowSet* rowSet) {
            auto& batch = *static_cast<TBatch*>(rowSet->Private);
            ++*batch.Released_;
            for (auto& column : batch.Columns_) {
                std::ranges::fill(column.Data, '#');
            }
        };
        return rows;
    }

    std::vector<NQumir::NAst::TTypePtr> Types() const
    {
        std::vector<NQumir::NAst::TTypePtr> types;
        for (const auto& column : Columns_) {
            types.push_back(column.Type);
        }
        return types;
    }

    // The type of the rows with these column names.
    const NQumir::NAst::TStructType& Type(const std::vector<std::string>& names) const
    {
        std::vector<std::pair<std::string, NQumir::NAst::TTypePtr>> fields;
        for (size_t i = 0; i < names.size(); ++i) {
            fields.emplace_back(names[i], Columns_[i].Type);
        }
        return *TestTypes().MakeStruct(std::move(fields));
    }

private:
    std::vector<TTestColumn> Columns_;
    std::vector<TColumn> Views_;
    std::vector<uint8_t> Selection_;
    int* Released_ = nullptr;
};

inline std::vector<TRowSet> Lend(std::vector<TBatch>& batches)
{
    return {batches.begin(), batches.end()};
}

// The hashes that a key kernel gives to the rows. A row outside the selection has no hash and
// keeps NoHash.
inline constexpr uint64_t NoHash = 0x5a5a5a5a5a5a5a5aULL;

template <class THash>
std::vector<uint64_t> Hashes(const THash& hash, TRowSet batch)
{
    std::vector<uint64_t> hashes(batch.RowCount, NoHash);
    EXPECT_TRUE(hash(&batch, hashes.data()));
    return hashes;
}

// The value of a row, NULL as nullopt. T is std::string for a string and bool for a bit. A string is
// read like host code reads it, by its offset alone: the offsets of an output batch start at 0.
template <class T>
std::optional<T> ValueAt(const TColumn& column, int64_t row)
{
    if (!IsValid(column, row)) {
        return std::nullopt;
    }
    if constexpr (std::is_same_v<T, std::string>) {
        auto offset = [&](int64_t i) -> int64_t {
            return column.OffsetWidth == sizeof(int64_t)
                ? static_cast<const int64_t*>(column.Offsets)[i]
                : static_cast<const int32_t*>(column.Offsets)[i];
        };
        return std::string(column.Data + offset(row), offset(row + 1) - offset(row));
    } else if constexpr (std::is_same_v<T, bool>) {
        const int64_t bit = column.DataBitOffset + row;
        return ((column.Data[bit / 8] >> (bit % 8)) & 1) != 0;
    } else {
        T value; // the data of a wide column is aligned to 8 bytes only
        std::memcpy(&value, column.Data + row * sizeof(T), sizeof(T));
        return value;
    }
}

// Rows as tuples of cells, NULL as nullopt.
template <class... T>
using TRowsOf = std::vector<std::tuple<std::optional<T>...>>;

// The selected rows of a batch: all its columns, or the columns `from`. A column that the batch
// does not have reads as NULL.
template <class... T>
TRowsOf<T...> Rows(const TRowSet& batch, std::vector<int> from = {})
{
    if (from.empty()) {
        EXPECT_EQ(batch.ColumnCount, static_cast<int64_t>(sizeof...(T)));
        for (int column = 0; column < static_cast<int>(sizeof...(T)); ++column) {
            from.push_back(column);
        }
    }
    TRowsOf<T...> rows;
    for (int64_t row = 0; row < batch.RowCount; ++row) {
        if (!batch.Selection || batch.Selection[row]) {
            size_t next = 0;
            auto cell = [&]<class TCell>(std::type_identity<TCell>) {
                const int column = from[next++];
                return column < batch.ColumnCount ? ValueAt<TCell>(batch.Columns[column], row) : std::nullopt;
            };
            rows.push_back({cell(std::type_identity<T>{})...});
        }
    }
    return rows;
}

// The rows of each batch of a run; releases the batches.
template <class... T>
std::vector<TRowsOf<T...>> BatchRows(std::vector<TRowSet> batches, const std::vector<int>& from = {})
{
    std::vector<TRowsOf<T...>> rows;
    for (auto& batch : batches) {
        rows.push_back(Rows<T...>(batch, from));
        Release(&batch);
    }
    return rows;
}

// The rows of a run in their order; releases its batches.
template <class... T>
TRowsOf<T...> AllRows(std::vector<TRowSet> batches, const std::vector<int>& from = {})
{
    TRowsOf<T...> all;
    for (auto& rows : BatchRows<T...>(std::move(batches), from)) {
        std::ranges::move(rows, std::back_inserter(all));
    }
    return all;
}

// One column of a run, which holds no NULL; releases its batches.
template <class T>
std::vector<T> Values(std::vector<TRowSet> batches, int column)
{
    std::vector<T> values;
    for (const auto& [value] : AllRows<T>(std::move(batches), {column})) {
        values.push_back(value.value());
    }
    return values;
}

// The same rows, sorted.
template <class... T>
TRowsOf<T...> SortedRows(std::vector<TRowSet> batches, const std::vector<int>& from = {})
{
    auto rows = AllRows<T...>(std::move(batches), from);
    std::ranges::sort(rows);
    return rows;
}

} // namespace NQdb
