#pragma once

#include <qdb/io/io_fwd.h>

#include <cstdint>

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

} // namespace NQdb
