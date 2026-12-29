#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace NQdb {
namespace NClient {

// The value kinds of an answer's columns, as qdbd's CSV sink formats them (TValueType).
enum class EType : uint8_t {
    Bool,
    Int8,
    Int16,
    Int32,
    Int64,
    Int128,
    UInt8,
    UInt16,
    UInt32,
    UInt64,
    UInt128,
    Float32,
    Float64,
    // The unscaled value; TColumnType::Scale digits after the point.
    Decimal64,
    Decimal128,
    // Days since 1970-01-01.
    Date,
    // Microseconds since 1970-01-01T00:00:00Z.
    Timestamp,
    // Microseconds.
    Interval,
    String,
    // A value the server prints as "?"; the column keeps its text.
    Unknown,
};

struct TColumnType {
    EType Type = EType::Int64;
    int32_t Scale = 0;
    bool Nullable = false;
};

struct TColumnInfo {
    std::string Name;
    TColumnType Type;
};

class TBatchReader;

// One column of a batch. A NULL row holds 0 in a fixed-width column and "" in a string column.
class TColumn {
public:
    const TColumnInfo& Info() const;
    size_t Size() const;
    bool IsNull(size_t row) const;

    // The values at their storage width: int8_t..int64_t, __int128, uint8_t..uint64_t,
    // unsigned __int128, float, double; uint8_t 0/1 for Bool; int32_t for Date; int64_t for
    // Decimal64, Timestamp and Interval; __int128 for Decimal128. Another T is a std::logic_error.
    template <class T>
    std::span<const T> Values() const;

    // String and Unknown columns; another column is a std::logic_error.
    std::string_view String(size_t row) const;

private:
    friend class TBatchReader;

    std::shared_ptr<const TColumnInfo> Info_;
    size_t Size_ = 0;
    std::vector<std::byte> Values_;
    // Empty when no row is NULL; else one byte per row, 1 for NULL.
    std::vector<uint8_t> Nulls_;
    // Of String and Unknown columns: row i is Chars_[Offsets_[i], Offsets_[i + 1]).
    std::vector<uint64_t> Offsets_;
    std::string Chars_;
};

// The rows of one part of the answer. Owns its memory; may move to any thread.
class TBatch {
public:
    size_t RowCount() const;
    std::span<const TColumn> Columns() const;
    // A std::out_of_range past the last column.
    const TColumn& Column(size_t index) const;

private:
    friend class TBatchReader;

    std::vector<TColumn> Columns_;
    size_t RowCount_ = 0;
};

} // namespace NClient
} // namespace NQdb
