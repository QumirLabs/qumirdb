#pragma once

#include <qdbc/batch.h>

#include <qdb/io/schema.h>
#include <qdb/io/value_type.h>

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
    // CSV rows of the columns of `schema` (ParseSchema) as qdbd's TCsvSink writes them; the first
    // event begins with the header line.
    static TBatchReader Csv(std::shared_ptr<const NQdb::TSchema> schema);
    // The plan text of an answer without execution: one string column "plan", a row per line.
    static TBatchReader Plan();

    const std::shared_ptr<const NQdb::TSchema>& Schema() const;

    // The batch of the text of one `rows` event; an error names the row and the column.
    std::expected<TBatch, std::string> Read(std::string_view text);

private:
    TBatchReader(std::shared_ptr<const NQdb::TSchema> schema, bool csv);

    std::expected<void, std::string> ReadCsv(std::string_view text, TBatch& batch, size_t& rows,
        std::vector<bool>& nulls) const;
    static void ReadLines(std::string_view text, TBatch& batch, size_t& rows);
    std::string Where(size_t row, size_t column) const;

    std::shared_ptr<const NQdb::TSchema> Schema_;
    // ValueTypeOf of each column; nullopt for one that the sinks print as "?".
    std::vector<std::optional<NQdb::TValueType>> Values_;
    bool Csv_ = true;
    // The column names the first CSV event begins with, until it has come.
    std::optional<std::string> Header_;
    // The rows of the earlier events, so that an error names the row in the whole answer.
    uint64_t RowsBefore_ = 0;
};

} // namespace NClient
} // namespace NQdb
