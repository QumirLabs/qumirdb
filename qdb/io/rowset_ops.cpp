#include "rowset_ops.h"

#include <qdb/io/io.h>

namespace NQdb {

void DestroyBatchWindows(TRowSet* batch) {
    delete static_cast<IBatchWindows*>(batch->Private);
}

} // namespace NQdb
