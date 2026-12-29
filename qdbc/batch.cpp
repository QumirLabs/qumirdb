#include <qdbc/batch.h>

#include <stdexcept>
#include <type_traits>

namespace NQdb {
namespace NClient {

namespace {

// Whether T is the storage type of `type`, as TColumn::Values lists them.
template <class T>
bool IsStorageOf(EType type) {
    if constexpr (std::is_same_v<T, int8_t>) {
        return type == EType::Int8;
    } else if constexpr (std::is_same_v<T, int16_t>) {
        return type == EType::Int16;
    } else if constexpr (std::is_same_v<T, int32_t>) {
        return type == EType::Int32 || type == EType::Date;
    } else if constexpr (std::is_same_v<T, int64_t>) {
        return type == EType::Int64 || type == EType::Decimal64 || type == EType::Timestamp
            || type == EType::Interval;
    } else if constexpr (std::is_same_v<T, __int128>) {
        return type == EType::Int128 || type == EType::Decimal128;
    } else if constexpr (std::is_same_v<T, uint8_t>) {
        return type == EType::UInt8 || type == EType::Bool;
    } else if constexpr (std::is_same_v<T, uint16_t>) {
        return type == EType::UInt16;
    } else if constexpr (std::is_same_v<T, uint32_t>) {
        return type == EType::UInt32;
    } else if constexpr (std::is_same_v<T, uint64_t>) {
        return type == EType::UInt64;
    } else if constexpr (std::is_same_v<T, unsigned __int128>) {
        return type == EType::UInt128;
    } else if constexpr (std::is_same_v<T, float>) {
        return type == EType::Float32;
    } else {
        static_assert(std::is_same_v<T, double>);
        return type == EType::Float64;
    }
}

} // namespace

const TColumnInfo& TColumn::Info() const {
    return *Info_;
}

size_t TColumn::Size() const {
    return Size_;
}

bool TColumn::IsNull(size_t row) const {
    return !Nulls_.empty() && Nulls_[row] != 0;
}

template <class T>
std::span<const T> TColumn::Values() const {
    if (!IsStorageOf<T>(Info_->Type.Type)) {
        throw std::logic_error("TColumn::Values: the wrong storage type for column '" + Info_->Name + "'");
    }
    return std::span<const T>(reinterpret_cast<const T*>(Values_.data()), Size_);
}

template std::span<const int8_t> TColumn::Values<int8_t>() const;
template std::span<const int16_t> TColumn::Values<int16_t>() const;
template std::span<const int32_t> TColumn::Values<int32_t>() const;
template std::span<const int64_t> TColumn::Values<int64_t>() const;
template std::span<const __int128> TColumn::Values<__int128>() const;
template std::span<const uint8_t> TColumn::Values<uint8_t>() const;
template std::span<const uint16_t> TColumn::Values<uint16_t>() const;
template std::span<const uint32_t> TColumn::Values<uint32_t>() const;
template std::span<const uint64_t> TColumn::Values<uint64_t>() const;
template std::span<const unsigned __int128> TColumn::Values<unsigned __int128>() const;
template std::span<const float> TColumn::Values<float>() const;
template std::span<const double> TColumn::Values<double>() const;

std::string_view TColumn::String(size_t row) const {
    if (Info_->Type.Type != EType::String && Info_->Type.Type != EType::Unknown) {
        throw std::logic_error("TColumn::String: column '" + Info_->Name + "' does not hold text");
    }
    return std::string_view(Chars_).substr(Offsets_[row], Offsets_[row + 1] - Offsets_[row]);
}

size_t TBatch::RowCount() const {
    return RowCount_;
}

std::span<const TColumn> TBatch::Columns() const {
    return Columns_;
}

const TColumn& TBatch::Column(size_t index) const {
    return Columns_.at(index);
}

} // namespace NClient
} // namespace NQdb
