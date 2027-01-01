#include "serialization.h"

#include <qdb/io/io.h>

#include <bit>
#include <cassert>
#include <cstring>
#include <limits>
#include <memory>
#include <span>
#include <stdexcept>
#include <string_view>
#include <vector>

namespace NNet {
namespace NActors {
namespace {

using NQdb::TColumn;
using NQdb::TRowSet;
using NQdb::TValueLayout;
using NQdb::NRemote::TDataChunk;

static_assert(std::endian::native == std::endian::little, "the chunk layout on the wire is little-endian");

constexpr size_t MaxPayloadSize = std::numeric_limits<uint32_t>::max();

[[noreturn]] void Invalid(std::string_view reason) {
    throw std::runtime_error("invalid distributed message: " + std::string(reason));
}

size_t ByteSize(uint64_t count, size_t width) {
    if (width == 0 || count > MaxPayloadSize / width) {
        Invalid("buffer size overflow");
    }
    return static_cast<size_t>(count) * width;
}

size_t BitmapSize(uint64_t rows) {
    return ByteSize(rows / 8 + (rows % 8 != 0), 1);
}

void ValidateLayout(const TValueLayout& layout) {
    // Codes index a dictionary of this process: rows cross as dense strings (option A).
    if (layout.Dictionary) {
        Invalid("dictionary column on the wire");
    }
    if (layout.Bitmap) {
        if (layout.Width != 0) {
            Invalid("bitmap column must have width 0");
        }
    } else if (layout.Width != 0 && layout.Width != 1 && layout.Width != 2 &&
        layout.Width != 4 && layout.Width != 8 && layout.Width != 16)
    {
        Invalid("unsupported value width");
    }
}

// The wire carries only layouts, so a layout with Width 0 and no Bitmap is the one string rule.
bool IsStringLayout(const TValueLayout& layout) {
    return layout.Width == 0 && !layout.Bitmap;
}

// A chunk on the wire: a header, then each row set as a part: its header, one
// entry per column, then 16-byte aligned regions per column (values or string
// offsets and bytes, then the mask) and the hashes. The transport aligns the
// received blob to TDataChunk::PayloadAlignment, so the row sets point into it and share it.
constexpr size_t ChunkAlign = TDataChunk::PayloadAlignment;

size_t AlignUp(size_t value) {
    return (value + ChunkAlign - 1) & ~(ChunkAlign - 1);
}

struct TChunkHeader {
    uint64_t DstTaskId;
    uint64_t Seq;
    uint64_t Columns;
    uint64_t Parts;
};

struct TPartHeader {
    uint64_t Rows;
    uint64_t HasHash;
    uint64_t Segment;
};

struct TChunkColumn {
    uint8_t Width;
    uint8_t Bitmap;
    uint8_t HasMask;
    uint8_t OffsetWidth;
};

struct TChunkStorage {
    std::vector<TColumn> Columns;
    std::shared_ptr<void> Bytes;
};

uint64_t OffsetAt(const TColumn& column, uint64_t row) {
    int64_t value = 0;
    const auto* offsets = static_cast<const char*>(column.Offsets);
    if (column.OffsetWidth == 4) {
        int32_t offset;
        std::memcpy(&offset, offsets + row * 4, 4);
        value = offset;
    } else {
        std::memcpy(&value, offsets + row * 8, 8);
    }
    if (value < 0) {
        Invalid("negative string offset");
    }
    return static_cast<uint64_t>(value);
}

void PutOffset(char* offsets, uint64_t index, uint8_t width, uint64_t value) {
    if (width == 4) {
        const auto narrow = static_cast<uint32_t>(value);
        std::memcpy(offsets + index * 4, &narrow, 4);
    } else {
        std::memcpy(offsets + index * 8, &value, 8);
    }
}

uint64_t SelectedRows(const TRowSet& rowSet) {
    return NQdb::SelectedRows(static_cast<size_t>(rowSet.RowCount), rowSet.Selection);
}

// The bytes of the selected strings; checks the offsets the writer then trusts.
uint64_t StringBytes(const TColumn& column, const TRowSet& rowSet) {
    if (column.OffsetWidth != 4 && column.OffsetWidth != 8) {
        Invalid("unsupported string offset width");
    }
    const auto source = static_cast<uint64_t>(rowSet.RowCount);
    if (!column.Offsets) {
        if (source != 0) {
            Invalid("missing string offsets");
        }
        return 0;
    }
    uint64_t total = 0;
    uint64_t previous = OffsetAt(column, 0);
    for (uint64_t row = 0; row < source; ++row) {
        const uint64_t next = OffsetAt(column, row + 1);
        if (next < previous) {
            Invalid("decreasing string offsets");
        }
        if (!rowSet.Selection || rowSet.Selection[row]) {
            total += next - previous;
        }
        previous = next;
    }
    if (total != 0 && !column.Data) {
        Invalid("missing string data");
    }
    return total;
}

// The bytes of a part of `rows` rows whose string columns hold stringBytes(column)
// bytes: its header and column entries, then every region, 16-byte aligned.
template <class TStringBytes>
size_t PartLayoutSize(const TRowSet& rowSet, const TValueLayout* descriptor, uint64_t rows, TStringBytes&& stringBytes) {
    size_t size = AlignUp(sizeof(TPartHeader) + ByteSize(rowSet.ColumnCount, sizeof(TChunkColumn)));
    for (int64_t i = 0; i < rowSet.ColumnCount; ++i) {
        const auto& layout = descriptor[i];
        const auto& column = rowSet.Columns[i];
        if (layout.Bitmap) {
            size += AlignUp(BitmapSize(rows));
        } else if (IsStringLayout(layout)) {
            size = AlignUp(size + ByteSize(rows + 1, column.OffsetWidth == 8 ? 8 : 4));
            size += AlignUp(ByteSize(stringBytes(column), 1));
        } else {
            size += AlignUp(ByteSize(rows, layout.Width));
        }
        if (column.Mask) {
            size += AlignUp(BitmapSize(rows));
        }
        if (size > MaxPayloadSize) {
            Invalid("payload size overflow");
        }
    }
    if (rowSet.Hash) {
        size += AlignUp(ByteSize(rows, sizeof(uint64_t)));
    }
    if (size > MaxPayloadSize) {
        Invalid("payload size overflow");
    }
    return size;
}

size_t PartSize(const TRowSet& rowSet, const TValueLayout* descriptor) {
    if (rowSet.RowCount < 0 || rowSet.ColumnCount < 0) {
        Invalid("row set must have nonnegative dimensions");
    }
    if (rowSet.ColumnCount != 0 && (!rowSet.Columns || !descriptor)) {
        Invalid("missing columns or value layouts");
    }
    const uint64_t rows = SelectedRows(rowSet);
    for (int64_t i = 0; i < rowSet.ColumnCount; ++i) {
        const auto& layout = descriptor[i];
        const auto& column = rowSet.Columns[i];
        ValidateLayout(layout);
        if (column.Offsets && !IsStringLayout(layout)) {
            Invalid("string offsets do not match the value layout");
        }
        if (rows != 0 && !IsStringLayout(layout) && !column.Data) {
            Invalid(layout.Bitmap ? "missing bitmap" : "missing buffer");
        }
        // Checked here and not by the writer: the write may run on the loop of the socket, where it must not fail.
        if (rows != 0 && ((layout.Bitmap && column.DataBitOffset < 0) || (column.Mask && column.MaskBitOffset < 0))) {
            Invalid("negative bitmap offset");
        }
    }
    return PartLayoutSize(rowSet, descriptor, rows, [&](const TColumn& column) {
        return StringBytes(column, rowSet);
    });
}

size_t ChunkSize(const TDataChunk& message) {
    if (message.RowSets.empty()) {
        Invalid("a chunk carries no row sets");
    }
    if (!message.Segments.empty() && message.Segments.size() != message.RowSets.size()) {
        Invalid("a chunk has segments for some of its row sets");
    }
    size_t size = sizeof(TChunkHeader);
    for (const auto& rowSet : message.RowSets) {
        if (rowSet.ColumnCount != message.RowSets.front().ColumnCount) {
            Invalid("the row sets of a chunk have different column counts");
        }
        size += PartSize(rowSet, message.Descriptor);
        if (size > MaxPayloadSize) {
            Invalid("payload size overflow");
        }
    }
    return size;
}

void WriteBits(char* out, const void* source, int32_t bitOffset, const uint8_t* selection,
    uint64_t sourceRows, uint64_t rows)
{
    const size_t bytes = BitmapSize(rows);
    if (bytes == 0) {
        return;
    }
    auto* target = reinterpret_cast<uint8_t*>(out);
    const auto* bits = static_cast<const uint8_t*>(source);
    if (!selection && bitOffset % 8 == 0) {
        std::memcpy(target, bits + bitOffset / 8, bytes);
        if (rows % 8 != 0) {
            target[bytes - 1] &= (1u << (rows % 8)) - 1;
        }
        return;
    }
    std::memset(target, 0, bytes);
    uint64_t next = 0;
    for (uint64_t row = 0; row < sourceRows; ++row) {
        if (selection && !selection[row]) {
            continue;
        }
        const uint64_t bit = row + static_cast<uint32_t>(bitOffset);
        target[next / 8] |= ((bits[bit / 8] >> (bit % 8)) & 1) << (next % 8);
        ++next;
    }
}

// Writes the offsets from 0 at `pos` and the bytes in the next aligned region; returns their end.
size_t WriteStrings(char* out, size_t pos, const TColumn& column, const TRowSet& rowSet, uint64_t rows) {
    const uint8_t width = column.OffsetWidth;
    char* offsets = out + pos;
    const size_t bytesStart = AlignUp(pos + (rows + 1) * width);
    char* bytes = out + bytesStart;
    const auto source = static_cast<uint64_t>(rowSet.RowCount);
    if (source == 0) {
        PutOffset(offsets, 0, width, 0);
        return bytesStart;
    }
    if (!rowSet.Selection) {
        const uint64_t first = OffsetAt(column, 0);
        const uint64_t last = OffsetAt(column, source);
        if (first == 0) {
            std::memcpy(offsets, column.Offsets, (rows + 1) * width);
        } else {
            for (uint64_t row = 0; row <= rows; ++row) {
                PutOffset(offsets, row, width, OffsetAt(column, row) - first);
            }
        }
        if (last != first) {
            std::memcpy(bytes, column.Data + first, last - first);
        }
        return bytesStart + (last - first);
    }
    uint64_t next = 0;
    uint64_t total = 0;
    PutOffset(offsets, next++, width, 0);
    for (uint64_t row = 0; row < source; ++row) {
        if (!rowSet.Selection[row]) {
            continue;
        }
        const uint64_t begin = OffsetAt(column, row);
        const uint64_t end = OffsetAt(column, row + 1);
        if (end != begin) {
            std::memcpy(bytes + total, column.Data + begin, end - begin);
        }
        total += end - begin;
        PutOffset(offsets, next++, width, total);
    }
    return bytesStart + total;
}

void WriteValues(char* out, const TColumn& column, const TRowSet& rowSet, uint64_t rows, size_t width) {
    if (rows == 0) {
        return;
    }
    if (!rowSet.Selection) {
        std::memcpy(out, column.Data, rows * width);
        return;
    }
    size_t next = 0;
    for (int64_t row = 0; row < rowSet.RowCount; ++row) {
        if (rowSet.Selection[row]) {
            std::memcpy(out + next * width, column.Data + row * width, width);
            ++next;
        }
    }
}

// Writes the part at `base`, which PartSize has checked; returns its size.
size_t WritePart(char* base, const TRowSet& rowSet, uint32_t segment, const TValueLayout* descriptor) {
    const uint64_t rows = SelectedRows(rowSet);
    const auto source = static_cast<uint64_t>(rowSet.RowCount);
    const TPartHeader header{
        .Rows = rows,
        .HasHash = rowSet.Hash != nullptr,
        .Segment = segment,
    };
    std::memcpy(base, &header, sizeof(header));
    size_t pos = sizeof(header);
    for (int64_t i = 0; i < rowSet.ColumnCount; ++i) {
        const auto& layout = descriptor[i];
        const auto& column = rowSet.Columns[i];
        const TChunkColumn entry{
            .Width = static_cast<uint8_t>(layout.Width),
            .Bitmap = layout.Bitmap,
            .HasMask = column.Mask != nullptr,
            .OffsetWidth = IsStringLayout(layout) ? column.OffsetWidth : uint8_t{0},
        };
        std::memcpy(base + pos, &entry, sizeof(entry));
        pos += sizeof(entry);
    }
    // Padding is zeroed: the buffer may hold earlier messages' bytes.
    std::memset(base + pos, 0, AlignUp(pos) - pos);
    pos = AlignUp(pos);
    auto pad = [&](size_t end) {
        std::memset(base + end, 0, AlignUp(end) - end);
        pos = AlignUp(end);
    };
    for (int64_t i = 0; i < rowSet.ColumnCount; ++i) {
        const auto& layout = descriptor[i];
        const auto& column = rowSet.Columns[i];
        if (layout.Bitmap) {
            WriteBits(base + pos, column.Data, column.DataBitOffset, rowSet.Selection, source, rows);
            pad(pos + BitmapSize(rows));
        } else if (IsStringLayout(layout)) {
            const size_t offsetsEnd = pos + (rows + 1) * column.OffsetWidth;
            std::memset(base + offsetsEnd, 0, AlignUp(offsetsEnd) - offsetsEnd);
            pad(WriteStrings(base, pos, column, rowSet, rows));
        } else {
            WriteValues(base + pos, column, rowSet, rows, layout.Width);
            pad(pos + rows * layout.Width);
        }
        if (column.Mask) {
            WriteBits(base + pos, column.Mask, column.MaskBitOffset, rowSet.Selection, source, rows);
            pad(pos + BitmapSize(rows));
        }
    }
    if (rowSet.Hash) {
        if (!rowSet.Selection) {
            std::memcpy(base + pos, rowSet.Hash, rows * sizeof(uint64_t));
        } else {
            size_t next = 0;
            for (uint64_t row = 0; row < source; ++row) {
                if (rowSet.Selection[row]) {
                    std::memcpy(base + pos + next * sizeof(uint64_t), &rowSet.Hash[row], sizeof(uint64_t));
                    ++next;
                }
            }
        }
        pad(pos + rows * sizeof(uint64_t));
    }
    return pos;
}

// The caller has checked the message with ChunkSize, which `out` matches.
void WriteChunk(const TDataChunk& message, std::span<char> out) {
    char* base = out.data();
    const TChunkHeader header{
        .DstTaskId = message.DstTaskId,
        .Seq = message.Seq,
        .Columns = static_cast<uint64_t>(message.RowSets.front().ColumnCount),
        .Parts = message.RowSets.size(),
    };
    std::memcpy(base, &header, sizeof(header));
    size_t pos = sizeof(header);
    for (size_t i = 0; i < message.RowSets.size(); ++i) {
        pos += WritePart(base + pos, message.RowSets[i], message.Segment(i), message.Descriptor);
    }
    assert(pos == out.size());
}

bool Flag(uint64_t value) {
    if (value > 1) {
        Invalid("invalid presence flag");
    }
    return value != 0;
}

void CheckStringOffsets(const char* offsets, uint8_t width, uint64_t rows, uint64_t bytes) {
    const uint64_t maxOffset = width == 4
        ? std::numeric_limits<int32_t>::max()
        : std::numeric_limits<int64_t>::max();
    uint64_t last = 0;
    for (uint64_t row = 0; row <= rows; ++row) {
        uint64_t offset = 0;
        if (width == 4) {
            uint32_t value;
            std::memcpy(&value, offsets + row * 4, 4);
            offset = value;
        } else {
            std::memcpy(&offset, offsets + row * 8, 8);
        }
        if (offset > maxOffset || offset < last || (row == 0 && offset != 0) || offset > bytes) {
            Invalid("invalid string offsets");
        }
        last = offset;
    }
}

uint64_t LastOffset(const char* offsets, uint8_t width, uint64_t rows) {
    if (width == 4) {
        uint32_t value;
        std::memcpy(&value, offsets + rows * 4, 4);
        return value;
    }
    uint64_t value;
    std::memcpy(&value, offsets + rows * 8, 8);
    return value;
}

void ReadChunk(TDataChunk& message, TBlob& blob) {
    const size_t size = blob.Size;
    if (size < sizeof(TChunkHeader)) {
        Invalid("truncated payload");
    }
    TChunkHeader header;
    std::memcpy(&header, blob.Data.get(), sizeof(header));
    const uint64_t columns = header.Columns;
    if (header.Parts == 0
        || header.Parts > (size - sizeof(header)) / sizeof(TPartHeader)
        || columns > size / sizeof(TChunkColumn))
    {
        Invalid("invalid row set dimensions");
    }
    // An envelope reader may hand out an unaligned blob: the row sets then get an aligned copy.
    TBlob::TRawPtr copy;
    char* base = static_cast<char*>(blob.Data.get());
    if (reinterpret_cast<uintptr_t>(base) % ChunkAlign != 0) {
        copy = TBlob::TRawPtr(::operator new(size), TBlobDeleter{[](void* ptr) {
            ::operator delete(ptr);
        }});
        std::memcpy(copy.get(), base, size);
        base = static_cast<char*>(copy.get());
    }
    size_t pos = sizeof(header);
    auto take = [&](size_t length) {
        if (pos > size || length > size - pos) {
            Invalid("truncated payload");
        }
        char* region = base + pos;
        pos += AlignUp(length);
        return region;
    };
    struct TPart {
        std::unique_ptr<TChunkStorage> Storage;
        uint64_t Rows = 0;
        uint64_t* Hash = nullptr;
        uint32_t Segment = 0;
    };
    std::vector<TPart> parts;
    for (uint64_t index = 0; index < header.Parts; ++index) {
        if (pos > size || size - pos < sizeof(TPartHeader)) {
            Invalid("truncated payload");
        }
        TPartHeader partHeader;
        std::memcpy(&partHeader, base + pos, sizeof(partHeader));
        const uint64_t rows = partHeader.Rows;
        const size_t entries = pos + sizeof(partHeader);
        if (rows > static_cast<uint64_t>(std::numeric_limits<int64_t>::max())
            || columns > (size - entries) / sizeof(TChunkColumn))
        {
            Invalid("invalid row set dimensions");
        }
        if (partHeader.Segment > std::numeric_limits<uint32_t>::max()) {
            Invalid("invalid segment");
        }
        const bool hasHash = Flag(partHeader.HasHash);
        pos = AlignUp(entries + columns * sizeof(TChunkColumn));
        auto& part = parts.emplace_back(TPart{
            .Storage = std::make_unique<TChunkStorage>(),
            .Rows = rows,
            .Segment = static_cast<uint32_t>(partHeader.Segment),
        });
        auto& storage = *part.Storage;
        storage.Columns.resize(columns);
        for (uint64_t i = 0; i < columns; ++i) {
            TChunkColumn entry;
            std::memcpy(&entry, base + entries + i * sizeof(entry), sizeof(entry));
            auto& column = storage.Columns[i];
            const TValueLayout layout{.Width = entry.Width, .Bitmap = Flag(entry.Bitmap)};
            ValidateLayout(layout);
            column = TColumn{};
            if (IsStringLayout(layout)) {
                const uint8_t width = entry.OffsetWidth;
                if (width != 4 && width != 8) {
                    Invalid("unsupported string offset width");
                }
                char* offsets = take(ByteSize(rows + 1, width));
                const uint64_t length = LastOffset(offsets, width, rows);
                if (pos > size || length > size - pos) {
                    Invalid("invalid string offsets");
                }
                CheckStringOffsets(offsets, width, rows, length);
                column.Offsets = offsets;
                column.OffsetWidth = width;
                column.Data = take(length);
            } else {
                if (entry.OffsetWidth != 0) {
                    Invalid("string offsets do not match the value layout");
                }
                column.Data = take(layout.Bitmap ? BitmapSize(rows) : ByteSize(rows, layout.Width));
            }
            if (Flag(entry.HasMask)) {
                column.Mask = reinterpret_cast<const uint8_t*>(take(BitmapSize(rows)));
            }
        }
        if (hasHash) {
            part.Hash = reinterpret_cast<uint64_t*>(take(ByteSize(rows, sizeof(uint64_t))));
        }
    }
    if (pos != size) {
        Invalid("trailing payload bytes");
    }
    // The row sets keep the bytes they point into.
    std::shared_ptr<void> bytes;
    if (copy) {
        bytes = std::move(copy);
    } else {
        bytes = std::move(blob.Data);
        blob.Size = 0;
    }
    std::vector<TRowSet> rowSets;
    std::vector<uint32_t> segments;
    rowSets.reserve(parts.size());
    segments.reserve(parts.size());
    for (auto& part : parts) {
        segments.push_back(part.Segment);
        part.Storage->Bytes = bytes;
        rowSets.push_back(TRowSet{
            .ColumnCount = static_cast<int64_t>(columns),
            .RowCount = static_cast<int64_t>(part.Rows),
            .Columns = part.Storage->Columns.data(),
            .Selection = nullptr,
            .Hash = part.Hash,
            .Destroy = [](TRowSet* rowSet) {
                delete static_cast<TChunkStorage*>(rowSet->Private);
            },
            .Private = part.Storage.release(),
            .RefCount = 1,
        });
    }
    message = TDataChunk(header.DstTaskId, header.Seq, std::move(rowSets), nullptr, std::move(segments));
}

} // namespace

template<>
size_t SerializedSize(const TDataChunk& message) {
    return ChunkSize(message);
}

template<>
void SerializeTo(const TDataChunk& message, std::span<char> out) {
    WriteChunk(message, out);
}

template<>
void DeserializeFrom(TDataChunk& message, TBlob& blob) {
    ReadChunk(message, blob);
}

} // namespace NActors
} // namespace NNet

namespace NQdb {
namespace NRemote {

size_t RowSetWireSize(const TRowSet& rowSet, std::span<const TValueLayout> layouts) {
    using namespace NNet::NActors;
    return PartLayoutSize(rowSet, layouts.data(), NNet::NActors::SelectedRows(rowSet), [&](const TColumn& column) {
        uint64_t bytes = 0;
        // An empty row set may have no offsets.
        if (!column.Offsets || rowSet.RowCount == 0) {
            return bytes;
        }
        if (!rowSet.Selection) {
            return OffsetAt(column, rowSet.RowCount) - OffsetAt(column, 0);
        }
        for (int64_t row = 0; row < rowSet.RowCount; ++row) {
            if (rowSet.Selection[row]) {
                bytes += OffsetAt(column, row + 1) - OffsetAt(column, row);
            }
        }
        return bytes;
    });
}

} // namespace NRemote
} // namespace NQdb
