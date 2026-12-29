#include <qdbc/batch.h>

#include <utility>

namespace NQdb {
namespace NClient {

TBatch::TBatch(std::shared_ptr<const NQdb::TSchema> schema)
    : Schema_(std::move(schema))
{}

const NQdb::TRowSet& TBatch::RowSet() const {
    return RowSet_;
}

const NQdb::TSchema& TBatch::Schema() const {
    return *Schema_;
}

} // namespace NClient
} // namespace NQdb
