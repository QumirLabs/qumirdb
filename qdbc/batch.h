#pragma once

#include <qdb/io/rowset.h>
#include <qdb/io/schema.h>

#include <cstdint>
#include <memory>
#include <vector>

namespace NQdb {
namespace NClient {

// The rows of one part of the answer in the engine's layout, which its sinks and host code read.
// Owns its buffers and shares the answer's schema; may move to any thread.
class TBatch {
public:
    TBatch(TBatch&& other) noexcept = default;
    TBatch& operator=(TBatch&& other) noexcept = default;
    TBatch(const TBatch&) = delete;
    TBatch& operator=(const TBatch&) = delete;

    // A column at the width of ValueTypeOf of its type, bools bit-packed, strings as int64
    // offsets from 0 into their chars. Mask is the Arrow validity bitmap, null when the batch has
    // no NULL in the column; a NULL holds 0 or "". A column without a value type, which the sinks
    // print as "?", holds no data.
    const NQdb::TRowSet& RowSet() const;
    // The columns with the server's types; the query and its batches share them.
    const NQdb::TSchema& Schema() const;

private:
    friend class TBatchReader;

    explicit TBatch(std::shared_ptr<const NQdb::TSchema> schema);

    struct TBuffers {
        std::vector<uint8_t> Data;
        std::vector<uint8_t> Mask;
        std::vector<int64_t> Offsets;
    };

    std::shared_ptr<const NQdb::TSchema> Schema_;
    std::vector<TBuffers> Buffers_;
    std::vector<NQdb::TColumn> Columns_;
    NQdb::TRowSet RowSet_{};
};

} // namespace NClient
} // namespace NQdb
