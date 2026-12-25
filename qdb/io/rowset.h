#pragma once

#include <qdb/io/io_fwd.h>

#include <cstdint>

namespace NQdb {

// The entries of a dictionary-encoded string column of one batch. A scan copies
// the dictionary of a Parquet column chunk once and shares it with its batches.
struct TStringDictionary {
    int64_t Size; // entries, at least 1: a code of any row is in bounds
    const int64_t* Offsets; // Size + 1 offsets into Data, from 0
    const uint8_t* Data;
    // qdb_string_hash_bytes of each entry; null when the column is not interned.
    const uint64_t* Hashes;
    // The code of each entry in the query's TStringCodes, which equal strings share; null
    // when the column is not interned.
    const int32_t* Codes;
};

struct TColumn {
    // Fixed-width values and bits cover every row: a null's value is unspecified but readable.
    char* Data;
    int32_t DataBitOffset = 0; // bit offset for bitmap-backed columns (bool)
    const uint8_t* Mask; // Arrow null bitmap; nullptr if all valid
    int32_t MaskBitOffset = 0;
    // Raw offsets for variable-length types; null for fixed-width. Row r of a string is at
    // Data + Offsets[r] - Offsets[0]. A batch that crosses a task boundary has Offsets[0] == 0,
    // so host code reads Data + Offsets[r]; only a kernel's window inside a batch starts past 0.
    void* Offsets;
    uint8_t OffsetWidth; // 4 for STRING, 8 for LARGE_STRING, 0 otherwise
    // The dictionary of a DictString column, whose Data holds an int32 code per row (0 for
    // a NULL row); null in any other column, as a pipeline's output keeps the batch of a
    // column that has one.
    const TStringDictionary* Dictionary = nullptr;
};

// The counts lead, so a scheduler lane slot can tag a non-row-set item by a negative
// ColumnCount, read through the common initial sequence.
struct TRowSet {
    int64_t ColumnCount;
    int64_t RowCount;
    TColumn* Columns;
    // nullptr = all rows selected; Selection[i]==0 skips row i. A skipped row's
    // fixed-width slot and mask bit hold undefined bits, its string is empty, and
    // no hash or key comparison reads it.
    uint8_t* Selection;
    // nullptr = not precomputed; otherwise Hash[i] is a shuffle-consistent
    // rh_hash of row i's key for every selected row. The slot of an unselected
    // row holds no hash and must not be read.
    uint64_t* Hash;

    void (*Destroy)(TRowSet*);
    void* Private;
    int64_t RefCount;
};

// Mirrored by TColumn and TRowSet in qumirdb.oz, ColumnType and RowSetType in qumirdb.cpp
// and the exported browser layout.
static_assert(sizeof(TColumn) == 56);
static_assert(sizeof(TStringDictionary) == 40);
static_assert(sizeof(TRowSet) == 64);

inline void Retain(TRowSet* rs) {
    ++rs->RefCount;
}

inline void Release(TRowSet* rs) {
    if (--rs->RefCount == 0 && rs->Destroy) {
        rs->Destroy(rs);
    }
}

} // namespace NQdb
