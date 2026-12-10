#pragma once

#include <gtest/gtest.h>
#include <qumir/error.h>

#include <expected>
#include <stdexcept>
#include <string>
#include <type_traits>
#include <utility>

namespace NQdb {

// An assertion result that carries the error message of a failed `result`.
template <class T>
::testing::AssertionResult Succeeded(const std::expected<T, NQumir::TError>& result)
{
    if (result) {
        return ::testing::AssertionSuccess();
    }
    return ::testing::AssertionFailure() << result.error().what();
}

// The message of a failed `result`, empty when it succeeded.
template <class T>
std::string ErrorOf(const std::expected<T, NQumir::TError>& result)
{
    return result ? std::string() : std::string(result.error().what());
}

// The value of `result`; a failure throws with its message, which gtest reports.
template <class T>
T Unwrap(std::expected<T, NQumir::TError> result)
{
    if (!result) {
        throw std::runtime_error(result.error().what());
    }
    if constexpr (!std::is_void_v<T>) {
        return std::move(*result);
    }
}

} // namespace NQdb
