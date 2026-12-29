#pragma once

#include <qdbc/batch.h>

#include <cstdint>
#include <expected>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace NQdb {
namespace NClient {

// Reads the `rows` events of one answer, a batch per event.
class TBatchReader {
public:
    // CSV rows of `columns` as qdbd's TCsvSink writes them; the first event begins with the header
    // line. `columns` must not be empty.
    static TBatchReader Csv(std::vector<TColumnInfo> columns);
    // The plan text of an answer without execution: one String column "plan", a row per line.
    static TBatchReader Plan();

    std::vector<TColumnInfo> Columns() const;

    // The batch of the text of one `rows` event; an error names the row and the column.
    std::expected<TBatch, std::string> Read(std::string_view text);

private:
    TBatchReader(std::vector<TColumnInfo> columns, bool csv);

    TBatch NewBatch() const;
    std::expected<void, std::string> ReadCsv(std::string_view text, TBatch& batch);
    static void ReadLines(std::string_view text, TBatch& batch);
    std::string Where(const TBatch& batch, size_t column) const;

    std::vector<std::shared_ptr<const TColumnInfo>> Columns_;
    bool Csv_ = true;
    // The column names the first CSV event begins with, until it has come.
    std::optional<std::string> Header_;
    // The rows of the earlier events, so that an error names the row in the whole answer.
    uint64_t RowsBefore_ = 0;
};

} // namespace NClient
} // namespace NQdb
