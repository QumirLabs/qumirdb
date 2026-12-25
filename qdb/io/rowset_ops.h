#pragma once

#include <qdb/io/rowset.h>

#include <cstdint>
#include <span>

namespace NQdb {

// Bitmap: bit-packed bool column (Width must be 0). Otherwise Width is 1, 2, 4, 8
// or 16 (unlike NKernel::FixedValueWidth, bool is not 1). Strings are found by Offsets.
// Dictionary: Width 4 codes into the column's TStringDictionary, which stays in the process.
struct TValueLayout {
    int32_t Width = 0;
    bool Bitmap = false;
    bool Dictionary = false;

    bool IsString() const
    {
        return !Bitmap && Width == 0;
    }

    void Fields(this auto& self, auto& v)
    {
        v(self.Width);
        v(self.Bitmap);
        v(self.Dictionary);
    }
};

// Moves the rows with Selection[i] != 0 down in place (values, validity, strings,
// Hash), sets RowCount to the kept count and resets Selection, which is not owned.
// layouts has one entry per column; throws before any change if it is invalid.
// The caller must own all column buffers, including Mask (written despite const).
// Views over another row set's buffers must not be compacted. RefCount != 1 is
// only a cheap guard.
int64_t CompactRowSet(TRowSet& rowSet, std::span<const TValueLayout> layouts);

} // namespace NQdb
