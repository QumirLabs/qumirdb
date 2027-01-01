#pragma once

#include <cassert>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <type_traits>
#include <variant>
#include <vector>

namespace NQdb {

// A type that goes as its bytes, and a vector of it by one copy: an integer, or a type
// without padding whose every value is valid, declared so where it is sent.
template <class T>
inline constexpr bool IsPlainBytes = std::is_integral_v<T> && !std::is_same_v<T, bool>;

// A record exposes `void Fields(this auto& self, auto& v)` that calls
// v(self.Member) for each member in order; the same function drives writing
// and reading. Integers are little-endian; sizes and counts are u32.
// TODO: no versioning or compatibility checks yet.
//
// Without a buffer the writer counts the bytes, with one it fills it.
class TBinaryWriter {
public:
    explicit TBinaryWriter(char* out = nullptr)
        : Out_(out)
    {}

    size_t Size() const
    {
        return Size_;
    }

    template <class T>
    void operator()(const T& value)
    {
        if constexpr (std::is_same_v<T, bool> || std::is_enum_v<T>) {
            (*this)(static_cast<uint8_t>(value));
        } else if constexpr (IsPlainBytes<T>) {
            Bytes(&value, 1);
        } else {
            WriteComposite(value);
        }
    }

private:
    template <class T>
    void Bytes(const T* values, size_t count)
    {
        static_assert(std::has_unique_object_representations_v<T>);
        if (Out_ && count != 0) {
            std::memcpy(Out_ + Size_, values, count * sizeof(T));
        }
        Size_ += count * sizeof(T);
    }

    void WriteComposite(const std::string& value)
    {
        (*this)(static_cast<uint32_t>(value.size()));
        Bytes(value.data(), value.size());
    }

    template <class T>
    void WriteComposite(const std::vector<T>& values)
    {
        (*this)(static_cast<uint32_t>(values.size()));
        if constexpr (IsPlainBytes<T>) {
            Bytes(values.data(), values.size());
        } else {
            for (const auto& value : values) {
                (*this)(value);
            }
        }
    }

    template <class T>
    void WriteComposite(const std::optional<T>& value)
    {
        (*this)(value.has_value());
        if (value) {
            (*this)(*value);
        }
    }

    template <class... Ts>
    void WriteComposite(const std::variant<Ts...>& value)
    {
        (*this)(static_cast<uint8_t>(value.index()));
        std::visit([this](const auto& alternative) { (*this)(alternative); }, value);
    }

    template <class T>
    void WriteComposite(const T& record)
    {
        record.Fields(*this);
    }

    char* Out_;
    size_t Size_ = 0;
};

// Refuses malformed input with a std::runtime_error that names it, "invalid <what>: truncated".
class TBinaryReader {
public:
    TBinaryReader(std::string_view bytes, std::string_view what)
        : Bytes_(bytes)
        , What_(what)
    {}

    void Finish() const
    {
        if (!Bytes_.empty()) {
            Invalid("trailing bytes");
        }
    }

    template <class T>
    void operator()(T& value)
    {
        if constexpr (std::is_same_v<T, bool>) {
            const auto byte = Read<uint8_t>();
            if (byte > 1) {
                Invalid("a flag is neither 0 nor 1");
            }
            value = byte != 0;
        } else if constexpr (std::is_enum_v<T>) {
            value = static_cast<T>(Read<uint8_t>());
        } else if constexpr (IsPlainBytes<T>) {
            std::memcpy(&value, Bytes(sizeof(T)).data(), sizeof(T));
        } else {
            ReadComposite(value);
        }
    }

private:
    [[noreturn]] void Invalid(std::string_view reason) const
    {
        throw std::runtime_error("invalid " + std::string(What_) + ": " + std::string(reason));
    }

    std::string_view Bytes(size_t size)
    {
        if (size > Bytes_.size()) {
            Invalid("truncated");
        }
        const auto bytes = Bytes_.substr(0, size);
        Bytes_.remove_prefix(size);
        return bytes;
    }

    template <class T>
    T Read()
    {
        T value;
        (*this)(value);
        return value;
    }

    void ReadComposite(std::string& value)
    {
        value = Bytes(Read<uint32_t>());
    }

    template <class T>
    void ReadComposite(std::vector<T>& values)
    {
        const auto count = Read<uint32_t>();
        values.clear();
        if constexpr (IsPlainBytes<T>) {
            const auto bytes = Bytes(count * sizeof(T));
            values.resize(count);
            bytes.copy(reinterpret_cast<char*>(values.data()), bytes.size());
        } else {
            // Grows with what is read, so a corrupt count allocates nothing.
            for (uint32_t i = 0; i < count; ++i) {
                (*this)(values.emplace_back());
            }
        }
    }

    template <class T>
    void ReadComposite(std::optional<T>& value)
    {
        value.reset();
        if (Read<bool>()) {
            (*this)(value.emplace());
        }
    }

    template <class... Ts>
    void ReadComposite(std::variant<Ts...>& value)
    {
        EmplaceAlternative<0>(value, Read<uint8_t>());
        std::visit([this](auto& alternative) { (*this)(alternative); }, value);
    }

    template <size_t I, class... Ts>
    void EmplaceAlternative(std::variant<Ts...>& value, size_t index)
    {
        if constexpr (I < sizeof...(Ts)) {
            if (index == I) {
                value.template emplace<I>();
            } else {
                EmplaceAlternative<I + 1>(value, index);
            }
        } else {
            Invalid("unknown variant tag");
        }
    }

    template <class T>
    void ReadComposite(T& record)
    {
        record.Fields(*this);
    }

    std::string_view Bytes_;
    std::string_view What_;
};

template <class T>
size_t BinarySize(const T& value)
{
    TBinaryWriter writer;
    writer(value);
    return writer.Size();
}

// Fills `out`, which has the BinarySize of `value`.
template <class T>
void WriteBinary(const T& value, std::span<char> out)
{
    TBinaryWriter writer(out.data());
    writer(value);
    assert(writer.Size() == out.size());
}

template <class T>
std::string ToBinary(const T& value)
{
    std::string bytes(BinarySize(value), '\0');
    WriteBinary(value, bytes);
    return bytes;
}

// The value that takes all of `bytes`; `what` names it in the errors.
template <class T>
T ReadBinary(std::string_view bytes, std::string_view what)
{
    TBinaryReader reader(bytes, what);
    T value;
    reader(value);
    reader.Finish();
    return value;
}

} // namespace NQdb
