#include <qdbd/serialization.h>
#include "mock_source.h"
#include "query_answer.h"
#include "test_types.h"
#include "test_util.h"
#include "expected_result.h"
#include "test_worker_pool.h"
#include <qdbd/actors.h>
#include <qdbd/actors/compile_thread.h>
#include <qdbd/actors/compute.h>
#include <qdbd/actors/collector.h>
#include <qdbd/actors/gateway.h>
#include <qdbd/actors/handler_times.h>
#include <qdbd/actors/runtime_resources.h>
#include <qdbd/actors/query.h>
#include <qdbd/actors/local_scheduler.h>
#include <qdbd/actors/scheduler.h>
#include <qdbd/http/router.h>
#include <qdbd/partitioner/partitioner.h>
#include <qdbd/scheduler/graph_cleaner.h>
#include <qdbd/scheduler/remote_task.h>
#include <qdb/catalog/external_module.h>
#include <qdb/compiler/query.h>
#include <qdb/io/parquet/source.h>
#include <qdb/io/synthetic/table.h>
#include <qdb/io/text/sink.h>
#include <qdb/kernel/finalize.h>
#include <qdb/kernel/image.h>
#include <qdb/plan/build.h>
#include <qdb/plan/ops/source.h>
#include <qdb/plan/pipeline.h>
#include <qdb/plan/types/literals.h>
#include <qdb/plan/types/type_text.h>
#include <qdb/scheduler/impl/threaded_scheduler.h>
#include <qdb/scheduler/channel.h>
#include <qdb/scheduler/connections/local.h>
#include <qdb/scheduler/lowering/plan_lowerer.h>
#include <qdb/scheduler/spec/graph_spec.h>
#include <qdb/scheduler/settings/engine_settings.h>
#include <qdb/scheduler/tasks/cte_spool.h>
#include <qdb/lang/sql/parser.h>

#include <qumir/codegen/llvm/llvm_initializer.h>
#include <qumir/parser/core/lexer.h>
#include <qumir/parser/core/parser.h>
#include <qumir/parser/core/printer.h>

#include <llvm/Support/JSON.h>

#include <arrow/api.h>
#include <arrow/io/api.h>
#include <parquet/arrow/writer.h>

#include <coroio/all.hpp>
#include <coroio/actors/pool_actorsystem.hpp>
#include <coroio/loop_pool.hpp>

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <charconv>
#include <chrono>
#include <coroutine>
#include <cstring>
#include <deque>
#include <expected>
#include <functional>
#include <future>
#include <limits>
#include <optional>
#include <map>
#include <mutex>
#include <numeric>
#include <set>
#include <span>
#include <sstream>
#include <stdexcept>
#include <string>
#include <vector>
#include <thread>
#include <unordered_set>

#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>

namespace {

using namespace NQdb;
using namespace NQdb::NRemote;
using namespace NNet::NActors;

template<class T>
std::string Encode(const T& message) {
    std::string bytes(SerializedSize(message), '\0');
    SerializeTo(message, std::span<char>(bytes));
    return bytes;
}

// A far blob as the envelope reader hands it out: a fresh allocation holding the payload.
TBlob MakeBlob(const std::string& bytes) {
    TBlob blob{
        .Data = TBlob::TRawPtr(::operator new(bytes.size()), TBlobDeleter{[](void* ptr) {
            ::operator delete(ptr);
        }}),
        .Size = static_cast<uint32_t>(bytes.size()),
        .Type = TBlob::PointerType::Far,
    };
    std::memcpy(blob.Data.get(), bytes.data(), bytes.size());
    return blob;
}

template<class T>
void Decode(T& message, const std::string& bytes) {
    auto blob = MakeBlob(bytes);
    DeserializeFrom(message, blob);
}

// Every proper prefix of `bytes` and `bytes` with a trailing byte are refused.
template<class T>
void ExpectPrefixesAndTrailingByteRefused(const std::string& bytes) {
    for (size_t size = 0; size < bytes.size(); ++size) {
        SCOPED_TRACE(size);
        T decoded;
        EXPECT_THROW(Decode(decoded, bytes.substr(0, size)), std::runtime_error);
    }
    T decoded;
    EXPECT_THROW(Decode(decoded, bytes + 'x'), std::runtime_error);
}

struct TDecodedChunk {
    TDataChunk Message;

    TDecodedChunk() = default;

    explicit TDecodedChunk(const std::string& bytes) {
        Decode(Message, bytes);
    }

    TDecodedChunk(const TDecodedChunk&) = delete;
    TDecodedChunk& operator=(const TDecodedChunk&) = delete;
};

template<class T>
void Replace(std::string& bytes, size_t offset, T value) {
    if constexpr (std::endian::native == std::endian::big) {
        value = std::byteswap(value);
    }
    ASSERT_LE(offset + sizeof(value), bytes.size());
    std::memcpy(bytes.data() + offset, &value, sizeof(value));
}

struct TMixedBatch {
    std::array<char, 48> Fixed;
    std::array<uint8_t, 2> Booleans{0x80, 0x02};
    std::array<uint8_t, 1> Mask{0x40};
    std::string Chars{"xxa\0bcde", 8};
    std::array<int32_t, 4> Offsets32{2, 2, 5, 8};
    std::array<int64_t, 4> Offsets64{2, 2, 5, 8};
    std::array<uint64_t, 3> Hash{0, 123, std::numeric_limits<uint64_t>::max()};
    std::array<TValueLayout, 4> Layouts{{{.Width = 16}, {.Bitmap = true}, {}, {}}};
    std::array<TColumn, 4> Columns{};
    TDataChunk Message;

    TMixedBatch() {
        for (size_t i = 0; i < Fixed.size(); ++i) {
            Fixed[i] = static_cast<char>(i);
        }
        Columns[0].Data = Fixed.data();
        Columns[1] = TColumn{
            .Data = reinterpret_cast<char*>(Booleans.data()),
            .DataBitOffset = 7,
            .Mask = Mask.data(),
            .MaskBitOffset = 5,
        };
        Columns[2] = TColumn{
            .Data = Chars.data(),
            .Offsets = Offsets32.data(),
            .OffsetWidth = 4,
        };
        Columns[3] = TColumn{
            .Data = Chars.data(),
            .Mask = Mask.data(),
            .MaskBitOffset = 5,
            .Offsets = Offsets64.data(),
            .OffsetWidth = 8,
        };
        Message.DstTaskId = 123;
        Message.Seq = 7;
        Message.Descriptor = Layouts.data();
        Message.RowSets = {TRowSet{
            .ColumnCount = static_cast<int64_t>(Columns.size()),
            .RowCount = 3,
            .Columns = Columns.data(),
            .Hash = Hash.data(),
        }};
    }
};

void CheckMixedRows(const TRowSet& rows) {
    ASSERT_EQ(rows.ColumnCount, 4);
    ASSERT_EQ(rows.RowCount, 3);
    EXPECT_EQ(rows.Selection, nullptr);
    EXPECT_EQ(rows.RefCount, 1);
    ASSERT_NE(rows.Destroy, nullptr);
    for (int i = 0; i < 48; ++i) {
        EXPECT_EQ(rows.Columns[0].Data[i], static_cast<char>(i));
    }
    EXPECT_EQ(rows.Columns[0].Mask, nullptr);
    EXPECT_EQ(reinterpret_cast<const uint8_t*>(rows.Columns[1].Data)[0], 5);
    EXPECT_EQ(rows.Columns[1].Mask[0], 2);
    for (const auto& column : std::span(rows.Columns, rows.ColumnCount)) {
        EXPECT_EQ(column.DataBitOffset, 0);
        EXPECT_EQ(column.MaskBitOffset, 0);
    }
    EXPECT_EQ(rows.Columns[0].OffsetWidth, 0);
    EXPECT_EQ(rows.Columns[0].Offsets, nullptr);
    EXPECT_EQ(rows.Columns[1].OffsetWidth, 0);
    EXPECT_EQ(rows.Columns[1].Offsets, nullptr);
    const std::array<int32_t, 4> offsets32{0, 0, 3, 6};
    const std::array<int64_t, 4> offsets64{0, 0, 3, 6};
    EXPECT_EQ(rows.Columns[2].OffsetWidth, 4);
    EXPECT_EQ(rows.Columns[3].OffsetWidth, 8);
    EXPECT_EQ(std::memcmp(rows.Columns[2].Offsets, offsets32.data(), sizeof(offsets32)), 0);
    EXPECT_EQ(std::memcmp(rows.Columns[3].Offsets, offsets64.data(), sizeof(offsets64)), 0);
    EXPECT_EQ(std::string(rows.Columns[2].Data, 6), std::string("a\0bcde", 6));
    EXPECT_EQ(std::string(rows.Columns[3].Data, 6), std::string("a\0bcde", 6));
    EXPECT_EQ(rows.Columns[2].Mask, nullptr);
    EXPECT_EQ(rows.Columns[3].Mask[0], 2);
    ASSERT_NE(rows.Hash, nullptr);
    EXPECT_EQ(rows.Hash[0], 0);
    EXPECT_EQ(rows.Hash[1], 123);
    EXPECT_EQ(rows.Hash[2], std::numeric_limits<uint64_t>::max());
    for (const auto& column : std::span(rows.Columns, rows.ColumnCount)) {
        EXPECT_EQ(reinterpret_cast<uintptr_t>(column.Data) % 16, 0u);
    }
}

void CheckMixed(const TDataChunk& message) {
    EXPECT_EQ(message.DstTaskId, 123);
    EXPECT_EQ(message.Seq, 7);
    // A received chunk keeps no layouts: they would live only as long as its first row set.
    EXPECT_EQ(message.Descriptor, nullptr);
    ASSERT_EQ(message.RowSets.size(), 1u);
    CheckMixedRows(message.RowSets[0]);
}

struct TAllocator {
    void* Acquire(size_t size) {
        return ::operator new(size);
    }

    void Release(void* data) {
        ::operator delete(data);
    }
};

} // namespace

TEST(DistributedSerialization, ActorIds) {
    for (size_t count : {0, 1, 2, 10}) {
        SCOPED_TRACE(count);
        TSpawnComputeActorResponse original;
        for (size_t i = 0; i < count; ++i) {
            original.ActorIds.emplace_back(i + 1, 100 + i, 20 + i);
        }
        const auto bytes = Encode(original);
        EXPECT_EQ(bytes.size(), 8 + 8 * count);
        TSpawnComputeActorResponse decoded;
        Decode(decoded, bytes);
        ASSERT_EQ(decoded.ActorIds.size(), count);
        for (size_t i = 0; i < count; ++i) {
            EXPECT_EQ(decoded.ActorIds[i].NodeId(), i + 1);
            EXPECT_EQ(decoded.ActorIds[i].ActorId(), 100 + i);
            EXPECT_EQ(decoded.ActorIds[i].Cookie(), 20 + i);
        }
    }
}

TEST(DistributedSerialization, ActorListRejectsTruncationAndTrailingBytes) {
    TSpawnComputeActorResponse original{{TActorId(2, 123, 4), TActorId(5, 0, 6)}};
    const auto bytes = Encode(original);
    ExpectPrefixesAndTrailingByteRefused<TSpawnComputeActorResponse>(bytes);
    TSpawnComputeActorResponse decoded;
    auto invalid = bytes;
    Replace(invalid, 0, std::numeric_limits<uint32_t>::max());
    EXPECT_THROW(Decode(decoded, invalid), std::runtime_error);
}

TEST(DistributedSerialization, MixedColumnsAndSlicedBuffers) {
    TMixedBatch original;
    TDecodedChunk decoded(Encode(original.Message));
    CheckMixed(decoded.Message);
    EXPECT_EQ(original.Offsets32.front(), 2);
    EXPECT_EQ(original.Columns[1].DataBitOffset, 7);
}

// A chunk carries several row sets in order; the decoded ones share the blob,
// which lives until the last of them is released.
TEST(DistributedSerialization, ChunkCarriesSeveralRowSetsSharingTheBlob) {
    std::array<int64_t, 3> first{10, 20, 30};
    std::array<int64_t, 2> third{40, 50};
    std::array<uint8_t, 2> selection{0, 1};
    std::array<TColumn, 3> columns{
        TColumn{.Data = reinterpret_cast<char*>(first.data())},
        TColumn{},
        TColumn{.Data = reinterpret_cast<char*>(third.data())}};
    const TValueLayout layout{.Width = 8};
    TDataChunk original(5, 9, {
        {.ColumnCount = 1, .RowCount = 3, .Columns = &columns[0]},
        {.ColumnCount = 1, .RowCount = 0, .Columns = &columns[1]},
        {.ColumnCount = 1, .RowCount = 2, .Columns = &columns[2], .Selection = selection.data()}}, &layout, {4, 0, 7});
    auto blob = MakeBlob(Encode(original));
    const auto* begin = static_cast<const char*>(blob.Data.get());
    const auto* end = begin + blob.Size;
    TDataChunk decoded;
    DeserializeFrom(decoded, blob);
    EXPECT_EQ(decoded.DstTaskId, 5);
    EXPECT_EQ(decoded.Seq, 9);
    ASSERT_EQ(decoded.RowSets.size(), 3u);
    EXPECT_EQ(decoded.Segments, (std::vector<uint32_t>{4, 0, 7}));
    auto rowSets = decoded.Take();
    const auto values = [](const TRowSet& rowSet) {
        const auto* data = reinterpret_cast<const int64_t*>(rowSet.Columns[0].Data);
        return std::vector<int64_t>(data, data + rowSet.RowCount);
    };
    EXPECT_EQ(values(rowSets[0]), (std::vector<int64_t>{10, 20, 30}));
    EXPECT_EQ(rowSets[1].RowCount, 0);
    EXPECT_EQ(values(rowSets[2]), (std::vector<int64_t>{50}));
    EXPECT_GE(rowSets[2].Columns[0].Data, begin);
    EXPECT_LT(rowSets[2].Columns[0].Data, end);
    // The last row set keeps the bytes after the others are gone.
    Release(&rowSets[0]);
    Release(&rowSets[1]);
    EXPECT_EQ(values(rowSets[2]), (std::vector<int64_t>{50}));
    Release(&rowSets[2]);

    // Without segments a chunk's row sets are all of segment 0.
    original.Segments.clear();
    TDataChunk unsegmented;
    Decode(unsegmented, Encode(original));
    EXPECT_EQ(unsegmented.Segments, (std::vector<uint32_t>{0, 0, 0}));
    original.Segments = {1};
    EXPECT_THROW(Encode(original), std::runtime_error);
    original.Segments.clear();
    TColumn wide[2] = {};
    original.RowSets.push_back({.ColumnCount = 2, .RowCount = 0, .Columns = wide});
    EXPECT_THROW(Encode(original), std::runtime_error);
}

// The worker sizes a row set as the serializer writes it: selected rows only.
TEST(DistributedSerialization, RowSetWireSizeCountsSelectedRows) {
    TMixedBatch batch;
    // A chunk of one row set is the 32-byte chunk header and the row set's part.
    const auto all = Encode(batch.Message).size() - 32;
    EXPECT_EQ(RowSetWireSize(batch.Message.RowSets[0], batch.Layouts), all);
    std::array<uint8_t, 3> selection{0, 1, 0};
    batch.Message.RowSets[0].Selection = selection.data();
    const auto selected = Encode(batch.Message).size() - 32;
    EXPECT_EQ(RowSetWireSize(batch.Message.RowSets[0], batch.Layouts), selected);
    EXPECT_LT(selected, all);
}

// Every part starts aligned, so the regions of a second part with mixed layouts are too.
TEST(DistributedSerialization, SecondPartWithMixedLayoutsIsAligned) {
    TMixedBatch original;
    original.Message.RowSets.push_back(original.Message.RowSets[0]);
    const auto bytes = Encode(original.Message);
    EXPECT_EQ(bytes.size() % 16, 0u);
    TDecodedChunk decoded(bytes);
    ASSERT_EQ(decoded.Message.RowSets.size(), 2u);
    CheckMixedRows(decoded.Message.RowSets[0]);
    CheckMixedRows(decoded.Message.RowSets[1]);
}

TEST(DistributedSerialization, DecodedChunkPointsIntoTheBlob) {
    TMixedBatch original;
    auto blob = MakeBlob(Encode(original.Message));
    const auto* begin = static_cast<const char*>(blob.Data.get());
    const auto* end = begin + blob.Size;
    TDecodedChunk decoded;
    DeserializeFrom(decoded.Message, blob);
    EXPECT_EQ(blob.Data.get(), nullptr);
    CheckMixed(decoded.Message);
    const auto& rows = decoded.Message.RowSets[0];
    for (const auto& column : std::span(rows.Columns, rows.ColumnCount)) {
        EXPECT_GE(column.Data, begin);
        EXPECT_LT(column.Data, end);
        EXPECT_EQ(reinterpret_cast<uintptr_t>(column.Data) % 16, 0);
    }
}

TEST(DistributedSerialization, UnalignedBlobIsCopied) {
    TMixedBatch original;
    const auto bytes = Encode(original.Message);
    TBlob blob{
        .Data = TBlob::TRawPtr(static_cast<char*>(::operator new(bytes.size() + 1)) + 1, TBlobDeleter{[](void* ptr) {
            ::operator delete(static_cast<char*>(ptr) - 1);
        }}),
        .Size = static_cast<uint32_t>(bytes.size()),
        .Type = TBlob::PointerType::Far,
    };
    std::memcpy(blob.Data.get(), bytes.data(), bytes.size());
    TDecodedChunk decoded;
    DeserializeFrom(decoded.Message, blob);
    EXPECT_NE(blob.Data.get(), nullptr);
    CheckMixed(decoded.Message);
}

TEST(DistributedSerialization, UsesCodecThroughCoroioFarPath) {
    EXPECT_FALSE(is_pod_v<TDataChunk>);
    TMixedBatch original;
    TAllocator allocator;
    auto near = SerializeNear<TDataChunk>(allocator, std::move(original.Message));
    auto far = SerializeFar<TDataChunk>(std::move(near));
    TDecodedChunk decoded;
    decoded.Message = DeserializeFar<TDataChunk>(far);
    CheckMixed(decoded.Message);
}

TEST(DistributedSerialization, UsesCodecForDirectRemoteSend) {
    struct TStream {
        std::vector<char> Buffer;
        size_t Committed = 0;

        std::span<char> Acquire(size_t size) {
            Buffer.resize(size);
            return Buffer;
        }

        void Commit(size_t size) {
            Committed = size;
        }

        uint64_t Offset() const {
            return 0;
        }
    } stream;
    TMixedBatch original;
    SerializeFarInplace<TDataChunk>(stream, TActorId(1, 2, 3), TActorId(4, 5, 6), std::move(original.Message));
    ASSERT_EQ(stream.Committed, stream.Buffer.size());
    ASSERT_GE(stream.Buffer.size(), sizeof(THeader));
    THeader header;
    std::memcpy(&header, stream.Buffer.data(), sizeof(header));
    const size_t padding = HeaderPadding(header);
    EXPECT_EQ(HeaderMessageId(header), TDataChunk::MessageId);
    EXPECT_EQ((sizeof(THeader) + padding) % TDataChunk::PayloadAlignment, 0);
    EXPECT_EQ(header.Size, stream.Buffer.size() - sizeof(THeader) - padding);
    TDecodedChunk decoded(std::string(stream.Buffer.data() + sizeof(THeader) + padding, header.Size));
    CheckMixed(decoded.Message);
}

TEST(DistributedSerialization, FixedWidthsAndNullMasks) {
    for (int width : {1, 2, 4, 8, 16}) {
        for (bool nullable : {false, true}) {
            SCOPED_TRACE(std::to_string(width) + "/" + std::to_string(nullable));
            std::vector<char> data(3 * width);
            for (size_t i = 0; i < data.size(); ++i) {
                data[i] = static_cast<char>(i + 1);
            }
            uint8_t mask = 0;
            TColumn column{.Data = data.data(), .Mask = nullable ? &mask : nullptr};
            TValueLayout layout{.Width = width};
            TDataChunk original;
            original.Descriptor = &layout;
            original.RowSets = {{.ColumnCount = 1, .RowCount = 3, .Columns = &column}};
            TDecodedChunk decoded(Encode(original));
            EXPECT_EQ(std::memcmp(decoded.Message.RowSets[0].Columns[0].Data, data.data(), data.size()), 0);
            const auto* validity = decoded.Message.RowSets[0].Columns[0].Mask;
            if (nullable) {
                ASSERT_NE(validity, nullptr);
                EXPECT_EQ(*validity, 0);
            } else {
                EXPECT_EQ(validity, nullptr);
            }
            EXPECT_EQ(decoded.Message.RowSets[0].Hash, nullptr);
        }
    }
}

TEST(DistributedSerialization, BitmapSlicesAcrossByteBoundaries) {
    for (int offset = 0; offset < 16; ++offset) {
        for (int rows : {1, 7, 8, 9, 16}) {
            SCOPED_TRACE(std::to_string(offset) + "/" + std::to_string(rows));
            std::array<uint8_t, 4> bits{0x69, 0xa5, 0x3c, 0xff};
            TColumn column{
                .Data = reinterpret_cast<char*>(bits.data()),
                .DataBitOffset = offset,
                .Mask = bits.data(),
                .MaskBitOffset = offset,
            };
            TValueLayout layout{.Bitmap = true};
            TDataChunk original;
            original.Descriptor = &layout;
            original.RowSets = {{.ColumnCount = 1, .RowCount = rows, .Columns = &column}};
            TDecodedChunk decoded(Encode(original));
            const auto& result = decoded.Message.RowSets[0].Columns[0];
            for (int row = 0; row < rows; ++row) {
                const auto expected = (bits[(row + offset) / 8] >> ((row + offset) % 8)) & 1;
                EXPECT_EQ((static_cast<uint8_t>(result.Data[row / 8]) >> (row % 8)) & 1, expected);
                EXPECT_EQ((result.Mask[row / 8] >> (row % 8)) & 1, expected);
            }
        }
    }
}

TEST(DistributedSerialization, SelectedRowsAreWrittenWithoutChangingTheSource) {
    // Rows 0, 2, 3, 6 of 7 are selected; every column kind, with and without a mask.
    std::array<uint8_t, 7> selection{1, 0, 1, 1, 0, 0, 1};
    const std::array<int, 4> kept{0, 2, 3, 6};
    for (bool nullable : {false, true}) {
        for (bool hashed : {false, true}) {
            SCOPED_TRACE(std::to_string(nullable) + "/" + std::to_string(hashed));
            std::array<int32_t, 7> fixed{10, 11, 12, 13, 14, 15, 16};
            std::array<uint8_t, 3> bits{0xb5, 0x6a, 0x93};
            std::array<uint8_t, 3> mask{0x5c, 0xe1, 0x27};
            std::string chars = "aaabbbbcdddeeef";
            // Row lengths 1, 0, 3, 2, 4, 0, 1 -> 7 strings, offsets start from 2.
            std::array<int32_t, 8> offsets32{2, 3, 3, 6, 8, 12, 12, 13};
            std::array<int64_t, 8> offsets64{2, 3, 3, 6, 8, 12, 12, 13};
            std::array<uint64_t, 7> hash{100, 101, 102, 103, 104, 105, 106};
            std::array<TValueLayout, 4> layouts{{{.Width = 4}, {.Bitmap = true}, {}, {}}};
            std::array<TColumn, 4> columns{};
            columns[0] = TColumn{.Data = reinterpret_cast<char*>(fixed.data()),
                .Mask = nullable ? mask.data() : nullptr, .MaskBitOffset = 3};
            columns[1] = TColumn{.Data = reinterpret_cast<char*>(bits.data()), .DataBitOffset = 5,
                .Mask = nullable ? mask.data() : nullptr, .MaskBitOffset = 9};
            columns[2] = TColumn{.Data = chars.data(), .Mask = nullable ? mask.data() : nullptr,
                .MaskBitOffset = 1, .Offsets = offsets32.data(), .OffsetWidth = 4};
            columns[3] = TColumn{.Data = chars.data(), .Offsets = offsets64.data(), .OffsetWidth = 8};
            TDataChunk original;
            original.Descriptor = layouts.data();
            original.RowSets = {{.ColumnCount = 4, .RowCount = 7, .Columns = columns.data(),
                .Selection = selection.data(), .Hash = hashed ? hash.data() : nullptr}};

            const auto fixedBefore = fixed;
            const auto bitsBefore = bits;
            const auto maskBefore = mask;
            const auto offsets32Before = offsets32;
            const auto offsets64Before = offsets64;
            const auto hashBefore = hash;
            const auto charsBefore = chars;
            const auto columnsBefore = columns;
            TDecodedChunk decoded(Encode(original));
            EXPECT_EQ(fixed, fixedBefore);
            EXPECT_EQ(bits, bitsBefore);
            EXPECT_EQ(mask, maskBefore);
            EXPECT_EQ(offsets32, offsets32Before);
            EXPECT_EQ(offsets64, offsets64Before);
            EXPECT_EQ(hash, hashBefore);
            EXPECT_EQ(chars, charsBefore);
            EXPECT_EQ(std::memcmp(columns.data(), columnsBefore.data(), sizeof(columns)), 0);
            EXPECT_EQ(original.RowSets[0].RowCount, 7);
            EXPECT_EQ(original.RowSets[0].Selection, selection.data());

            const auto& result = decoded.Message.RowSets[0];
            ASSERT_EQ(result.RowCount, 4);
            EXPECT_EQ(result.Selection, nullptr);
            const auto bit = [](const void* data, int offset, int row) {
                const int index = row + offset;
                return (static_cast<const uint8_t*>(data)[index / 8] >> (index % 8)) & 1;
            };
            for (int i = 0; i < 4; ++i) {
                const int row = kept[i];
                int32_t value;
                std::memcpy(&value, result.Columns[0].Data + i * 4, 4);
                EXPECT_EQ(value, fixed[row]);
                EXPECT_EQ(bit(result.Columns[1].Data, 0, i), bit(bits.data(), 5, row));
                for (int c : {2, 3}) {
                    const auto& column = result.Columns[c];
                    const int64_t from = c == 2 ? offsets32[row] : offsets64[row];
                    const int64_t to = c == 2 ? offsets32[row + 1] : offsets64[row + 1];
                    int64_t begin = 0;
                    int64_t end = 0;
                    if (c == 2) {
                        ASSERT_EQ(column.OffsetWidth, 4);
                        int32_t b, e;
                        std::memcpy(&b, static_cast<const char*>(column.Offsets) + i * 4, 4);
                        std::memcpy(&e, static_cast<const char*>(column.Offsets) + (i + 1) * 4, 4);
                        begin = b;
                        end = e;
                    } else {
                        ASSERT_EQ(column.OffsetWidth, 8);
                        std::memcpy(&begin, static_cast<const char*>(column.Offsets) + i * 8, 8);
                        std::memcpy(&end, static_cast<const char*>(column.Offsets) + (i + 1) * 8, 8);
                    }
                    EXPECT_EQ(std::string(column.Data + begin, end - begin), chars.substr(from, to - from));
                }
                if (nullable) {
                    EXPECT_EQ(bit(result.Columns[0].Mask, 0, i), bit(mask.data(), 3, row));
                    EXPECT_EQ(bit(result.Columns[1].Mask, 0, i), bit(mask.data(), 9, row));
                    EXPECT_EQ(bit(result.Columns[2].Mask, 0, i), bit(mask.data(), 1, row));
                }
                if (hashed) {
                    EXPECT_EQ(result.Hash[i], hash[row]);
                }
            }
            if (!nullable) {
                for (const auto& column : std::span(result.Columns, 4)) {
                    EXPECT_EQ(column.Mask, nullptr);
                }
            }
            EXPECT_EQ(result.Columns[3].Mask, nullptr);
            EXPECT_EQ(result.Hash == nullptr, !hashed);
        }
    }
}

TEST(DistributedSerialization, EmptyBatches) {
    TDataChunk original;
    // A chunk carries at least one row set.
    EXPECT_THROW(Encode(original), std::runtime_error);
    original.RowSets = {TRowSet{}};
    TDecodedChunk zeroColumns(Encode(original));
    ASSERT_EQ(zeroColumns.Message.RowSets.size(), 1u);
    EXPECT_EQ(zeroColumns.Message.RowSets[0].ColumnCount, 0);
    EXPECT_EQ(zeroColumns.Message.RowSets[0].RowCount, 0);
    std::array<TColumn, 3> columns{};
    columns[2].OffsetWidth = 4;
    std::array<TValueLayout, 3> layouts{{{.Width = 8}, {.Bitmap = true}, {}}};
    original.Descriptor = layouts.data();
    original.RowSets[0].Columns = columns.data();
    original.RowSets[0].ColumnCount = columns.size();
    TDecodedChunk empty(Encode(original));
    EXPECT_EQ(empty.Message.RowSets[0].RowCount, 0);
    ASSERT_EQ(empty.Message.RowSets[0].ColumnCount, 3);
    EXPECT_EQ(*static_cast<const int32_t*>(empty.Message.RowSets[0].Columns[2].Offsets), 0);
}

TEST(DistributedSerialization, RejectsEveryTruncatedPrefixWithoutChangingOutput) {
    TMixedBatch original;
    const auto bytes = Encode(original.Message);
    for (size_t size = 0; size < bytes.size(); ++size) {
        SCOPED_TRACE(size);
        TDataChunk output;
        output.DstTaskId = 999;
        EXPECT_THROW(Decode(output, bytes.substr(0, size)), std::runtime_error);
        EXPECT_EQ(output.DstTaskId, 999);
        EXPECT_TRUE(output.RowSets.empty());
    }
    EXPECT_THROW(TDecodedChunk{bytes + 'x'}, std::runtime_error);
}

// The chunk header holds DstTaskId, Seq, Columns and Parts as uint64 (bytes 0..31); the
// first part's header holds Rows, HasHash and Segment (bytes 32..55), then one entry per
// column: Width, Bitmap, HasMask, OffsetWidth (bytes 56.. for column 0).
TEST(DistributedSerialization, RejectsInvalidDimensionsAndLayouts) {
    TMixedBatch original;
    const auto bytes = Encode(original.Message);
    for (size_t offset : {16, 24, 32, 48}) {
        auto invalid = bytes;
        Replace(invalid, offset, std::numeric_limits<uint64_t>::max());
        EXPECT_THROW(TDecodedChunk{invalid}, std::runtime_error);
    }
    for (uint64_t parts : {0, 2}) {
        auto invalid = bytes;
        Replace(invalid, 24, parts);
        EXPECT_THROW(TDecodedChunk{invalid}, std::runtime_error);
    }
    for (const auto [offset, value] : std::array<std::pair<size_t, uint8_t>, 5>{{{56, 3}, {57, 2}, {57, 1}, {58, 2}, {59, 4}}}) {
        auto invalid = bytes;
        Replace(invalid, offset, value);
        EXPECT_THROW(TDecodedChunk{invalid}, std::runtime_error);
    }
    auto huge = bytes;
    Replace(huge, 32, static_cast<uint64_t>(std::numeric_limits<int64_t>::max()));
    EXPECT_THROW(TDecodedChunk{huge}, std::runtime_error);
    TDataChunk empty(0, 0, {TRowSet{}});
    auto flag = Encode(empty);
    Replace(flag, 40, uint64_t{2});
    EXPECT_THROW(TDecodedChunk{flag}, std::runtime_error);
}

// Dictionary codes index a dictionary of their process: a chunk carries dense rows only.
TEST(DistributedSerialization, RejectsDictionaryColumns) {
    std::array<int32_t, 3> codes{0, 1, 0};
    TValueLayout layout{.Width = 4, .Dictionary = true};
    TColumn column{.Data = reinterpret_cast<char*>(codes.data())};
    TDataChunk message;
    message.Descriptor = &layout;
    message.RowSets = {{.ColumnCount = 1, .RowCount = 3, .Columns = &column}};
    try {
        Encode(message);
        ADD_FAILURE() << "a dictionary column was encoded";
    } catch (const std::runtime_error& error) {
        EXPECT_NE(std::string(error.what()).find("dictionary column on the wire"), std::string::npos) << error.what();
    }
}

TEST(DistributedSerialization, RejectsInvalidStringOffsets) {
    std::array<int32_t, 4> offsets{0, 0, 3, 6};
    std::string data = "abcdef";
    TValueLayout layout{};
    TColumn column{.Data = data.data(), .Offsets = offsets.data(), .OffsetWidth = 4};
    TDataChunk message;
    message.Descriptor = &layout;
    message.RowSets = {{.ColumnCount = 1, .RowCount = 3, .Columns = &column}};
    const auto bytes = Encode(message);
    // The offset width of the column is byte 59; its offsets start at the aligned byte 64.
    auto invalid = bytes;
    Replace(invalid, 59, uint8_t{3});
    EXPECT_THROW(TDecodedChunk{invalid}, std::runtime_error);
    for (uint32_t first : {1u, std::numeric_limits<uint32_t>::max()}) {
        invalid = bytes;
        Replace(invalid, 64, first);
        EXPECT_THROW(TDecodedChunk{invalid}, std::runtime_error);
    }
    for (uint32_t last : {2u, 1000u}) {
        invalid = bytes;
        Replace(invalid, 76, last);
        EXPECT_THROW(TDecodedChunk{invalid}, std::runtime_error);
    }
}

TEST(DistributedSerialization, RejectsInvalidSourceBatches) {
    TMixedBatch batch;
    batch.Message.RowSets[0].RowCount = -1;
    EXPECT_THROW(Encode(batch.Message), std::runtime_error);
    batch.Message.RowSets[0].RowCount = 3;
    batch.Message.RowSets[0].ColumnCount = -1;
    EXPECT_THROW(Encode(batch.Message), std::runtime_error);
    batch.Message.RowSets[0].ColumnCount = 4;
    batch.Message.Descriptor = nullptr;
    EXPECT_THROW(Encode(batch.Message), std::runtime_error);
    batch.Message.Descriptor = batch.Layouts.data();
    batch.Columns[0].Data = nullptr;
    EXPECT_THROW(Encode(batch.Message), std::runtime_error);
    batch.Columns[0].Data = batch.Fixed.data();
    // A fixed-width layout over a column that carries string offsets.
    batch.Columns[0].Offsets = batch.Offsets32.data();
    EXPECT_THROW(Encode(batch.Message), std::runtime_error);
    batch.Columns[0].Offsets = nullptr;
    batch.Offsets32[2] = -1;
    EXPECT_THROW(Encode(batch.Message), std::runtime_error);
}

namespace {

// The actors run on the loops of the pools while the test thread reads what the probes write:
// they write under ProbeLock, which a cluster holds except while it pumps. Once it is closing
// they write nothing, as what they write to may be gone.
std::mutex ProbeLock;
bool ProbesClosed = false;

// The lock of a probe that may write; not owned once a pool cluster is closing.
std::unique_lock<std::mutex> ProbeWrite() {
    std::unique_lock lock(ProbeLock);
    if (ProbesClosed) {
        lock.unlock();
    }
    return lock;
}

// A logger of the query actors that writes into `log`.
std::function<void(const std::string&)> ProbeLog(std::vector<std::string>& log) {
    return [&log](const std::string& line) {
        if (auto lock = ProbeWrite()) {
            log.push_back(line);
        }
    };
}

// The test moves it while the loops read it.
struct TFakeTimeSource : ITimeSource {
    std::atomic<NNet::TTime> Now{};

    NNet::TTime CurrentTime() const override {
        return Now.load();
    }

    void Advance(NNet::TClock::duration duration) {
        Now.store(Now.load() + duration);
    }
};

template<class T>
T ReadMessage(TBlob& blob) {
    if (blob.Type == TBlob::PointerType::Near) {
        return DeserializeNear<T>(blob);
    }
    return DeserializeFar<T>(blob);
}

class TResponseProbe : public IActor {
public:
    explicit TResponseProbe(std::vector<TSpawnComputeActorResponse>& responses)
        : Responses_(responses)
    {}

    void Receive(TMessageId messageId, TBlob blob, TActorContext::TPtr) override {
        ASSERT_EQ(messageId, TSpawnComputeActorResponse::MessageId);
        if (auto lock = ProbeWrite()) {
            Responses_.push_back(ReadMessage<TSpawnComputeActorResponse>(blob));
        }
    }

private:
    std::vector<TSpawnComputeActorResponse>& Responses_;
};

enum class EReply { Result, QueryError, Unavailable };

// Plays the gateway and the query actor it spawns.
class TQueryReplyProbe : public IActor {
public:
    explicit TQueryReplyProbe(EReply mode)
        : Mode_(mode)
    {}

    void Receive(TMessageId messageId, TBlob, TActorContext::TPtr ctx) override {
        if (messageId == TSpawnQueryActor::MessageId) {
            ctx->Send<TSpawnQueryActorResponse>(ctx->Sender(), TSpawnQueryActorResponse{.ActorId = ctx->Self()});
            return;
        }
        ASSERT_EQ(messageId, TExecuteQuery::MessageId);
        TExecuteQueryResponse response{
            .Response = Mode_ != EReply::Result
                ? std::expected<std::string, NQumir::TError>(std::unexpected(NQumir::TError("query failed")))
                : std::expected<std::string, NQumir::TError>("query result"),
            .Unavailable = Mode_ == EReply::Unavailable,
            .Timing = Mode_ == EReply::Result ? std::optional<TQueryTiming>(TQueryTiming{.Rows = 7, .Execute = 0.5}) : std::nullopt,
        };
        ctx->Send<TExecuteQueryResponse>(ctx->Sender(), std::move(response));
    }

private:
    EReply Mode_;
};

struct TWorkerState {
    std::string Error;
    bool DropReply = false;
    bool DuplicateReply = false;
    bool MalformedCount = false;
    TActorId Collector;
    std::optional<TSpawnComputeActor> LastRequest;
    std::optional<TSpawnComputeActorResponse> LastResponse;
    std::shared_ptr<TRuntimeResources> Resources = std::make_shared<TRuntimeResources>();
};

class TSpawnProbe : public IActor {
public:
    TSpawnProbe(std::vector<TActorId>& requests, std::shared_ptr<TWorkerState> state)
        : Requests_(requests)
        , State_(std::move(state))
    {}

    void Receive(TMessageId messageId, TBlob blob, TActorContext::TPtr ctx) override {
        ASSERT_EQ(messageId, TSpawnComputeActor::MessageId);
        const auto request = ReadMessage<TSpawnComputeActor>(blob);
        auto lock = ProbeWrite();
        if (!lock) {
            return;
        }
        Requests_.push_back(ctx->Self());
        State_->LastRequest = request;
        State_->Collector = ctx->Sender();
        TSpawnComputeActorResponse response{
            .Error = State_->Error,
        };
        if (response.Error.empty()) {
            const uint32_t count = request.Count - (State_->MalformedCount && request.Count != 0);
            for (uint32_t i = 0; i < count; ++i) {
                response.ActorIds.push_back(ctx->Register(
                    std::unique_ptr<IActor>(CreateComputeActor(State_->Resources))));
            }
        }
        State_->LastResponse = response;
        if (!State_->DropReply) {
            ctx->Send<TSpawnComputeActorResponse>(ctx->Sender(), response);
            if (State_->DuplicateReply) {
                ctx->Send<TSpawnComputeActorResponse>(ctx->Sender(), response);
            }
        }
    }

private:
    std::vector<TActorId>& Requests_;
    std::shared_ptr<TWorkerState> State_;
};

// Whether a fresh socket of `family` binds to `address`, which then holds the bound address.
bool Binds(int family, sockaddr* address, socklen_t size) {
    const int fd = ::socket(family, SOCK_STREAM, 0);
    if (fd < 0) {
        throw std::runtime_error("cannot pick a free port");
    }
    const bool bound = ::bind(fd, address, size) == 0 && ::getsockname(fd, address, &size) == 0;
    ::close(fd);
    return bound;
}

// A port nobody listens on now, as test_qdbd_cli.py picks them: free on "::", where the nodes
// listen, and on 127.0.0.1, where they connect. macOS gives a port of "::" that a socket on
// 127.0.0.1 holds, and that socket then gets the connections.
int FreePort() {
    while (true) {
        sockaddr_in6 any{};
        any.sin6_family = AF_INET6;
        if (!Binds(AF_INET6, reinterpret_cast<sockaddr*>(&any), sizeof(any))) {
            throw std::runtime_error("cannot pick a free port");
        }
        sockaddr_in loopback{};
        loopback.sin_family = AF_INET;
        loopback.sin_port = any.sin6_port;
        loopback.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        if (Binds(AF_INET, reinterpret_cast<sockaddr*>(&loopback), sizeof(loopback))) {
            return ntohs(any.sin6_port);
        }
    }
}

// N distinct free ports: Linux picks a port at random and may give one it gave a moment ago.
template <size_t N>
std::array<int, N> FreePorts() {
    std::array<int, N> ports{};
    for (size_t i = 0; i < N; ++i) {
        do {
            ports[i] = FreePort();
        } while (std::find(ports.begin(), ports.begin() + i, ports[i]) != ports.begin() + i);
    }
    return ports;
}

// Set by --actors:threads=N: the loops of the pool of each node, as in qdbd.
uint32_t ActorThreads = NQdb::TEngineSettings{}.ActorThreads;

// A node of a test cluster: a TPoolActorSystem on a pool of its own, with the sockets of the pool.
class TTestNode {
public:
    using TPoller = NNet::TDefaultPoller;

    TTestNode(TNodeId id, uint32_t threads)
        : Id_(id)
        , Pool_(threads)
        , System_(Pool_, id)
    { }

    ~TTestNode() {
        Stop();
    }

    // What code outside the handlers sends through: the Home() of the pool, whose Send takes any thread.
    IActorRuntime& Runtime() {
        return System_.Home();
    }

    void Attach(TCompileThread& compile) {
        compile.Attach(Id_, System_.Home());
    }

    TActorId Register(IActor::TPtr actor) {
        return System_.Register(std::move(actor));
    }

    TActorId RegisterWellKnown(TLocalActorId id, IActor::TPtr actor) {
        return System_.RegisterWellKnown(id, std::move(actor));
    }

    template <class T, class... TArgs>
    void Send(TActorId sender, TActorId recipient, TArgs&&... args) {
        System_.template Send<T>(sender, recipient, std::forward<TArgs>(args)...);
    }

    size_t ActorsSize() const {
        return System_.ActorsSize();
    }

    // Before Start(): listens on `port` on loop 0.
    void Listen(int port) {
        const NNet::TAddress address{"::", port};
        Listener_.emplace(Pool_.Poller(0), address.Domain());
        Listener_->Bind(address);
        Listener_->Listen();
    }

    // After Listen(): as qdbd wires a node, the node of `peer` writes on loop 1 (mod the loops)
    // and the inbound connections parse the chunks.
    void Connect(TNodeId peer, const NNet::THostPort& hostPort, TMessagesFactory& factory) {
        const size_t home = 1 % Pool_.Size();
        auto& poller = Pool_.Poller(home);
        Resolver_ = std::make_unique<NNet::TResolver>(poller);
        auto node = std::make_unique<TPoolNode<TPoller>>(Pool_, home, factory, *Resolver_,
            [&poller](const NNet::TAddress& addr) {
                return TPoller::TSocket(poller, addr.Domain());
            },
            hostPort);
        Node_ = node.get();
        System_.AddNode(peer, std::move(node));
        System_.Serve(std::move(*Listener_), factory);
        Listener_.reset();
    }

    // The node to the peer, after Connect().
    TPoolNode<TPoller>& Node() {
        return *Node_;
    }

    void Start() {
        Pool_.Start();
    }

    // Runs `call` where the Asks of Runtime() resume: on loop 0.
    void RunOnHome(std::function<void()> call) {
        Pool_.Submit(0, Call(std::move(call)));
    }

    // Stops and joins the loops; the actors stay until the node goes. A loop that throws prints
    // the exception and aborts the test binary (the default hook of TLoopPool::Start).
    void Stop() {
        Pool_.Stop();
        Pool_.Join();
    }

private:
    static NNet::TFuture<void, NNet::TLazyDetachedPolicy> Call(std::function<void()> call) {
        call();
        co_return;
    }

    TNodeId Id_;
    NNet::TLoopPool<TPoller> Pool_;
    // The node of the pool resolves on its home loop; declared after the pool and before the system.
    std::unique_ptr<NNet::TResolver> Resolver_;
    std::optional<TPoller::TSocket> Listener_;
    TPoolActorSystem<TPoller> System_;
    TPoolNode<TPoller>* Node_ = nullptr;
};

// Holds ProbeLock except while the test pumps: the loops of the pools run by themselves meanwhile.
class TProbePump {
public:
    void Pump() {
        Probes_.unlock();
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
        Probes_.lock();
    }

    // The deadline only guards against a hang.
    void PumpUntil(const std::function<bool()>& done) {
        const auto deadline = NNet::TClock::now() + std::chrono::seconds(30);
        while (!done() && NNet::TClock::now() < deadline) {
            Pump();
        }
    }

    // Pumps for `duration`: for what must not happen.
    void PumpFor(std::chrono::milliseconds duration) {
        const auto deadline = NNet::TClock::now() + duration;
        while (NNet::TClock::now() < deadline) {
            Pump();
        }
    }

    // As a node that dies or is cut off: its actors and sockets stay, silent. Its probes may write
    // until its loops are joined.
    void StopNode(TTestNode& node) {
        Probes_.unlock();
        node.Stop();
        Probes_.lock();
    }

protected:
    // `stop` stops the loops; the probes write nothing once it has begun.
    void StopLoops(const std::function<void()>& stop) {
        ProbesClosed = true;
        Probes_.unlock();
        stop();
        std::lock_guard lock(ProbeLock);
        ProbesClosed = false;
    }

private:
    std::unique_lock<std::mutex> Probes_{ProbeLock};
};

// Two nodes connected as qdbd connects them, over loopback sockets.
struct TTestCluster : TProbePump {
    TFakeTimeSource Clock;
    std::vector<TSpawnComputeActorResponse> Responses;
    std::vector<TActorId> Requests;
    std::map<std::string, std::shared_ptr<TWorkerState>> Workers;
    // The nodes write and parse with it, so it outlives them.
    TMessagesFactory Factory;
    TTestNode Leader;
    TTestNode Follower;
    TActorId LeaderScheduler;
    TActorId FollowerScheduler;
    TActorId Client;
    // Of both nodes, as one process has one; declared after the systems, so it stops first.
    TCompileThread Compile;

    explicit TTestCluster(TNodeId leaderId = 2)
        : Leader(leaderId, ActorThreads)
        , Follower(leaderId == 1 ? 2 : 1, ActorThreads)
    {
        Leader.Attach(Compile);
        Follower.Attach(Compile);
        Connect(leaderId);
        auto logger = [](const std::string&) {};
        LeaderScheduler = Leader.RegisterWellKnown(
            static_cast<TLocalActorId>(EWellKnownActors::Scheduler),
            std::unique_ptr<IActor>(CreateSchedulerActor(&Clock, leaderId, logger)));
        FollowerScheduler = Follower.RegisterWellKnown(
            static_cast<TLocalActorId>(EWellKnownActors::Scheduler),
            std::unique_ptr<IActor>(CreateSchedulerActor(&Clock, leaderId, logger)));
        Client = Follower.Register(std::make_unique<TResponseProbe>(Responses));
    }

    ~TTestCluster() {
        StopLoops([this] {
            Follower.Stop();
            Leader.Stop();
        });
    }

    // As qdbd connects its nodes.
    void Connect(TNodeId leaderId) {
        RegisterMessages(Factory);
        Factory.RegisterPayloadWriter<TDataChunk>();
        Factory.RegisterDeserializer<TDataChunk>();
        const std::array<TTestNode*, 2> nodes{&Leader, &Follower};
        const std::array<TNodeId, 2> ids{leaderId, static_cast<TNodeId>(leaderId == 1 ? 2 : 1)};
        const auto ports = FreePorts<2>();
        // Both listen before either connects, so no connect waits for the reconnect back-off.
        for (size_t i = 0; i < 2; ++i) {
            nodes[i]->Listen(ports[i]);
        }
        for (size_t i = 0; i < 2; ++i) {
            nodes[i]->Connect(ids[1 - i], NNet::THostPort("127.0.0.1", ports[1 - i]), Factory);
        }
        for (auto* node : nodes) {
            node->Start();
        }
    }

    // Compute actors with `resources` run on `node`: its runtime wakes them, the compile thread builds their graphs.
    void Attach(TRuntimeResources& resources, TTestNode& node) {
        resources.Runtime = &node.Runtime();
        resources.Compile = &Compile;
    }

    // A compute actor on `node` over `resources`, attached to the node's runtime first.
    TActorId SpawnComputeActor(const std::shared_ptr<TRuntimeResources>& resources, TTestNode& node) {
        Attach(*resources, node);
        return node.Register(std::unique_ptr<IActor>(CreateComputeActor(resources)));
    }

    // Pumps until `count` responses have come.
    void AwaitResponses(size_t count) {
        PumpUntil([&] {
            return Responses.size() >= count;
        });
    }

    TActorId AddWorker(bool onLeader, TLocalActorId id) {
        auto& system = onLeader ? Leader : Follower;
        auto state = std::make_shared<TWorkerState>();
        const auto actor = system.RegisterWellKnown(id, std::make_unique<TSpawnProbe>(Requests, state));
        Workers.emplace(actor.ToString(), std::move(state));
        return actor;
    }

    TWorkerState& Worker(TActorId actor) {
        return *Workers.at(actor.ToString());
    }

    void Wake(TActorId actor) {
        auto& system = actor.NodeId() == LeaderScheduler.NodeId() ? Leader : Follower;
        system.Send<TWakeUp>(Client, actor, TWakeUp{});
        Pump();
    }

    void Reply(TActorId worker, const TSpawnComputeActorResponse& response) {
        auto& system = worker.NodeId() == LeaderScheduler.NodeId() ? Leader : Follower;
        system.Send<TSpawnComputeActorResponse>(worker, Worker(worker).Collector, response);
        Pump();
    }

    // Returns once the leader's scheduler has taken the ping, so a later clock advance does not
    // stamp it: a Spawn(0) from the follower is behind it in each mailbox and on the connection.
    void Ping(TActorId worker) {
        if (worker.NodeId() == LeaderScheduler.NodeId()) {
            Leader.Send<TPing>(worker, LeaderScheduler, TPing{});
        } else {
            Follower.Send<TPing>(worker, FollowerScheduler, TPing{});
        }
        const size_t before = Responses.size();
        Spawn(0);
        if (Responses.size() > before) {
            Responses.pop_back();
        }
    }

    void Evict() {
        Leader.Send<TWakeUp>(Client, LeaderScheduler, TWakeUp{});
        Pump();
    }

    TActorId BeginAllocation(uint32_t count) {
        Spawn(count);
        auto placement = std::move(Responses.back());
        Responses.pop_back();
        if (!placement.Error.empty()) {
            Responses.push_back(std::move(placement));
            return {};
        }
        const auto collector = Follower.Register(std::unique_ptr<IActor>(CreateActorsCollector(
            Client, std::move(placement.ActorIds), count, &Clock)));
        Pump();
        return collector;
    }

    void Spawn(uint32_t count, TActorId destination = {}) {
        const size_t before = Responses.size();
        Follower.Send<TSpawnComputeActor>(Client,
            destination ? destination : FollowerScheduler, TSpawnComputeActor{.Count = count});
        PumpUntil([&] {
            return Responses.size() > before;
        });
        ASSERT_EQ(Responses.size(), before + 1);
    }
};

} // namespace

TEST(DistributedScheduler, ForwardsToLeaderAndPreservesRequester) {
    for (TNodeId leaderId : {1, 2}) {
        SCOPED_TRACE(leaderId);
        TTestCluster cluster(leaderId);
        const auto first = cluster.AddWorker(true, 10);
        const auto second = cluster.AddWorker(false, 9);
        cluster.Ping(first);
        cluster.Ping(second);
        cluster.Spawn(4);
        ASSERT_EQ(cluster.Responses.size(), 1);
        ASSERT_EQ(cluster.Responses.back().ActorIds.size(), 2);
        ASSERT_TRUE(cluster.Requests.empty());
        EXPECT_EQ(cluster.Worker(first).Resources->UsedSlots.load(), 0);
        EXPECT_EQ(cluster.Worker(second).Resources->UsedSlots.load(), 0);
        size_t firstCount = 0;
        size_t secondCount = 0;
        for (const auto& actor : cluster.Responses.back().ActorIds) {
            firstCount += actor.NodeId() == first.NodeId();
            secondCount += actor.NodeId() == second.NodeId();
        }
        EXPECT_EQ(firstCount, 1);
        EXPECT_EQ(secondCount, 1);
        cluster.Clock.Advance(std::chrono::seconds(10));
        cluster.Evict();
        cluster.Spawn(1);
        ASSERT_EQ(cluster.Responses.size(), 2);
        EXPECT_TRUE(cluster.Responses.back().ActorIds.empty());
    }
}

TEST(DistributedScheduler, RepliesWithErrorWhenRequestReachesNonLeaderTwice) {
    TTestCluster cluster;
    cluster.Follower.Send<TSpawnComputeActor>(cluster.Client, cluster.FollowerScheduler,
        TSpawnComputeActor{.Count = 1, .Forwarded = true});
    cluster.AwaitResponses(1);
    ASSERT_EQ(cluster.Responses.size(), 1);
    EXPECT_FALSE(cluster.Responses.back().Error.empty());
    EXPECT_TRUE(cluster.Responses.back().ActorIds.empty());
}

TEST(DistributedScheduler, KeepsDistinctSendersAndRepeatedPingsAtTimeZero) {
    TTestCluster cluster;
    const auto first = cluster.AddWorker(true, 10);
    const auto second = cluster.AddWorker(false, 9);
    cluster.Ping(first);
    cluster.Ping(first);
    cluster.Ping(second);
    for (int i = 0; i < 4; ++i) {
        cluster.Spawn(1);
    }
    ASSERT_TRUE(cluster.Requests.empty());
    ASSERT_EQ(cluster.Responses.size(), 4);
    EXPECT_EQ(cluster.Responses[0].ActorIds, std::vector<TActorId>{first});
    EXPECT_EQ(cluster.Responses[1].ActorIds, std::vector<TActorId>{second});
    EXPECT_EQ(cluster.Responses[2].ActorIds, std::vector<TActorId>{first});
    EXPECT_EQ(cluster.Responses[3].ActorIds, std::vector<TActorId>{second});
}

TEST(DistributedScheduler, RetainsHealthyNodesAndExpiresAtTenSeconds) {
    TTestCluster cluster;
    const auto worker = cluster.AddWorker(true, 10);
    cluster.Ping(worker);
    cluster.Clock.Advance(std::chrono::seconds(9));
    cluster.Evict();
    cluster.Spawn(1);
    ASSERT_EQ(cluster.Responses.size(), 1);
    ASSERT_EQ(cluster.Responses.back().ActorIds.size(), 1);
    EXPECT_EQ(cluster.Responses.back().ActorIds[0].NodeId(), worker.NodeId());
    cluster.Clock.Advance(std::chrono::seconds(1));
    cluster.Evict();
    cluster.Spawn(1);
    ASSERT_EQ(cluster.Responses.size(), 2);
    EXPECT_TRUE(cluster.Responses.back().ActorIds.empty());
}

TEST(DistributedScheduler, RefreshesPingAndRecoversAfterEvictingEveryNode) {
    TTestCluster cluster;
    const auto first = cluster.AddWorker(true, 10);
    const auto second = cluster.AddWorker(false, 9);
    cluster.Ping(first);
    cluster.Ping(second);
    cluster.Clock.Advance(std::chrono::seconds(5));
    cluster.Ping(first);
    cluster.Clock.Advance(std::chrono::seconds(5));
    cluster.Evict();
    cluster.Requests.clear();
    cluster.Spawn(2);
    ASSERT_TRUE(cluster.Requests.empty());
    EXPECT_EQ(cluster.Responses.back().ActorIds, std::vector<TActorId>{first});
    cluster.Clock.Advance(std::chrono::seconds(5));
    cluster.Evict();
    cluster.Spawn(1);
    ASSERT_EQ(cluster.Responses.size(), 2);
    EXPECT_TRUE(cluster.Responses.back().ActorIds.empty());
    cluster.Ping(second);
    cluster.Spawn(1);
    ASSERT_EQ(cluster.Responses.size(), 3);
    ASSERT_EQ(cluster.Responses.back().ActorIds.size(), 1);
    EXPECT_EQ(cluster.Responses.back().ActorIds[0].NodeId(), second.NodeId());
}

TEST(DistributedScheduler, DoesNotAllocateOnExpiredNodesBetweenPeriodicChecks) {
    TTestCluster cluster;
    cluster.Ping(cluster.AddWorker(true, 10));
    cluster.Clock.Advance(std::chrono::seconds(10));
    cluster.Spawn(1);
    ASSERT_EQ(cluster.Responses.size(), 1);
    EXPECT_TRUE(cluster.Responses.back().ActorIds.empty());
    EXPECT_TRUE(cluster.Requests.empty());
}

TEST(DistributedScheduler, EmptyAndZeroCountRequestsDoNotLeakCollectors) {
    TTestCluster cluster;
    const auto before = cluster.Leader.ActorsSize();
    cluster.Spawn(1);
    ASSERT_EQ(cluster.Responses.size(), 1);
    EXPECT_TRUE(cluster.Responses.back().ActorIds.empty());
    EXPECT_EQ(cluster.Leader.ActorsSize(), before);
    cluster.Ping(cluster.AddWorker(true, 10));
    const auto withWorker = cluster.Leader.ActorsSize();
    cluster.Spawn(0);
    ASSERT_EQ(cluster.Responses.size(), 2);
    EXPECT_TRUE(cluster.Responses.back().ActorIds.empty());
    EXPECT_TRUE(cluster.Requests.empty());
    EXPECT_EQ(cluster.Leader.ActorsSize(), withWorker);
}

TEST(DistributedScheduler, HeartbeatsAdvertiseLocalSchedulersAndAllowAllocation) {
    for (TNodeId leaderId : {1, 2}) {
        SCOPED_TRACE(leaderId);
        TTestCluster cluster(leaderId);
        const auto first = cluster.Leader.RegisterWellKnown(
            static_cast<TLocalActorId>(EWellKnownActors::LocalScheduler),
            std::unique_ptr<IActor>(CreateLocalScheduler(leaderId, 1, std::make_shared<TRuntimeResources>())));
        const auto second = cluster.Follower.RegisterWellKnown(
            static_cast<TLocalActorId>(EWellKnownActors::LocalScheduler),
            std::unique_ptr<IActor>(CreateLocalScheduler(leaderId, 1, std::make_shared<TRuntimeResources>())));
        const auto deadline = NNet::TClock::now() + std::chrono::seconds(10);
        do {
            cluster.Spawn(5);
        } while (cluster.Responses.back().ActorIds.size() < 2 && NNet::TClock::now() < deadline);
        ASSERT_TRUE(cluster.Responses.back().Error.empty());
        const auto& placement = cluster.Responses.back().ActorIds;
        EXPECT_EQ((std::unordered_set<TActorId>(placement.begin(), placement.end())),
            (std::unordered_set<TActorId>{first, second}));
        // Both pingers run by now.
        const auto leaderActors = cluster.Leader.ActorsSize();
        const auto followerActors = cluster.Follower.ActorsSize();

        cluster.Responses.clear();
        cluster.BeginAllocation(5);
        cluster.AwaitResponses(1);
        ASSERT_EQ(cluster.Responses.size(), 1);
        ASSERT_TRUE(cluster.Responses.back().Error.empty());
        const auto& actors = cluster.Responses.back().ActorIds;
        ASSERT_EQ(actors.size(), 5);
        EXPECT_EQ((std::unordered_set<TActorId>(actors.begin(), actors.end())).size(), 5);
        size_t onLeader = 0;
        size_t onFollower = 0;
        for (const auto actor : actors) {
            onLeader += actor.NodeId() == first.NodeId();
            onFollower += actor.NodeId() == second.NodeId();
            EXPECT_NE(actor, first);
            EXPECT_NE(actor, second);
            cluster.Follower.Send<TPoison>(cluster.Client, actor, TPoison{});
        }
        EXPECT_GE(onLeader, 2);
        EXPECT_GE(onFollower, 2);
        cluster.PumpUntil([&] {
            return cluster.Leader.ActorsSize() == leaderActors && cluster.Follower.ActorsSize() == followerActors;
        });
        EXPECT_EQ(cluster.Leader.ActorsSize(), leaderActors);
        EXPECT_EQ(cluster.Follower.ActorsSize(), followerActors);
    }
}

TEST(DistributedScheduler, LocalSchedulerCreatesIndependentActors) {
    TTestCluster cluster;
    const auto local = cluster.Follower.RegisterWellKnown(
        static_cast<TLocalActorId>(EWellKnownActors::LocalScheduler),
        std::unique_ptr<IActor>(CreateLocalScheduler(
            cluster.LeaderScheduler.NodeId(), 1000, std::make_shared<TRuntimeResources>())));
    // Its first run starts its pinger.
    cluster.Spawn(0, local);
    const auto before = cluster.Follower.ActorsSize();
    for (uint32_t count : {0, 1, 3}) {
        SCOPED_TRACE(count);
        cluster.Spawn(count, local);
        ASSERT_FALSE(cluster.Responses.empty());
        const auto& actors = cluster.Responses.back().ActorIds;
        ASSERT_EQ(actors.size(), count);
        EXPECT_EQ(cluster.Follower.ActorsSize(), before + count);
        std::set<std::string> unique;
        for (const auto& actor : actors) {
            EXPECT_TRUE(unique.insert(actor.ToString()).second);
            cluster.Follower.Send<TPoison>(cluster.Client, actor, TPoison{});
        }
        cluster.PumpUntil([&] {
            return cluster.Follower.ActorsSize() == before;
        });
        EXPECT_EQ(cluster.Follower.ActorsSize(), before);
    }
}

TEST(DistributedSerialization, AllocationErrorRoundTrip) {
    TSpawnComputeActorResponse original{
        .Error = std::string("failure\0details", 15),
    };
    TSpawnComputeActorResponse decoded;
    Decode(decoded, Encode(original));
    EXPECT_EQ(decoded.Error, original.Error);
    auto invalid = Encode(original);
    Replace(invalid, 4, std::numeric_limits<uint32_t>::max());
    EXPECT_THROW(Decode(decoded, invalid), std::runtime_error);
}

TEST(DistributedSerialization, ComputeErrorRoundTrip) {
    TComputeError original{.Message = std::string("bad\0graph", 9)};
    const auto bytes = Encode(original);
    TComputeError decoded;
    Decode(decoded, bytes);
    EXPECT_EQ(decoded.Message, original.Message);
    ExpectPrefixesAndTrailingByteRefused<TComputeError>(bytes);
}

TEST(DistributedSerialization, TaskGraphMessageRoundTrip) {
    EXPECT_FALSE(is_local_message_v<TTaskGraphMessage>);
    TTaskGraphMessage original{
        .Spec = std::string("spec\0bytes", 10),
        .KernelImage = std::string("kernel\0image", 12),
        .Endpoints = {
            {.Id = 1, .Kind = ERemoteEndpointKind::Sink, .PeerActor = TActorId(2, 123, 4), .PeerTaskId = 7},
            {.Id = std::numeric_limits<uint64_t>::max(), .Kind = ERemoteEndpointKind::Source,
                .PeerActor = TActorId(5, 0, 6), .PeerTaskId = 8},
            {.Id = 3, .Kind = ERemoteEndpointKind::FilterSink, .PeerActor = TActorId(2, 9, 4), .PeerTaskId = 4},
            {.Id = 4, .Kind = ERemoteEndpointKind::FilterSource, .PeerActor = TActorId(1, 9, 4), .PeerTaskId = 3},
            {.Id = 5, .Kind = ERemoteEndpointKind::CteSink, .PeerActor = TActorId(2, 9, 4), .PeerTaskId = 6},
            {.Id = 6, .Kind = ERemoteEndpointKind::CteSource, .PeerActor = TActorId(1, 9, 4), .PeerTaskId = 5},
        },
    };
    const auto bytes = Encode(original);
    TTaskGraphMessage decoded;
    Decode(decoded, bytes);
    EXPECT_EQ(decoded.Spec, original.Spec);
    EXPECT_EQ(decoded.KernelImage, original.KernelImage);
    ASSERT_EQ(decoded.Endpoints.size(), original.Endpoints.size());
    for (size_t i = 0; i < original.Endpoints.size(); ++i) {
        EXPECT_EQ(decoded.Endpoints[i].Id, original.Endpoints[i].Id);
        EXPECT_EQ(decoded.Endpoints[i].Kind, original.Endpoints[i].Kind);
        EXPECT_EQ(decoded.Endpoints[i].PeerActor, original.Endpoints[i].PeerActor);
        EXPECT_EQ(decoded.Endpoints[i].PeerTaskId, original.Endpoints[i].PeerTaskId);
    }
    ExpectPrefixesAndTrailingByteRefused<TTaskGraphMessage>(bytes);
    // The kind of the first endpoint follows the spec, the image, the endpoint count and its id.
    auto invalid = bytes;
    invalid[4 + original.Spec.size() + 4 + original.KernelImage.size() + 4 + 8] = 6;
    EXPECT_THROW(Decode(decoded, invalid), std::runtime_error);
}

TEST(DistributedSerialization, WatermarkMessageRoundTrip) {
    EXPECT_FALSE(is_local_message_v<TWatermarkMessage>);
    TWatermarkMessage original{
        .DstTaskId = 17,
        .Seq = 3,
        .Time = std::numeric_limits<uint64_t>::max(),
        .Idle = true,
        .Dropped = {.Late = 1, .LateWindow = 2, .Duplicate = 3},
        .Age = std::numeric_limits<uint64_t>::max(),
    };
    const auto bytes = Encode(original);
    TWatermarkMessage decoded;
    Decode(decoded, bytes);
    EXPECT_EQ(decoded.DstTaskId, original.DstTaskId);
    EXPECT_EQ(decoded.Seq, original.Seq);
    EXPECT_EQ(decoded.Time, original.Time);
    EXPECT_EQ(decoded.Idle, original.Idle);
    EXPECT_EQ(decoded.Dropped.Late, original.Dropped.Late);
    EXPECT_EQ(decoded.Dropped.LateWindow, original.Dropped.LateWindow);
    EXPECT_EQ(decoded.Dropped.Duplicate, original.Dropped.Duplicate);
    EXPECT_EQ(decoded.Age, original.Age);
    ExpectPrefixesAndTrailingByteRefused<TWatermarkMessage>(bytes);
    // Idle follows the task id, the seq and the time.
    auto invalid = bytes;
    invalid[24] = 2;
    EXPECT_THROW(Decode(decoded, invalid), std::runtime_error);
}

TEST(DistributedSerialization, FilterPartialRoundTrip) {
    EXPECT_FALSE(is_local_message_v<TFilterPartial>);
    for (const bool bloom : {false, true}) {
        SCOPED_TRACE(bloom);
        TFilterPartial original{.DstTaskId = 17, .Partial = {
            .Hashes = {0, 5, std::numeric_limits<uint64_t>::max()},
            .KeyRanges = {{.Min = -3, .Max = 7}, {}},
            .ExactSetOverflowed = bloom,
            .BuildRows = 1000,
            .Producers = 3,
        }};
        if (bloom) {
            original.Partial.BloomWords = {1, 2, 4, 8, 16, 32, 64, 128};
        }
        const auto bytes = Encode(original);
        TFilterPartial decoded;
        Decode(decoded, bytes);
        EXPECT_EQ(decoded.DstTaskId, 17u);
        EXPECT_EQ(decoded.Partial.Hashes, original.Partial.Hashes);
        EXPECT_EQ(decoded.Partial.BloomWords, original.Partial.BloomWords);
        ASSERT_EQ(decoded.Partial.KeyRanges.size(), 2u);
        EXPECT_EQ(decoded.Partial.KeyRanges[0].Min, -3);
        EXPECT_EQ(decoded.Partial.KeyRanges[0].Max, 7);
        EXPECT_GT(decoded.Partial.KeyRanges[1].Min, decoded.Partial.KeyRanges[1].Max);
        EXPECT_EQ(decoded.Partial.ExactSetOverflowed, bloom);
        EXPECT_EQ(decoded.Partial.BuildRows, 1000u);
        EXPECT_EQ(decoded.Partial.Producers, 3u);
        ExpectPrefixesAndTrailingByteRefused<TFilterPartial>(bytes);
        // The overflow flag follows the task id, the producers and the build rows.
        auto invalid = bytes;
        invalid[8 + 4 + 8] = 2;
        EXPECT_THROW(Decode(decoded, invalid), std::runtime_error);
    }
}

TEST(DistributedAllocation, NoNodesIsAnExplicitErrorAndZeroCountSucceeds) {
    TTestCluster cluster;
    cluster.Spawn(1);
    ASSERT_EQ(cluster.Responses.size(), 1);
    EXPECT_FALSE(cluster.Responses.back().Error.empty());
    EXPECT_TRUE(cluster.Responses.back().ActorIds.empty());
    cluster.Spawn(0);
    ASSERT_EQ(cluster.Responses.size(), 2);
    EXPECT_TRUE(cluster.Responses.back().Error.empty());
    EXPECT_TRUE(cluster.Responses.back().ActorIds.empty());
}

TEST(DistributedAllocation, FailureStopsAllActorsAlreadyReported) {
    TTestCluster cluster;
    const auto first = cluster.AddWorker(true, 10);
    const auto second = cluster.AddWorker(false, 9);
    cluster.Worker(second).Error = "worker failed";
    cluster.Ping(first);
    cluster.Ping(second);
    cluster.BeginAllocation(4);
    cluster.AwaitResponses(1);
    ASSERT_EQ(cluster.Responses.size(), 1);
    EXPECT_EQ(cluster.Responses.back().Error, "worker failed");
    EXPECT_TRUE(cluster.Responses.back().ActorIds.empty());
    cluster.PumpUntil([&] {
        return cluster.Worker(first).LastResponse && cluster.Worker(first).Resources->UsedSlots.load() == 0;
    });
    EXPECT_EQ(cluster.Worker(first).Resources->UsedSlots.load(), 0);
}

TEST(DistributedAllocation, CollectorAnswersAnErrorAtOnceAndStopsTheActorsOfALateReply) {
    TTestCluster cluster;
    const auto first = cluster.AddWorker(true, 10);
    const auto second = cluster.AddWorker(false, 9);
    cluster.Worker(first).Error = "worker failed";
    cluster.Worker(second).DropReply = true;
    cluster.Ping(first);
    cluster.Ping(second);
    const auto before = cluster.Follower.ActorsSize();
    cluster.BeginAllocation(2);
    cluster.AwaitResponses(1);
    ASSERT_EQ(cluster.Responses.size(), 1);
    EXPECT_FALSE(cluster.Responses.back().Error.empty());
    cluster.PumpUntil([&] {
        return cluster.Worker(second).LastResponse.has_value();
    });
    ASSERT_TRUE(cluster.Worker(second).LastResponse.has_value());
    EXPECT_EQ(cluster.Worker(second).Resources->UsedSlots.load(), 1);
    EXPECT_EQ(cluster.Follower.ActorsSize(), before + 2);
    cluster.Reply(second, *cluster.Worker(second).LastResponse);
    cluster.PumpUntil([&] {
        return cluster.Follower.ActorsSize() == before;
    });
    EXPECT_EQ(cluster.Worker(second).Resources->UsedSlots.load(), 0);
    EXPECT_EQ(cluster.Follower.ActorsSize(), before);
    EXPECT_EQ(cluster.Responses.size(), 1);
}

TEST(DistributedAllocation, CollectorStopsTheActorsOfAReplyThatFollowsAnotherNodesError) {
    TTestCluster cluster;
    // The error comes from the collector's own node, so it usually comes before the remote reply;
    // in either order the reply's actors stop.
    const auto failing = cluster.AddWorker(false, 9);
    const auto replying = cluster.AddWorker(true, 10);
    cluster.Worker(failing).Error = "worker failed";
    cluster.Ping(failing);
    cluster.Ping(replying);
    const auto leaderBefore = cluster.Leader.ActorsSize();
    const auto followerBefore = cluster.Follower.ActorsSize();
    cluster.BeginAllocation(2);
    cluster.AwaitResponses(1);
    ASSERT_EQ(cluster.Responses.size(), 1);
    EXPECT_EQ(cluster.Responses.back().Error, "worker failed");
    cluster.PumpUntil([&] {
        return cluster.Worker(replying).LastResponse && cluster.Leader.ActorsSize() == leaderBefore
            && cluster.Follower.ActorsSize() == followerBefore;
    });
    ASSERT_TRUE(cluster.Worker(replying).LastResponse.has_value());
    EXPECT_EQ(cluster.Worker(replying).LastResponse->ActorIds.size(), 1);
    EXPECT_EQ(cluster.Worker(replying).Resources->UsedSlots.load(), 0);
    EXPECT_EQ(cluster.Leader.ActorsSize(), leaderBefore);
    EXPECT_EQ(cluster.Follower.ActorsSize(), followerBefore);
}

TEST(DistributedAllocation, DuplicateRepliesDoNotReplaceAMissingNode) {
    TTestCluster cluster;
    const auto first = cluster.AddWorker(true, 10);
    const auto second = cluster.AddWorker(false, 9);
    cluster.Worker(first).DuplicateReply = true;
    cluster.Worker(second).DropReply = true;
    cluster.Ping(first);
    cluster.Ping(second);
    const auto collector = cluster.BeginAllocation(2);
    cluster.PumpUntil([&] {
        return cluster.Worker(first).LastResponse && cluster.Worker(second).LastResponse;
    });
    ASSERT_TRUE(cluster.Worker(first).LastRequest.has_value());
    EXPECT_TRUE(cluster.Responses.empty());
    cluster.Clock.Advance(std::chrono::seconds(5));
    // From the first node: behind both of its replies on the connection, so the collector has
    // taken them when it wakes.
    cluster.Leader.Send<TWakeUp>(cluster.Client, collector, TWakeUp{});
    cluster.AwaitResponses(1);
    ASSERT_EQ(cluster.Responses.size(), 1);
    EXPECT_EQ(cluster.Responses.back().Error, "compute actor allocation timed out");
    cluster.PumpUntil([&] {
        return cluster.Worker(first).Resources->UsedSlots.load() == 0;
    });
    EXPECT_EQ(cluster.Worker(first).Resources->UsedSlots.load(), 0);
    cluster.Reply(second, *cluster.Worker(second).LastResponse);
    cluster.PumpUntil([&] {
        return cluster.Worker(second).Resources->UsedSlots.load() == 0;
    });
    EXPECT_EQ(cluster.Worker(second).Resources->UsedSlots.load(), 0);
    EXPECT_EQ(cluster.Responses.size(), 1);
}

TEST(DistributedAllocation, DuplicateSuccessfulReplyDoesNotStopAllocatedActors) {
    TTestCluster cluster;
    const auto worker = cluster.AddWorker(true, 10);
    cluster.Ping(worker);
    cluster.BeginAllocation(2);
    cluster.AwaitResponses(1);
    ASSERT_EQ(cluster.Responses.size(), 1);
    EXPECT_TRUE(cluster.Responses.back().Error.empty());
    cluster.Reply(worker, *cluster.Worker(worker).LastResponse);
    cluster.PumpFor(std::chrono::milliseconds(20));
    EXPECT_EQ(cluster.Responses.size(), 1);
    EXPECT_EQ(cluster.Worker(worker).Resources->UsedSlots.load(), 2);
    for (const auto actor : cluster.Responses.back().ActorIds) {
        cluster.Follower.Send<TPoison>(cluster.Client, actor, TPoison{});
    }
    cluster.PumpUntil([&] {
        return cluster.Worker(worker).Resources->UsedSlots.load() == 0;
    });
    EXPECT_EQ(cluster.Worker(worker).Resources->UsedSlots.load(), 0);
}

TEST(DistributedAllocation, MalformedReplyIsAnErrorAndReleasesItsActors) {
    TTestCluster cluster;
    const auto worker = cluster.AddWorker(true, 10);
    cluster.Worker(worker).MalformedCount = true;
    cluster.Ping(worker);
    cluster.BeginAllocation(3);
    cluster.AwaitResponses(1);
    ASSERT_EQ(cluster.Responses.size(), 1);
    EXPECT_EQ(cluster.Responses.back().Error, "invalid compute actor allocation response");
    EXPECT_TRUE(cluster.Responses.back().ActorIds.empty());
    cluster.PumpUntil([&] {
        return cluster.Worker(worker).Resources->UsedSlots.load() == 0;
    });
    EXPECT_EQ(cluster.Worker(worker).Resources->UsedSlots.load(), 0);
}

TEST(DistributedAllocation, DeadlineIsCheckedWhenTheReplyArrives) {
    TTestCluster cluster;
    const auto worker = cluster.AddWorker(true, 10);
    cluster.Worker(worker).DropReply = true;
    cluster.Ping(worker);
    cluster.BeginAllocation(1);
    cluster.PumpUntil([&] {
        return cluster.Worker(worker).LastResponse.has_value();
    });
    ASSERT_TRUE(cluster.Worker(worker).LastResponse.has_value());
    EXPECT_TRUE(cluster.Responses.empty());
    cluster.Clock.Advance(std::chrono::seconds(5));
    cluster.Reply(worker, *cluster.Worker(worker).LastResponse);
    cluster.AwaitResponses(1);
    ASSERT_EQ(cluster.Responses.size(), 1);
    EXPECT_EQ(cluster.Responses.back().Error, "compute actor allocation timed out");
    cluster.PumpUntil([&] {
        return cluster.Worker(worker).Resources->UsedSlots.load() == 0;
    });
    EXPECT_EQ(cluster.Worker(worker).Resources->UsedSlots.load(), 0);
}

TEST(DistributedAllocation, CollectorCreatesActorsWithoutSchedulerParticipation) {
    TTestCluster cluster;
    const auto first = cluster.AddWorker(true, 10);
    const auto second = cluster.AddWorker(false, 9);
    cluster.Follower.Register(std::unique_ptr<IActor>(CreateActorsCollector(
        cluster.Client, {first, second}, 5, &cluster.Clock)));
    cluster.AwaitResponses(1);
    ASSERT_EQ(cluster.Responses.size(), 1);
    EXPECT_TRUE(cluster.Responses.back().Error.empty());
    EXPECT_EQ(cluster.Responses.back().ActorIds.size(), 5);
    EXPECT_EQ(cluster.Worker(first).Resources->UsedSlots.load(), 3);
    EXPECT_EQ(cluster.Worker(second).Resources->UsedSlots.load(), 2);
    // Each node gets its request; the local one may come first.
    EXPECT_EQ((std::unordered_set<TActorId>(cluster.Requests.begin(), cluster.Requests.end())),
        (std::unordered_set<TActorId>{first, second}));
    EXPECT_EQ(cluster.Requests.size(), 2u);
}

TEST(DistributedAllocation, CollectorAnswersATimeoutAtOnceAndStopsTheActorsOfALateReply) {
    TTestCluster cluster;
    const auto first = cluster.AddWorker(true, 10);
    const auto second = cluster.AddWorker(false, 9);
    cluster.Worker(second).DropReply = true;
    cluster.Ping(first);
    cluster.Ping(second);
    const auto before = cluster.Follower.ActorsSize();
    const auto collector = cluster.BeginAllocation(2);
    cluster.PumpUntil([&] {
        return cluster.Worker(first).LastResponse && cluster.Worker(second).LastResponse;
    });
    EXPECT_TRUE(cluster.Responses.empty());
    EXPECT_EQ(cluster.Follower.ActorsSize(), before + 2);
    cluster.Clock.Advance(std::chrono::seconds(5));
    cluster.Wake(collector);
    cluster.AwaitResponses(1);
    ASSERT_EQ(cluster.Responses.size(), 1);
    EXPECT_EQ(cluster.Responses.back().Error, "compute actor allocation timed out");
    cluster.PumpUntil([&] {
        return cluster.Worker(first).Resources->UsedSlots.load() == 0;
    });
    EXPECT_EQ(cluster.Follower.ActorsSize(), before + 2);
    EXPECT_EQ(cluster.Worker(first).Resources->UsedSlots.load(), 0);
    EXPECT_EQ(cluster.Worker(second).Resources->UsedSlots.load(), 1);
    cluster.Reply(second, *cluster.Worker(second).LastResponse);
    cluster.PumpUntil([&] {
        return cluster.Follower.ActorsSize() == before;
    });
    EXPECT_EQ(cluster.Worker(second).Resources->UsedSlots.load(), 0);
    EXPECT_EQ(cluster.Follower.ActorsSize(), before);
    EXPECT_EQ(cluster.Responses.size(), 1);
}

TEST(DistributedAllocation, CollectorStopsWaitingForALateReplyAfterItsBound) {
    TTestCluster cluster;
    const auto first = cluster.AddWorker(true, 10);
    const auto second = cluster.AddWorker(false, 9);
    cluster.Worker(first).Error = "worker failed";
    cluster.Worker(second).DropReply = true;
    cluster.Ping(first);
    cluster.Ping(second);
    const auto collector = cluster.BeginAllocation(2);
    cluster.AwaitResponses(1);
    ASSERT_EQ(cluster.Responses.size(), 1);
    cluster.PumpUntil([&] {
        return cluster.Worker(second).LastResponse.has_value();
    });
    const auto waiting = cluster.Follower.ActorsSize();
    cluster.Clock.Advance(CollectorDrainTimeout - std::chrono::milliseconds(1));
    cluster.Wake(collector);
    cluster.PumpFor(std::chrono::milliseconds(20));
    EXPECT_EQ(cluster.Follower.ActorsSize(), waiting);
    cluster.Clock.Advance(std::chrono::milliseconds(1));
    cluster.Wake(collector);
    cluster.PumpUntil([&] {
        return cluster.Follower.ActorsSize() == waiting - 1;
    });
    EXPECT_EQ(cluster.Follower.ActorsSize(), waiting - 1);
    EXPECT_EQ(cluster.Responses.size(), 1);
}

TEST(DistributedAllocation, EmptyAndInvalidPlacementsDoNotCreateActors) {
    for (uint32_t count : {0, 1}) {
        TTestCluster cluster;
        const auto before = cluster.Follower.ActorsSize();
        cluster.Follower.Register(std::unique_ptr<IActor>(CreateActorsCollector(
            cluster.Client, {}, count, &cluster.Clock)));
        cluster.AwaitResponses(1);
        ASSERT_EQ(cluster.Responses.size(), 1);
        EXPECT_EQ(cluster.Responses.back().Error.empty(), count == 0);
        cluster.PumpUntil([&] {
            return cluster.Follower.ActorsSize() == before;
        });
        EXPECT_EQ(cluster.Follower.ActorsSize(), before);
    }
    TTestCluster cluster;
    const auto worker = cluster.AddWorker(true, 10);
    const auto before = cluster.Follower.ActorsSize();
    cluster.Follower.Register(std::unique_ptr<IActor>(CreateActorsCollector(
        cluster.Client, {worker, worker}, 2, &cluster.Clock)));
    cluster.AwaitResponses(1);
    ASSERT_EQ(cluster.Responses.size(), 1);
    EXPECT_EQ(cluster.Responses.back().Error, "invalid local scheduler placement");
    cluster.PumpUntil([&] {
        return cluster.Follower.ActorsSize() == before;
    });
    EXPECT_TRUE(cluster.Requests.empty());
    EXPECT_EQ(cluster.Follower.ActorsSize(), before);
}

TEST(DistributedAllocation, LocalSchedulerAllowsOversubscription) {
    TTestCluster cluster;
    const auto local = cluster.Follower.RegisterWellKnown(
        static_cast<TLocalActorId>(EWellKnownActors::LocalScheduler),
        std::unique_ptr<IActor>(CreateLocalScheduler(
            cluster.LeaderScheduler.NodeId(), 1000, std::make_shared<TRuntimeResources>())));
    // Its first run starts its pinger.
    cluster.Spawn(0, local);
    cluster.Responses.clear();
    const auto before = cluster.Follower.ActorsSize();
    cluster.Spawn(32, local);
    ASSERT_EQ(cluster.Responses.size(), 1);
    EXPECT_TRUE(cluster.Responses.back().Error.empty());
    EXPECT_EQ(cluster.Responses.back().ActorIds.size(), 32);
    EXPECT_EQ(cluster.Follower.ActorsSize(), before + 32);
    for (const auto actor : cluster.Responses.back().ActorIds) {
        cluster.Follower.Send<TPoison>(cluster.Client, actor, TPoison{});
    }
    cluster.PumpUntil([&] {
        return cluster.Follower.ActorsSize() == before;
    });
    EXPECT_EQ(cluster.Follower.ActorsSize(), before);
}

namespace {

// One column, like the row layouts of the sink input connections in these tests.
TRowSet CountedRows(int64_t rows, std::atomic<int>* destroyed) {
    static TColumn column{};
    return TRowSet{
        .ColumnCount = 1,
        .RowCount = rows,
        .Columns = &column,
        .Destroy = CountDestroy,
        .Private = destroyed,
        .RefCount = 1,
    };
}

// remote source -> remote sink, both external: ids 2 and 1, like the pipeline tests above.
NQdb::NScheduler::TGraphSpec RelaySpec(std::vector<NQdb::TValueLayout> layouts = {{.Width = 8}})
{
    using namespace NQdb::NScheduler;
    TGraphSpec spec;
    spec.Connections = {{.RowLayouts = std::move(layouts)}};
    spec.Nodes = {
        {.DebugKind = "source", .Body = TRemoteSourceNode{.Out = {0, 0}}},
        {.DebugKind = "sink", .Body = TRemoteSinkNode{.In = {0, 0}}},
    };
    spec.Edges = {{.Src = 0, .Dst = 1, .Connection = 0}};
    spec.Externals = {{.Id = 1, .Node = 1}, {.Id = 2, .Node = 0}};
    return spec;
}

// The relay sink sends to source 2 of `sinkPeer`; the relay source confirms to sink 1 of `sourcePeer`.
std::vector<TRemoteEndpoint> RelayEndpoints(TActorId sinkPeer = {}, TActorId sourcePeer = {})
{
    return {
        {.Id = 1, .Kind = ERemoteEndpointKind::Sink, .PeerActor = sinkPeer, .PeerTaskId = 2},
        {.Id = 2, .Kind = ERemoteEndpointKind::Source, .PeerActor = sourcePeer, .PeerTaskId = 1},
    };
}

TTaskGraphMessage GraphMessage(
    const NQdb::NScheduler::TGraphSpec& spec,
    std::vector<TRemoteEndpoint> endpoints,
    std::string kernelImage = SerializeKernelImage({}))
{
    return TTaskGraphMessage{
        .Spec = NQdb::NScheduler::SerializeGraphSpec(spec),
        .KernelImage = std::move(kernelImage),
        .Endpoints = std::move(endpoints),
    };
}

constexpr const char* DecimalsPath = QDB_TEST_DATA_DIR "/regtest/cases/decimal_parquet/tables/decimals.parquet";

struct TLoweredFragment {
    NQdb::NScheduler::TGraphSpec Spec;
    std::string KernelImage;
};

// Lowers `sql` over `source` as table t, without a sink.
NQdb::NScheduler::TLoweredPlan LowerSql(
    const std::string& sql, const ITable& source, const NQdb::NScheduler::TSettings& settings,
    TPlanPassOptions options = {.EnableCbo = false})
{
    using namespace NQdb::NScheduler;
    std::istringstream input(sql);
    NSql::TTokenStream tokens(input);
    NSql::TParser parser(TestTypes(), DefaultMaxNesting);
    auto parsed = parser.Parse(tokens);
    if (!parsed) {
        throw std::runtime_error(parsed.error().ToString());
    }
    auto plan = BuildPlan(TestTypes(), TestAnnotation(), *parsed, [&](NQumir::NAst::TTypeFactory& types, std::string_view) -> std::expected<TOperatorPtr, NQumir::TError> {
        return NQumir::MakeIntrusive<TSourceOperator>(
            types, std::shared_ptr<const ITable>(std::shared_ptr<const ITable>(), &source), "t");
    });
    if (!plan) {
        throw std::runtime_error(plan.error().ToString());
    }
    auto root = *plan;
    options.Annotation = TestAnnotation();
    ApplyPlanPasses(TestTypes(), root, options);
    return LowerPlanToGraph(root, SharedTestTypes(), settings, nullptr, options.Annotation);
}

struct TNoSink : ISink {
    void Write(const TRowSet&) override
    {}
};

// `sql` lowered over decimals.parquet as table t, with a sink, to be split
// into fragments.
struct TSplitQuery {
    TSplitQuery(const std::string& sql, const NQdb::NScheduler::TSettings& settings,
        TPlanPassOptions options = {.EnableCbo = false})
        : Lowered(LowerSql(sql, Source, settings, options))
    {
        AttachSink(Lowered, Sink);
    }

    NQdb::NScheduler::TSplitPlan Partition(size_t fragments)
    {
        NQdb::NScheduler::TPartitioner partitioner(Unwrap(Lowered.Graph->Seal()), fragments);
        partitioner.Do();
        return partitioner.TakePlan();
    }

    TParquetFile Source{DecimalsPath};
    TNoSink Sink;
    NQdb::NScheduler::TLoweredPlan Lowered;
};

// Lowers `sql` over `source` as table t and turns the query's sink writer into remote
// sink 1. The kernels are compiled only into the image.
TLoweredFragment LowerFragment(const std::string& sql, const ITable& source)
{
    using namespace NQdb::NScheduler;
    // One scan task keeps the file order.
    TSettings settings;
    settings.ScanSplit.Strategy = EScanSplitStrategy::SerialRead;
    settings.ScanSplit.MaxScanTasks = 1;
    TNoSink sink;
    auto lowered = LowerSql(sql, source, settings);
    AttachSink(lowered, sink);
    auto spec = ExtractLoweredGraphSpec(lowered);
    if (!spec) {
        throw std::runtime_error("the lowered graph has nodes without records");
    }
    auto& writer = spec->Nodes.back();
    const auto in = std::get<TSinkWriterNode>(writer.Body).In;
    writer.Body = TRemoteSinkNode{.In = in};
    spec->Externals.push_back({.Id = 1, .Node = static_cast<uint32_t>(spec->Nodes.size() - 1)});
    return {std::move(*spec), SerializeKernelImage(
        CompileKernelImage(lowered.Kernels, *lowered.Annotation.Modules))};
}

// LowerFragment over decimals.parquet.
TLoweredFragment LowerFragment(const std::string& sql)
{
    TParquetFile source(DecimalsPath);
    return LowerFragment(sql, source);
}

// Plays the query actor: counts what the compute actor reports.
class TOrchestratorProbe : public IActor {
public:
    TOrchestratorProbe(int& statuses, std::vector<std::string>& errors)
        : Statuses_(statuses)
        , Errors_(errors)
    {}

    void Receive(TMessageId messageId, TBlob blob, TActorContext::TPtr) override {
        auto lock = ProbeWrite();
        if (!lock) {
            return;
        }
        if (messageId == TComputeStatus::MessageId) {
            ++Statuses_;
        } else {
            ASSERT_EQ(messageId, TComputeError::MessageId);
            Errors_.push_back(ReadMessage<TComputeError>(blob).Message);
        }
    }

private:
    int& Statuses_;
    std::vector<std::string>& Errors_;
};

} // namespace

TEST(DistributedAllocation, ComputeActorSendsPeriodicStatus) {
    auto resources = std::make_shared<TRuntimeResources>();
    resources->Scheduler.StatusPeriodMs = 5;
    TTestCluster cluster;
    int statuses = 0;
    std::vector<std::string> errors;
    const auto probe = cluster.Follower.Register(std::make_unique<TOrchestratorProbe>(statuses, errors));
    const auto actor = cluster.SpawnComputeActor(resources, cluster.Follower);
    for (int i = 0; i < 8; ++i) {
        cluster.Pump();
    }
    // No graph, no heartbeat.
    EXPECT_EQ(statuses, 0);

    cluster.Follower.Send<TTaskGraphMessage>(probe, actor, GraphMessage(RelaySpec(), RelayEndpoints()));
    const auto deadline = NNet::TClock::now() + std::chrono::seconds(5);
    while (statuses < 3 && NNet::TClock::now() < deadline) {
        cluster.Pump();
    }
    EXPECT_GE(statuses, 3);

    const auto actors = cluster.Follower.ActorsSize();
    cluster.Follower.Send<TPoison>(probe, actor, TPoison{});
    cluster.PumpUntil([&] {
        return cluster.Follower.ActorsSize() < actors;
    });
    const int stopped = statuses;
    cluster.PumpFor(std::chrono::milliseconds(50));
    EXPECT_EQ(statuses, stopped);
    EXPECT_TRUE(errors.empty());
}

namespace {

// Counts the chunks and confirms a compute actor sends it.
class TTransportProbe : public IActor {
public:
    TTransportProbe(int& chunks, int& confirms)
        : Chunks_(chunks)
        , Confirms_(confirms)
    {}

    void Receive(TMessageId messageId, TBlob, TActorContext::TPtr) override {
        auto lock = ProbeWrite();
        if (!lock) {
            return;
        }
        if (messageId == TDataChunk::MessageId) {
            ++Chunks_;
        } else if (messageId == TDataConfirm::MessageId) {
            ++Confirms_;
        }
    }

private:
    int& Chunks_;
    int& Confirms_;
};

} // namespace

TEST(DistributedAllocation, ComputeActorUsesTheTransportSettings) {
    auto resources = std::make_shared<TRuntimeResources>();
    resources->Transport.WindowChunks = 1;
    TTestCluster cluster;
    int chunks = 0;
    int confirms = 0;
    const auto peer = cluster.Follower.Register(std::make_unique<TTransportProbe>(chunks, confirms));
    const auto actor = cluster.SpawnComputeActor(resources, cluster.Follower);
    cluster.Follower.Send<TTaskGraphMessage>(peer, actor, GraphMessage(RelaySpec(), RelayEndpoints(peer, peer)));
    auto pumpUntil = [&](auto done) {
        const auto deadline = NNet::TClock::now() + std::chrono::seconds(5);
        while (!done() && NNet::TClock::now() < deadline) {
            cluster.Pump();
        }
    };

    // The relay sink may leave one chunk unconfirmed; the source inbox holds exactly one.
    std::atomic<int> destroyed = 0;
    cluster.Follower.Send<TDataChunk>(peer, actor, TDataChunk(2, 1, {CountedRows(3, &destroyed)}));
    pumpUntil([&] { return chunks == 1 && confirms == 1; });
    ASSERT_EQ(chunks, 1);
    cluster.Follower.Send<TDataChunk>(peer, actor, TDataChunk(2, 2, {CountedRows(3, &destroyed)}));
    cluster.PumpFor(std::chrono::milliseconds(200));
    EXPECT_EQ(chunks, 1);

    cluster.Follower.Send<TDataConfirm>(peer, actor, TDataConfirm{.SinkId = 1, .LastApplied = 1});
    pumpUntil([&] { return chunks == 2; });
    EXPECT_EQ(chunks, 2);

    cluster.Follower.Send<TPoison>(peer, actor, TPoison{});
    cluster.Pump();
}

TEST(DistributedAllocation, ComputeActorReportsErrorsToTheQueryActor) {
    auto resources = std::make_shared<TRuntimeResources>();
    resources->Scheduler.StatusPeriodMs = 5;
    TTestCluster cluster;
    int statuses = 0;
    std::vector<std::string> errors;
    const auto probe = cluster.Follower.Register(std::make_unique<TOrchestratorProbe>(statuses, errors));
    const auto actor = cluster.SpawnComputeActor(resources, cluster.Follower);

    auto bad = RelayEndpoints();
    bad.push_back({.Id = 7, .Kind = ERemoteEndpointKind::Sink});
    cluster.Follower.Send<TTaskGraphMessage>(probe, actor, GraphMessage(RelaySpec(), bad));
    cluster.PumpUntil([&] {
        return !errors.empty();
    });
    ASSERT_EQ(errors.size(), 1);
    EXPECT_NE(errors[0].find("no external node with id 7"), std::string::npos);

    // The first status comes once the graph runs.
    cluster.Follower.Send<TTaskGraphMessage>(probe, actor, GraphMessage(RelaySpec(), RelayEndpoints()));
    cluster.PumpUntil([&] {
        return statuses > 0;
    });
    ASSERT_GT(statuses, 0);
    EXPECT_EQ(errors.size(), 1);

    // Unknown tasks: a chunk (its row set must be released), a finish and a confirm.
    std::atomic<int> destroyed = 0;
    cluster.Follower.Send<TDataChunk>(probe, actor, TDataChunk(99, 1, {CountedRows(3, &destroyed)}));
    cluster.Follower.Send<TFinish>(probe, actor, TFinish{.DstTaskId = 99});
    cluster.Follower.Send<TDataConfirm>(probe, actor, TDataConfirm{.SinkId = 99, .LastApplied = 1});
    cluster.PumpUntil([&] {
        return errors.size() >= 4 && destroyed.load() == 1;
    });
    ASSERT_EQ(errors.size(), 4);
    EXPECT_NE(errors[1].find("unknown task 99"), std::string::npos);
    EXPECT_NE(errors[2].find("finish"), std::string::npos);
    EXPECT_NE(errors[3].find("confirm"), std::string::npos);
    EXPECT_EQ(destroyed.load(), 1);

    // A started graph keeps a context in the actor: stop it before the system goes.
    cluster.Follower.Send<TPoison>(probe, actor, TPoison{});
    cluster.Pump();
}

TEST(DistributedAllocation, ComputeActorRejectsASecondGraph) {
    auto resources = std::make_shared<TRuntimeResources>();
    TTestCluster cluster;
    int statuses = 0;
    std::vector<std::string> errors;
    const auto probe = cluster.Follower.Register(std::make_unique<TOrchestratorProbe>(statuses, errors));
    const auto actor = cluster.SpawnComputeActor(resources, cluster.Follower);
    cluster.Follower.Send<TTaskGraphMessage>(probe, actor, GraphMessage(RelaySpec(), RelayEndpoints()));
    cluster.Pump();
    cluster.Follower.Send<TTaskGraphMessage>(probe, actor, GraphMessage(RelaySpec(), RelayEndpoints()));
    cluster.PumpUntil([&] {
        return !errors.empty();
    });
    ASSERT_EQ(errors.size(), 1u);
    EXPECT_NE(errors[0].find("already started"), std::string::npos);

    cluster.Follower.Send<TPoison>(probe, actor, TPoison{});
    cluster.Pump();
}

TEST(DistributedAllocation, ComputeActorReportsGraphsItCannotBuild) {
    using namespace NQdb::NScheduler;
    auto resources = std::make_shared<TRuntimeResources>();
    resources->Scheduler.StatusPeriodMs = 5;
    TTestCluster cluster;
    int statuses = 0;
    std::vector<std::string> errors;
    const auto probe = cluster.Follower.Register(std::make_unique<TOrchestratorProbe>(statuses, errors));
    const auto actor = cluster.SpawnComputeActor(resources, cluster.Follower);

    auto truncated = GraphMessage(RelaySpec(), RelayEndpoints());
    truncated.Spec.pop_back();
    // A compute actor has no local sink: its results leave through remote sinks.
    auto withSinkWriter = RelaySpec();
    withSinkWriter.Nodes[1].Body = TSinkWriterNode{.In = {0, 0}};
    for (auto message : {truncated, GraphMessage(withSinkWriter, {}), GraphMessage(TGraphSpec{}, {})}) {
        const auto before = errors.size();
        cluster.Follower.Send<TTaskGraphMessage>(probe, actor, std::move(message));
        cluster.PumpUntil([&] {
            return errors.size() > before;
        });
    }
    ASSERT_EQ(errors.size(), 3u);
    EXPECT_NE(errors[0].find("truncated"), std::string::npos);
    EXPECT_NE(errors[1].find("sink writer"), std::string::npos);
    EXPECT_NE(errors[2].find("empty"), std::string::npos);
    for (const auto& error : errors) {
        EXPECT_NE(error.find("cannot start graph"), std::string::npos);
    }

    // Nothing has started, so a valid graph still runs: its first status comes.
    cluster.Follower.Send<TTaskGraphMessage>(probe, actor, GraphMessage(RelaySpec(), RelayEndpoints()));
    cluster.PumpUntil([&] {
        return statuses > 0 || errors.size() > 3;
    });
    EXPECT_GT(statuses, 0) << "the valid graph did not start";
    EXPECT_EQ(errors.size(), 3u);
    cluster.Follower.Send<TPoison>(probe, actor, TPoison{});
    cluster.Pump();
}

TEST(DistributedAllocation, ComputeActorReleasesItsCounterExactlyOnce) {
    auto resources = std::make_shared<TRuntimeResources>();
    {
        TTestCluster cluster;
        auto actor = cluster.Follower.Register(std::unique_ptr<IActor>(CreateComputeActor(resources)));
        EXPECT_EQ(resources->UsedSlots.load(), 1);
        cluster.Follower.Send<TPoison>(cluster.Client, actor, TPoison{});
        cluster.PumpUntil([&] {
            return resources->UsedSlots.load() == 0;
        });
        EXPECT_EQ(resources->UsedSlots.load(), 0);
    }
    EXPECT_EQ(resources->UsedSlots.load(), 0);
    {
        TTestCluster cluster;
        cluster.Follower.Register(std::unique_ptr<IActor>(CreateComputeActor(resources)));
        EXPECT_EQ(resources->UsedSlots.load(), 1);
    }
    EXPECT_EQ(resources->UsedSlots.load(), 0);
}

namespace {

// Spends at least `delay` in each handler and in its destructor.
class TSlowProbe : public IActor {
public:
    TSlowProbe(std::chrono::milliseconds delay, int& received)
        : Delay_(delay)
        , Received_(received)
    {}

    ~TSlowProbe() override
    {
        std::this_thread::sleep_for(Delay_);
    }

    void Receive(TMessageId, TBlob, TActorContext::TPtr) override
    {
        std::this_thread::sleep_for(Delay_);
        if (auto lock = ProbeWrite()) {
            ++Received_;
        }
    }

private:
    std::chrono::milliseconds Delay_;
    int& Received_;
};

} // namespace

// Each handler counts under its message, the teardown on TPoison under TPoison; without
// the counter the actor is left as it is.
TEST(DistributedAllocation, HandlerTimesCountEachHandlerAndTheTeardown) {
    // Declared before the cluster: the actor counts in it until it is destroyed.
    THandlerTimes times;
    TTestCluster cluster;
    constexpr auto delay = std::chrono::milliseconds(2);
    int received = 0;
    const auto before = cluster.Follower.ActorsSize();
    const auto actor = cluster.Follower.Register(std::unique_ptr<IActor>(
        TimeHandlers(&times, "probe", new TSlowProbe(delay, received))));
    for (int i = 0; i < 3; ++i) {
        cluster.Follower.Send<TWakeUp>(cluster.Client, actor, TWakeUp{});
    }
    cluster.Follower.Send<TPoison>(cluster.Client, actor, TPoison{});
    // The teardown counts before the actor leaves ActorsSize().
    cluster.PumpUntil([&] {
        return cluster.Follower.ActorsSize() == before;
    });
    EXPECT_EQ(received, 3);
    const auto& kind = times.Kind("probe");
    ASSERT_EQ(kind.size(), 2u);
    for (const auto [message, count] : {std::pair{TWakeUp::MessageId, 3u}, std::pair{TPoison::MessageId, 1u}}) {
        SCOPED_TRACE(message);
        const auto& row = kind.at(message);
        EXPECT_EQ(row.Count, count);
        EXPECT_GE(row.Max, delay);
        EXPECT_EQ(std::accumulate(row.Buckets.begin(), row.Buckets.end(), uint64_t{0}), count);
        // At least 2 ms: none in the buckets up to 0.1 and 1 ms.
        EXPECT_EQ(row.Buckets[0] + row.Buckets[1], 0u);
    }
    std::ostringstream report;
    times.Report(report);
    EXPECT_NE(report.str().find("probe " + std::to_string(TWakeUp::MessageId) + " 3 "), std::string::npos);

    auto* plain = new TSlowProbe(std::chrono::milliseconds(0), received);
    EXPECT_EQ(TimeHandlers(nullptr, "probe", plain), plain);
    delete plain;
}

TEST(DistributedHttp, UnknownRoutesReturnNotFound) {
    auto router = NHttp::CreateRouter(nullptr, {}, {}, {});
    for (const std::string method : {"GET", "POST"}) {
        SCOPED_TRACE(method);
        NNet::TRequest request(method + " /missing HTTP/1.1\r\nContent-Length: 0\r\n\r\n",
            [](char*, size_t) -> NNet::TFuture<ssize_t> { co_return 0; });
        std::string output;
        NNet::TResponse response([&](const void* data, size_t size) -> NNet::TFuture<ssize_t> {
            output.append(static_cast<const char*>(data), size);
            co_return size;
        });
        auto result = router->HandleRequest(request, response);
        ASSERT_TRUE(result.done());
        ASSERT_NO_THROW(result.await_resume());
        EXPECT_EQ(response.StatusCode(), 404);
        EXPECT_TRUE(output.starts_with("HTTP/1.1 404 Not Found\r\n"));
        EXPECT_TRUE(output.ends_with("\r\n\r\nNot Found"));
    }
}

namespace {

// Handles `request` and then sets `handled`, which a test that does not run the loop can read.
NNet::TFuture<void> HandleAndNote(NNet::IRouter& router, NNet::TRequest& request, NNet::TResponse& response,
    bool& handled, std::exception_ptr& failure)
{
    try {
        co_await router.HandleRequest(request, response);
    } catch (...) {
        failure = std::current_exception();
    }
    if (auto lock = ProbeWrite()) {
        handled = true;
    }
}

} // namespace

TEST(DistributedHttp, QueryResultAndErrorKeepTheirStatusCodes) {
    for (const auto mode : {EReply::Result, EReply::QueryError, EReply::Unavailable}) {
        SCOPED_TRACE(static_cast<int>(mode));
        // Declared before the cluster: it goes once the loops are joined, as loop 0 may still
        // be finishing the request after it sets `handled`.
        NNet::TFuture<void> serving;
        TTestCluster cluster;
        const auto gateway = cluster.Follower.Register(std::make_unique<TQueryReplyProbe>(mode));
        auto router = NHttp::CreateRouter(&cluster.Follower.Runtime(), gateway, {}, {});
        NNet::TRequest request("POST /api/run HTTP/1.1\r\nContent-Length: 0\r\n\r\n",
            [](char*, size_t) -> NNet::TFuture<ssize_t> { co_return 0; });
        std::string output;
        NNet::TResponse response([&](const void* data, size_t size) -> NNet::TFuture<ssize_t> {
            output.append(static_cast<const char*>(data), size);
            co_return size;
        });
        // The request runs where the Asks of the router resume: loop 0.
        bool handled = false;
        std::exception_ptr failure;
        cluster.Follower.RunOnHome([&] {
            serving = HandleAndNote(*router, request, response, handled, failure);
        });
        cluster.PumpUntil([&] {
            return handled;
        });
        ASSERT_TRUE(handled);
        ASSERT_FALSE(failure);
        const std::array<int, 3> statuses{200, 400, 503};
        const std::array<const char*, 3> lines{"HTTP/1.1 200 OK\r\n", "HTTP/1.1 400 Bad Request\r\n",
            "HTTP/1.1 503 Service Unavailable\r\n"};
        const auto index = static_cast<size_t>(mode);
        EXPECT_EQ(response.StatusCode(), statuses[index]);
        EXPECT_TRUE(output.starts_with(lines[index]));
        EXPECT_NE(output.find(mode == EReply::Result ? "query result" : "query failed"), std::string::npos);
        EXPECT_NE(output.find("Access-Control-Allow-Origin: *\r\n"), std::string::npos);
        for (const char* name : {"Planning", "KernelBuild", "JitLLVM"}) {
            EXPECT_EQ(output.find(std::string("X-Qdb-") + name + "-Seconds: ") != std::string::npos,
                mode == EReply::Result);
        }
    }
}

namespace {

// The row type that the first part of TPartsProbe carries.
constexpr const char* ProbeSchema = "<struct (x i64)>";

// Plays the gateway and its query actor: answers in two parts, the second `last`, rows or an
// error, and keeps the confirms of its client. A client that takes the progress gets it with the
// parts, and a part of progress alone between them.
class TPartsProbe : public IActor {
public:
    TPartsProbe(std::expected<std::string, NQumir::TError> last, std::vector<uint64_t>& confirms)
        : Last_(std::move(last))
        , Confirms_(confirms)
    {}

    void Receive(TMessageId messageId, TBlob blob, TActorContext::TPtr ctx) override {
        if (messageId == TSpawnQueryActor::MessageId) {
            ctx->Send<TSpawnQueryActorResponse>(ctx->Sender(), TSpawnQueryActorResponse{.ActorId = ctx->Self()});
            return;
        }
        if (messageId == TDataConfirm::MessageId) {
            if (auto lock = ProbeWrite()) {
                Confirms_.push_back(ReadMessage<TDataConfirm>(blob).LastApplied);
            }
            return;
        }
        if (messageId == TExecuteQuery::MessageId) {
            Progress_ = DeserializeNear<TExecuteQuery>(blob).Progress;
            ctx->Send<TExecuteQueryResponse>(ctx->Sender(), TExecuteQueryResponse{
                .Response = "x\n1\n",
                .Timing = TQueryTiming{.Rows = 1, .Planning = 0.1, .KernelBuild = 0.2, .JitLLVM = 0.3},
                .Progress = Progress({.WindowBound = 10, .CloseDelay = 1500, .Dropped = {.Late = 1}}),
                .Schema = ProbeSchema,
                .More = true,
                .Seq = 1,
            });
            return;
        }
        ASSERT_EQ(messageId, TFetchQueryResult::MessageId);
        if (Progress_ && !ProgressSent_) {
            ProgressSent_ = true;
            ctx->Send<TExecuteQueryResponse>(ctx->Sender(), TExecuteQueryResponse{
                .Response = "",
                .Timing = TQueryTiming{.Rows = 1, .Planning = 0.1, .KernelBuild = 0.2, .JitLLVM = 0.3},
                .Progress = Progress({
                    .WindowBound = 20, .CloseDelay = 12345678, .Dropped = {.Late = 2, .Duplicate = 1}}),
                .More = true,
            });
            return;
        }
        if (!Last_) {
            ctx->Send<TExecuteQueryResponse>(ctx->Sender(), TExecuteQueryResponse{.Response = Last_});
        } else {
            ctx->Send<TExecuteQueryResponse>(ctx->Sender(), TExecuteQueryResponse{
                .Response = Last_,
                .Timing = TQueryTiming{
                    .Rows = 2, .Dropped = {.Late = 3, .LateWindow = 4, .Duplicate = 5}, .Planning = 0.1,
                    .KernelBuild = 0.2, .JitLLVM = 0.3, .Execute = 0.5},
                .Progress = Progress({.WindowBound = 30, .Dropped = {.Late = 3, .LateWindow = 4, .Duplicate = 5}}),
            });
        }
    }

private:
    std::optional<TQueryProgress> Progress(TQueryProgress progress) const {
        return Progress_ ? std::optional(std::move(progress)) : std::nullopt;
    }

    std::expected<std::string, NQumir::TError> Last_;
    std::vector<uint64_t>& Confirms_;
    bool Progress_ = false;
    bool ProgressSent_ = false;
};

} // namespace

// Each part is a chunk, written before the next comes and then confirmed; the timings known at
// the end are trailers. A late error leaves the body without its last chunk. HTTP/1.0 gets the
// parts as they are, and its body ends with the connection.
TEST(DistributedHttp, AnswerPartsAreChunksAndALateErrorAbortsTheBody) {
    const std::string status =
        "HTTP/1.1 200 OK\r\n"
        "Access-Control-Allow-Origin: *\r\n"
        "Content-Type: text/plain; charset=utf-8\r\n";
    const std::string compileTimes =
        "X-Qdb-JitLLVM-Seconds: 0.300000\r\n"
        "X-Qdb-KernelBuild-Seconds: 0.200000\r\n"
        "X-Qdb-Planning-Seconds: 0.100000\r\n"
        "\r\n";
    const std::string headers = status +
        "Trailer: X-Qdb-Rows, X-Qdb-Execute-Seconds, X-Qdb-Late-Rows, X-Qdb-Late-Window-Rows, "
        "X-Qdb-Duplicate-Rows\r\n"
        "Transfer-Encoding: chunked\r\n" + compileTimes +
        "4\r\nx\n1\n\r\n";
    const auto error = NQumir::TError("query failed").ToString();
    std::array<char, 16> size{};
    const auto sizeEnd = std::to_chars(size.data(), size.data() + size.size(), error.size(), 16).ptr;
    const std::array<std::pair<bool, bool>, 4> cases{{{false, false}, {false, true}, {true, false}, {true, true}}};
    for (const auto& [http10, failLate] : cases) {
        SCOPED_TRACE(std::string(http10 ? "HTTP/1.0, " : "HTTP/1.1, ") + (failLate ? "late error" : "rows"));
        // Declared before the cluster: it goes once the loops are joined.
        NNet::TFuture<void> serving;
        TTestCluster cluster;
        std::vector<uint64_t> confirms;
        std::expected<std::string, NQumir::TError> last = "2\n";
        if (failLate) {
            last = std::unexpected(NQumir::TError("query failed"));
        }
        const auto gateway = cluster.Follower.Register(std::make_unique<TPartsProbe>(last, confirms));
        auto router = NHttp::CreateRouter(&cluster.Follower.Runtime(), gateway, {}, {});
        NNet::TRequest request(std::string("POST /api/run ") + (http10 ? "HTTP/1.0" : "HTTP/1.1")
                + "\r\nContent-Length: 0\r\n\r\n",
            [](char*, size_t) -> NNet::TFuture<ssize_t> { co_return 0; });
        std::string output;
        NNet::TResponse response([&](const void* data, size_t size) -> NNet::TFuture<ssize_t> {
            output.append(static_cast<const char*>(data), size);
            co_return size;
        });
        bool handled = false;
        std::exception_ptr failure;
        cluster.Follower.RunOnHome([&] {
            serving = HandleAndNote(*router, request, response, handled, failure);
        });
        cluster.PumpUntil([&] {
            return handled && !confirms.empty();
        });
        ASSERT_TRUE(handled);
        ASSERT_FALSE(failure);
        EXPECT_EQ(confirms, std::vector<uint64_t>{1});
        if (http10) {
            EXPECT_EQ(output, status + compileTimes + "x\n1\n" + (failLate ? error : "2\n"));
            EXPECT_TRUE(request.RequireConnectionClose());
        } else if (failLate) {
            EXPECT_EQ(output, headers + std::string(size.data(), sizeEnd) + "\r\n" + error + "\r\n");
        } else {
            EXPECT_EQ(output, headers + "2\r\n2\n\r\n0\r\nX-Qdb-Duplicate-Rows: 5\r\nX-Qdb-Execute-Seconds: 0.500000\r\n"
                "X-Qdb-Late-Rows: 3\r\nX-Qdb-Late-Window-Rows: 4\r\nX-Qdb-Rows: 2\r\n\r\n");
        }
        // An unended chunked body closes the connection.
        EXPECT_EQ(response.IsComplete(), http10 || !failLate);
    }
}

// Accept: text/event-stream asks for the answer as server-sent events: a `rows` event with each
// part's rows as they are, data line by data line, and a `progress` event with the JSON of each
// part that has a window bound, also of a part without rows; the totals of the trailers are the
// `end` event. A late error is an `error` event, a data line for each of its lines, which end at
// CR, LF or CRLF as an event's do, and the body has no last chunk, as the plain one. Rows with a
// CR, which the client would read as LF, end the same way.
TEST(DistributedHttp, EventStreamAnswersRowsProgressAndTheEnd) {
    const auto chunk = [](const std::string& data) {
        std::array<char, 16> size{};
        const auto end = std::to_chars(size.data(), size.data() + size.size(), data.size(), 16).ptr;
        return std::string(size.data(), end) + "\r\n" + data + "\r\n";
    };
    const std::string parts =
        "HTTP/1.1 200 OK\r\n"
        "Access-Control-Allow-Origin: *\r\n"
        "Cache-Control: no-cache\r\n"
        "Content-Type: text/event-stream; charset=utf-8\r\n"
        "Transfer-Encoding: chunked\r\n"
        "X-Qdb-JitLLVM-Seconds: 0.300000\r\n"
        "X-Qdb-KernelBuild-Seconds: 0.200000\r\n"
        "X-Qdb-Planning-Seconds: 0.100000\r\n"
        "\r\n"
        + chunk(std::string("event: schema\ndata: ") + ProbeSchema + "\n\n"
            "event: rows\ndata: x\ndata: 1\ndata: \n\n"
            "event: progress\ndata: {\"window_bound\":10,\"close_delay_ms\":1.500,\"late_rows\":1,"
            "\"late_window_rows\":0,\"duplicate_rows\":0}\n\n")
        + chunk("event: progress\ndata: {\"window_bound\":20,\"close_delay_ms\":12345.678,\"late_rows\":2,"
            "\"late_window_rows\":0,\"duplicate_rows\":1}\n\n");
    // A data line for each line of the error.
    auto error = NQumir::TError("query failed").ToString();
    for (auto pos = error.find('\n'); pos != std::string::npos; pos = error.find('\n', pos + 1)) {
        error.insert(pos + 1, "data: ");
    }
    struct TCase {
        std::expected<std::string, NQumir::TError> Last;
        std::string End;
    };
    for (const auto& [last, end] : std::vector<TCase>{
             {"2\n", chunk("event: rows\ndata: 2\ndata: \n\n"
                 "event: progress\ndata: {\"window_bound\":30,\"close_delay_ms\":0.000,\"late_rows\":3,"
                 "\"late_window_rows\":4,\"duplicate_rows\":5}\n\n"
                 "event: end\ndata: {\"rows\":2,\"execute_seconds\":0.500000,\"late_rows\":3,\"late_window_rows\":4,"
                 "\"duplicate_rows\":5}\n\n") + "0\r\n\r\n"},
             {std::unexpected(NQumir::TError("query failed")), chunk("event: error\ndata: " + error + "\n\n")},
             {std::unexpected(NQumir::TError("bad\revent: rows\r\ndata: x")),
                 chunk("event: error\ndata: Error: bad\ndata: event: rows\ndata: data: x\ndata: \n\n")},
             {"2\r\n", chunk("event: error\ndata: the answer has a carriage return, which an event stream cannot "
                 "carry; ask without Accept: text/event-stream\n\n")},
         }) {
        SCOPED_TRACE(end);
        // Declared before the cluster: it goes once the loops are joined.
        NNet::TFuture<void> serving;
        TTestCluster cluster;
        std::vector<uint64_t> confirms;
        const auto gateway = cluster.Follower.Register(std::make_unique<TPartsProbe>(last, confirms));
        auto router = NHttp::CreateRouter(&cluster.Follower.Runtime(), gateway, {}, {});
        NNet::TRequest request("POST /api/run HTTP/1.1\r\nAccept: text/html, Text/Event-Stream; q=0.9\r\n"
                "Content-Length: 0\r\n\r\n",
            [](char*, size_t) -> NNet::TFuture<ssize_t> { co_return 0; });
        std::string output;
        NNet::TResponse response([&](const void* data, size_t size) -> NNet::TFuture<ssize_t> {
            output.append(static_cast<const char*>(data), size);
            co_return size;
        });
        bool handled = false;
        std::exception_ptr failure;
        cluster.Follower.RunOnHome([&] {
            serving = HandleAndNote(*router, request, response, handled, failure);
        });
        cluster.PumpUntil([&] {
            return handled && confirms.size() == 2;
        });
        ASSERT_TRUE(handled);
        ASSERT_FALSE(failure);
        // The part without rows confirms no chunk.
        EXPECT_EQ(confirms, (std::vector<uint64_t>{1, 0}));
        EXPECT_EQ(output, parts + end);
        EXPECT_EQ(response.IsComplete(), last.has_value() && last->find('\r') == std::string::npos);
    }
}

namespace {

// Plays the gateway and its query actor: keeps the plan width of the query it gets and answers.
class TPlanWidthProbe : public IActor {
public:
    explicit TPlanWidthProbe(std::vector<std::optional<size_t>>& widths)
        : Widths_(widths)
    {}

    void Receive(TMessageId messageId, TBlob blob, TActorContext::TPtr ctx) override {
        if (messageId == TSpawnQueryActor::MessageId) {
            ctx->Send<TSpawnQueryActorResponse>(ctx->Sender(), TSpawnQueryActorResponse{.ActorId = ctx->Self()});
            return;
        }
        ASSERT_EQ(messageId, TExecuteQuery::MessageId);
        if (auto lock = ProbeWrite()) {
            Widths_.push_back(DeserializeNear<TExecuteQuery>(blob).PlanWidth);
        }
        ctx->Send<TExecuteQueryResponse>(ctx->Sender(), TExecuteQueryResponse{.Response = "ok"});
    }

private:
    std::vector<std::optional<size_t>>& Widths_;
};

} // namespace

// X-Qdb-Plan-Width reaches the query as its plan width; a bad value is the client's error.
TEST(DistributedHttp, PlanWidthHeaderReachesTheQuery) {
    struct TCase {
        std::string Header;
        int Status = 200;
        std::optional<size_t> Width;
    };
    const std::vector<TCase> cases{
        {.Header = ""},
        {.Header = "X-Qdb-Plan-Width: 16\r\n", .Width = 16},
        {.Header = "x-qdb-plan-width: 4096 \r\n", .Width = 4096},
        {.Header = "X-Qdb-Plan-Width: 0\r\n", .Status = 400},
        {.Header = "X-Qdb-Plan-Width: 4097\r\n", .Status = 400},
        {.Header = "X-Qdb-Plan-Width: -2\r\n", .Status = 400},
        {.Header = "X-Qdb-Plan-Width: 16x\r\n", .Status = 400},
        {.Header = "X-Qdb-Plan-Width: \r\n", .Status = 400},
    };
    for (const auto& c : cases) {
        SCOPED_TRACE(c.Header);
        // Declared before the cluster: it goes once the loops are joined, as loop 0 may still
        // be finishing the request after it sets `handled`.
        NNet::TFuture<void> serving;
        TTestCluster cluster;
        std::vector<std::optional<size_t>> widths;
        const auto gateway = cluster.Follower.Register(std::make_unique<TPlanWidthProbe>(widths));
        auto router = NHttp::CreateRouter(&cluster.Follower.Runtime(), gateway, {}, {});
        NNet::TRequest request("POST /api/run HTTP/1.1\r\n" + c.Header + "Content-Length: 0\r\n\r\n",
            [](char*, size_t) -> NNet::TFuture<ssize_t> { co_return 0; });
        std::string output;
        NNet::TResponse response([&](const void* data, size_t size) -> NNet::TFuture<ssize_t> {
            output.append(static_cast<const char*>(data), size);
            co_return size;
        });
        // The request runs where the Asks of the router resume: loop 0.
        bool handled = false;
        std::exception_ptr failure;
        cluster.Follower.RunOnHome([&] {
            serving = HandleAndNote(*router, request, response, handled, failure);
        });
        cluster.PumpUntil([&] {
            return handled;
        });
        ASSERT_TRUE(handled);
        ASSERT_FALSE(failure);
        EXPECT_EQ(response.StatusCode(), c.Status);
        if (c.Status == 200) {
            EXPECT_EQ(widths, std::vector<std::optional<size_t>>{c.Width});
        } else {
            EXPECT_TRUE(widths.empty());
            EXPECT_NE(output.find("X-Qdb-Plan-Width must be an integer in [1, 4096]"), std::string::npos);
        }
    }
}

namespace {

// Counts the TNotify of the channels that send through it; the tests drain the queues themselves.
class TNotifyCounter final : public IActorRuntime {
public:
    TNotifyCounter()
        : IActorRuntime(nullptr, 1)
    { }

    // A compute actor of this node.
    static inline const TActorId Actor{1, 1, 1};

    void Send(TActorId, TActorId recipient, TMessageId messageId, TBlob) override {
        EXPECT_EQ(recipient, Actor);
        EXPECT_EQ(messageId, TNotify::MessageId);
        ++Sends;
    }

    TEvent Schedule(NNet::TTime, TActorId, TActorId, TMessageId, TBlob) override {
        throw std::logic_error("unused");
    }

    void Cancel(TEvent) override {
        throw std::logic_error("unused");
    }

    TActorId Register(IActor::TPtr) override {
        throw std::logic_error("unused");
    }

    std::atomic<size_t> Sends = 0;

private:
    void AddPendingFuture(TLocalActorId, NNet::TFuture<void>&&) override {
        throw std::logic_error("unused");
    }

    IOutputStream* RemoteStream(TActorId) override {
        throw std::logic_error("unused");
    }

    void DropLocalMessage(TActorId) override {
        throw std::logic_error("unused");
    }

    void Resume(NNet::THandle) override {
        throw std::logic_error("unused");
    }
};

struct TProducerState {
    int64_t Next = 1;
    int64_t Total = 0;
    // Row set i has i rows and is followed by a watermark of i when i is a multiple of this; 0 for none.
    int64_t WatermarkEvery = 0;
};

struct TCollectorState {
    // "r<rows>" for a row set and "w<time>" for a watermark, as LaneItems.
    std::vector<std::string> Items;
};

// A row of CountedRows takes 8 bytes in these streams.
const std::array<TValueLayout, 1> CountedLayouts{{{.Width = 8}}};

struct TRemotePipeline {
    int64_t Total = 300;
    int64_t WatermarkEvery = 0;
    size_t Workers = 2;
    NQdb::NScheduler::TRemoteStreamLimits Limits{
        .OutboxCapacity = 2, .OutboxBytes = 512, .ChunkBytes = 512, .WindowBytes = 2048, .WindowChunks = 2};
};

// producer -> remote sink | fake compute actors | remote source -> collector.
// Both fake actors share one thread; FIFO queues stand for the transport, and
// an item without a Seq stands for TFinish.
void RunRemotePipeline(const TRemotePipeline& options) {
    using namespace NQdb::NScheduler;
    std::atomic<int> destroyed = 0;
    TNotifyCounter wakeups;
    TActorNotificationChannel channelA(wakeups, TNotifyCounter::Actor, 1, 1);
    TActorNotificationChannel channelB(wakeups, TNotifyCounter::Actor, 1, 1);
    const auto& limits = options.Limits;

    auto [sinkCode, sinkState] = MakeRemoteSink(1, TActorId{}, 2, CountedLayouts, channelA, limits);
    auto producerCode = std::make_shared<TSourceCode>([&](void* state, TRowSet& rowSet) {
        auto* producer = static_cast<TProducerState*>(state);
        if (producer->Next > producer->Total) {
            return ETaskResult::FINISHED;
        }
        rowSet = CountedRows(producer->Next++, &destroyed);
        return ETaskResult::OK;
    });
    producerCode->Watermark = [](void* state) {
        const auto* producer = static_cast<TProducerState*>(state);
        const auto last = producer->Next - 1;
        return TWatermark{.Time = static_cast<uint64_t>(producer->WatermarkEvery ? last - last % producer->WatermarkEvery : 0)};
    };
    auto producerState = std::make_shared<TProducerState>(
        TProducerState{.Total = options.Total, .WatermarkEvery = options.WatermarkEvery});

    // Remote endpoints arrive with empty code; the compute actor binds its own.
    auto producerToSink = std::make_unique<TOneToOneConnection>();
    auto* producerToSinkPtr = producerToSink.get();
    TTaskGraph graphA;
    auto& producer = graphA.AddOwnedNode(std::make_unique<TSourceTask>(
        producerCode, producerState, TOutputPort{.Connection = producerToSinkPtr}));
    auto& sink = graphA.AddOwnedNode(std::make_unique<TSinkTask>(
        nullptr, nullptr, TInputPort{.Connection = producerToSinkPtr}));
    graphA.AddOwnedEdge(producer, sink, std::move(producerToSink));
    graphA.MarkExternal(sink, sinkState->Id);
    const auto sealedA = Unwrap(graphA.Seal());
    static_cast<TSinkTask*>(sink.Task)->BindCode(sinkCode, sinkState);

    // An inbox of exactly the window must never overflow.
    auto [sourceCode, sourceState] = MakeRemoteSource(2, TActorId{}, 1, channelB, limits.WindowChunks);
    auto collectorCode = std::make_shared<TSinkCode>([](void* state, const TRowSet& rowSet) {
        static_cast<TCollectorState*>(state)->Items.push_back("r" + std::to_string(rowSet.RowCount));
        return ETaskResult::OK;
    });
    collectorCode->WriteWatermark = [](void* state, TWatermark watermark) {
        static_cast<TCollectorState*>(state)->Items.push_back("w" + std::to_string(watermark.Time));
        return ETaskResult::OK;
    };
    auto collectorState = std::make_shared<TCollectorState>();

    auto sourceToCollector = std::make_unique<TOneToOneConnection>();
    auto* sourceToCollectorPtr = sourceToCollector.get();
    TTaskGraph graphB;
    auto& source = graphB.AddOwnedNode(std::make_unique<TSourceTask>(
        nullptr, nullptr, TOutputPort{.Connection = sourceToCollectorPtr}));
    auto& collector = graphB.AddOwnedNode(std::make_unique<TSinkTask>(
        collectorCode, collectorState, TInputPort{.Connection = sourceToCollectorPtr}));
    graphB.AddOwnedEdge(source, collector, std::move(sourceToCollector));
    graphB.MarkExternal(source, sourceState->Id);
    const auto sealedB = Unwrap(graphB.Seal());
    static_cast<TSourceTask*>(source.Task)->BindCode(sourceCode, sourceState);

    TThreadedScheduler schedulerA(sealedA, TestWorkerPool(), options.Workers);
    TThreadedScheduler schedulerB(sealedB, TestWorkerPool(), options.Workers);
    TSchedulerChannel wakeA(schedulerA);
    TSchedulerChannel wakeB(schedulerB);

    std::atomic<bool> stop = false;
    std::thread actors([&] {
        std::deque<TStreamItem> wire;
        std::deque<uint64_t> confirms;
        auto send = [&](TStreamItem&& item) {
            EXPECT_LE(sinkState->Sent - sinkState->Confirmed, limits.WindowChunks);
            // The window was open before this item; a chunk adds no more than ChunkBytes and a row set.
            EXPECT_LT(sinkState->InFlightBytes - sinkState->InFlight.back(), limits.WindowBytes);
            if (const auto* chunk = std::get_if<TDataChunk>(&item)) {
                const auto last = RowSetWireSize(chunk->RowSets.back(), CountedLayouts);
                EXPECT_LT(sinkState->InFlight.back() - last, limits.ChunkBytes);
            } else {
                EXPECT_EQ(sinkState->InFlight.back(), 0u);
            }
            wire.push_back(std::move(item));
        };
        auto finish = [&] {
            wire.emplace_back();
        };
        int64_t delivered = 0;
        while (!stop.load(std::memory_order_acquire)) {
            bool idle = true;
            TRemoteSinkState* sinkReady = nullptr;
            while (channelA.SinkQueue().TryPop(sinkReady)) {
                idle = false;
                sinkReady->Drain(send, finish);
                wakeA.Notify(sealedA.ExternalNode(sinkReady->Id));
            }
            TRemoteSourceState* sourceReady = nullptr;
            while (channelB.SourceQueue().TryPop(sourceReady)) {
                idle = false;
                if (const auto applied = sourceReady->TakeApplied()) {
                    confirms.push_back(applied);
                }
            }
            if (!wire.empty()) {
                idle = false;
                auto item = std::move(wire.front());
                wire.pop_front();
                const auto* chunk = std::get_if<TDataChunk>(&item);
                const auto count = chunk ? static_cast<int64_t>(chunk->RowSets.size()) : 0;
                const auto seq = std::visit([](const auto& message) { return message.Seq; }, item);
                if (seq == 0) {
                    EXPECT_EQ(delivered, options.Total);
                    sourceState->Finish();
                } else if (std::visit([&](auto& message) {
                    return sourceState->Push(std::move(message));
                }, item)) {
                    delivered += count;
                } else {
                    ADD_FAILURE() << "item " << seq << " does not fit";
                }
                wakeB.Notify(sealedB.ExternalNode(sourceState->Id));
            }
            if (!confirms.empty()) {
                idle = false;
                EXPECT_TRUE(sinkState->Confirm(confirms.front(), send, finish));
                confirms.pop_front();
                wakeA.Notify(sealedA.ExternalNode(sinkState->Id));
            }
            if (idle) {
                std::this_thread::yield();
            }
        }
    });

    std::expected<void, NQumir::TError> resultA;
    std::expected<void, NQumir::TError> resultB;
    std::thread runA([&] { resultA = schedulerA.Run(); });
    std::thread runB([&] { resultB = schedulerB.Run(); });
    runA.join();
    runB.join();
    stop.store(true, std::memory_order_release);
    actors.join();

    EXPECT_TRUE(Succeeded(resultA));
    EXPECT_TRUE(Succeeded(resultB));
    std::vector<std::string> expected;
    for (int64_t i = 1; i <= options.Total; ++i) {
        expected.push_back("r" + std::to_string(i));
        if (options.WatermarkEvery && i % options.WatermarkEvery == 0) {
            expected.push_back("w" + std::to_string(i));
        }
    }
    EXPECT_EQ(collectorState->Items, expected);
    EXPECT_EQ(sinkState->Popped, expected.size());
    EXPECT_TRUE(sinkState->FinishSent);
    EXPECT_EQ(source.State.load(), ETaskState::Finished);
    EXPECT_EQ(destroyed.load(), options.Total);
}

} // namespace

TEST(DistributedScheduler, RemoteTasksMoveRowSetsInOrder) {
    for (int iteration = 0; iteration < 20; ++iteration) {
        SCOPED_TRACE(iteration);
        RunRemotePipeline({});
    }
}

// Watermarks keep their place among the row sets end to end and take places in the window,
// down to a window of one; the last one comes at the end of the stream.
TEST(DistributedScheduler, RemoteTasksMoveWatermarksInOrder) {
    for (int64_t every : {1, 3}) {
        for (size_t chunks : {1, 2}) {
            SCOPED_TRACE(std::to_string(every) + "/" + std::to_string(chunks));
            RunRemotePipeline({
                .Total = 300,
                .WatermarkEvery = every,
                .Workers = 4,
                .Limits = {.OutboxCapacity = 2, .OutboxBytes = 512, .ChunkBytes = 512, .WindowBytes = 2048,
                    .WindowChunks = chunks},
            });
        }
    }
}

TEST(DistributedScheduler, RemoteTasksDeliverEverythingWithSmallWindows) {
    for (size_t chunks : {1, 2, 3}) {
        for (size_t outbox : {1, 4}) {
            for (size_t bytes : {1, 100, 1 << 20}) {
                SCOPED_TRACE(std::to_string(chunks) + "/" + std::to_string(outbox) + "/" + std::to_string(bytes));
                // Rows of up to 8 KB against chunks and windows of 1 byte to 1 MB.
                RunRemotePipeline({
                    .Total = 1000,
                    .Workers = 4,
                    .Limits = {.OutboxCapacity = outbox, .OutboxBytes = bytes, .ChunkBytes = bytes,
                        .WindowBytes = 2 * bytes, .WindowChunks = chunks},
                });
            }
        }
    }
}

// The bytes a row set of CountedRows takes in a chunk: the part header and column
// entry, then 8 bytes a row, 16-byte aligned.
uint64_t CountedBytes(int64_t rows) {
    return 32 + (rows * 8 + 15) / 16 * 16;
}

// A burst of pushes from several threads sends few wakeups and loses none: the consumer
// releases the wakeup before it drains, so every entry is drained before the last wakeup ends.
TEST(DistributedScheduler, NotificationBurstsCoalesceWithoutLosingEntries) {
    using namespace NQdb::NScheduler;
    constexpr size_t Producers = 4;
    constexpr size_t PerProducer = 5000;
    constexpr size_t Total = Producers * PerProducer;
    TNotifyCounter wakeups;
    TActorNotificationChannel channel(wakeups, TNotifyCounter::Actor, Total, 1);
    std::vector<std::thread> producers;
    for (size_t i = 0; i < Producers; ++i) {
        producers.emplace_back([&] {
            for (size_t n = 0; n < PerProducer; ++n) {
                channel.Notify(static_cast<TRemoteSinkState*>(nullptr)); // only the queue sees it
            }
        });
    }
    size_t handled = 0;
    size_t drained = 0;
    auto drain = [&] {
        TRemoteSinkState* state = nullptr;
        while (channel.SinkQueue().TryPop(state)) {
            ++drained;
        }
    };
    while (drained < Total) {
        if (handled < wakeups.Sends.load()) {
            channel.ReleaseWakeup();
            ++handled;
            drain();
        }
    }
    for (auto& producer : producers) {
        producer.join();
    }
    EXPECT_EQ(drained, Total);
    const size_t sent = wakeups.Sends.load();
    EXPECT_LT(sent, Total);
    // A wakeup sent after its entry was drained is still in flight: a push sends no other.
    EXPECT_LE(sent - handled, 1u);
    if (handled < sent) {
        channel.Notify(static_cast<TRemoteSinkState*>(nullptr));
        EXPECT_EQ(wakeups.Sends.load(), sent);
        channel.ReleaseWakeup();
        drain();
    }
    // Once it is handled, the next push sends one.
    channel.Notify(static_cast<TRemoteSinkState*>(nullptr));
    EXPECT_EQ(wakeups.Sends.load(), sent + 1);
}

// The sink packs what is queued into chunks of about ChunkBytes and keeps at
// most WindowBytes and WindowChunks of them unconfirmed.
TEST(DistributedScheduler, RemoteSinkPacksRowSetsIntoAByteWindow) {
    using namespace NQdb::NScheduler;
    std::atomic<int> destroyed = 0;
    TNotifyCounter wakeups;
    TActorNotificationChannel channel(wakeups, TNotifyCounter::Actor, 2, 2);
    ASSERT_EQ(CountedBytes(1), 48u);
    auto [code, state] = MakeRemoteSink(1, TActorId{}, 2, CountedLayouts, channel,
        {.OutboxCapacity = 16, .OutboxBytes = 192, .ChunkBytes = 192, .WindowBytes = 384, .WindowChunks = 4});
    // The rows of each sent chunk, in order.
    std::vector<std::vector<int64_t>> sent;
    auto send = [&](TStreamItem&& item) {
        auto& chunk = std::get<TDataChunk>(item);
        EXPECT_EQ(chunk.Seq, sent.size() + 1);
        auto& rows = sent.emplace_back();
        for (const auto& rowSet : chunk.RowSets) {
            rows.push_back(rowSet.RowCount);
        }
    };
    auto finish = [] {
        ADD_FAILURE() << "the sink has not finished";
    };
    auto write = [&](int64_t rows) {
        auto rowSet = CountedRows(rows, &destroyed);
        const auto result = code->Write(state.get(), rowSet);
        Release(&rowSet);
        return result;
    };
    TRemoteSinkState* queued = nullptr;
    auto drain = [&] {
        ASSERT_TRUE(channel.SinkQueue().TryPop(queued));
        queued->Drain(send, finish);
    };

    // The outbox takes rows up to OutboxBytes: the fifth row waits.
    for (int i = 0; i < 4; ++i) {
        EXPECT_EQ(write(1), ETaskResult::OK);
    }
    EXPECT_EQ(write(1), ETaskResult::WAITING);
    drain();
    EXPECT_EQ(sent, (std::vector<std::vector<int64_t>>{{1, 1, 1, 1}}));
    EXPECT_EQ(state->InFlightBytes, 192u);

    // The next chunk fills the window, so later rows stay queued without a wake.
    EXPECT_EQ(write(8), ETaskResult::OK);
    EXPECT_EQ(write(8), ETaskResult::OK);
    drain();
    EXPECT_EQ(sent.back(), (std::vector<int64_t>{8, 8}));
    EXPECT_EQ(state->InFlightBytes, 384u);
    EXPECT_EQ(write(1), ETaskResult::OK);
    EXPECT_EQ(write(2), ETaskResult::OK);
    EXPECT_FALSE(channel.SinkQueue().TryPop(queued));
    EXPECT_EQ(sent.size(), 2u);

    // A confirm reopens the window: the queued rows go as one chunk at once.
    EXPECT_TRUE(state->Confirm(1, send, finish));
    EXPECT_EQ(sent.back(), (std::vector<int64_t>{1, 2}));
    EXPECT_EQ(state->InFlightBytes, 288u);
    EXPECT_FALSE(state->Confirm(4, send, finish));

    // A row set larger than a chunk makes a chunk of its own, and the window may overshoot by it.
    EXPECT_EQ(write(40), ETaskResult::OK);
    EXPECT_EQ(write(1), ETaskResult::WAITING);
    drain();
    EXPECT_EQ(sent.back(), (std::vector<int64_t>{40}));
    EXPECT_EQ(state->InFlightBytes, 288 + CountedBytes(40));
    EXPECT_TRUE(state->Confirm(4, send, finish));
    EXPECT_EQ(state->InFlightBytes, 0u);

    // A chunk closes once it holds ChunkBytes, so its last row set may overshoot it.
    EXPECT_EQ(write(1), ETaskResult::OK);
    EXPECT_EQ(write(40), ETaskResult::OK);
    drain();
    EXPECT_EQ(sent.back(), (std::vector<int64_t>{1, 40}));
    EXPECT_TRUE(state->Confirm(5, send, finish));

    // Small chunks: WindowChunks of them close the window before its bytes do.
    for (int i = 0; i < 4; ++i) {
        EXPECT_EQ(write(1), ETaskResult::OK);
        drain();
    }
    EXPECT_EQ(state->Sent - state->Confirmed, 4u);
    EXPECT_EQ(write(1), ETaskResult::OK);
    EXPECT_FALSE(channel.SinkQueue().TryPop(queued));
    EXPECT_TRUE(state->Confirm(6, send, finish));
    EXPECT_EQ(sent.size(), 10u);
    EXPECT_EQ(sent.back(), (std::vector<int64_t>{1}));
    EXPECT_EQ(destroyed.load(), 18);
}

TEST(DistributedScheduler, RemoteSinkFinishesAfterItsLastChunk) {
    using namespace NQdb::NScheduler;
    std::atomic<int> destroyed = 0;
    TNotifyCounter wakeups;
    TActorNotificationChannel channel(wakeups, TNotifyCounter::Actor, 2, 2);
    // One chunk at a time is unconfirmed; the outbox holds two rows.
    const TRemoteStreamLimits limits{
        .OutboxCapacity = 4, .OutboxBytes = 96, .ChunkBytes = 96, .WindowBytes = 1 << 20, .WindowChunks = 1};
    auto [code, state] = MakeRemoteSink(1, TActorId{}, 2, CountedLayouts, channel, limits);
    std::vector<uint64_t> events; // 0 is the finish
    std::vector<size_t> parts;
    auto send = [&](TStreamItem&& item) {
        auto& chunk = std::get<TDataChunk>(item);
        events.push_back(chunk.Seq);
        parts.push_back(chunk.RowSets.size());
    };
    auto finish = [&] {
        events.push_back(0);
    };
    auto write = [&](int64_t rows) {
        auto rowSet = CountedRows(rows, &destroyed);
        EXPECT_EQ(code->Write(state.get(), rowSet), ETaskResult::OK);
        Release(&rowSet);
    };
    write(2);
    TRemoteSinkState* queued = nullptr;
    ASSERT_TRUE(channel.SinkQueue().TryPop(queued));
    queued->Drain(send, finish);
    EXPECT_EQ(events, (std::vector<uint64_t>{1}));

    // Finish comes while the window holds back two rows.
    write(1);
    write(1);
    EXPECT_EQ(code->Finish(state.get()), ETaskResult::OK);
    EXPECT_FALSE(channel.SinkQueue().TryPop(queued));
    EXPECT_TRUE(state->Confirm(1, send, finish));
    EXPECT_EQ(events, (std::vector<uint64_t>{1, 2, 0}));
    EXPECT_EQ(parts, (std::vector<size_t>{1, 2}));
    EXPECT_TRUE(state->Confirm(2, send, finish));
    EXPECT_EQ(events, (std::vector<uint64_t>{1, 2, 0}));
    EXPECT_FALSE(channel.SinkQueue().TryPop(queued));
    EXPECT_EQ(destroyed.load(), 3);

    // An empty stream finishes at once.
    auto [emptyCode, emptyState] = MakeRemoteSink(3, TActorId{}, 4, CountedLayouts, channel, limits);
    events.clear();
    EXPECT_EQ(emptyCode->Finish(emptyState.get()), ETaskResult::OK);
    ASSERT_TRUE(channel.SinkQueue().TryPop(queued));
    queued->Drain(send, finish);
    EXPECT_EQ(events, (std::vector<uint64_t>{0}));
}

// A CTE stream carries the segment of each batch from the sink's Write to the source's Next.
TEST(DistributedScheduler, RemoteCteStreamCarriesTheSegmentOfEachBatch) {
    using namespace NQdb::NScheduler;
    std::atomic<int> destroyed = 0;
    TNotifyCounter wakeups;
    TActorNotificationChannel channel(wakeups, TNotifyCounter::Actor, 2, 2);
    auto [sinkCode, sinkState] = MakeRemoteCteSink(1, TActorId{}, 2, CountedLayouts, channel);
    auto [sourceCode, sourceState] = MakeRemoteCteSource(2, TActorId{}, 1, channel);
    const std::vector<std::pair<uint32_t, int64_t>> batches{{2, 1}, {0, 2}, {2, 3}};
    for (const auto [segment, rows] : batches) {
        auto rowSet = CountedRows(rows, &destroyed);
        EXPECT_EQ(sinkCode->Write(sinkState.get(), rowSet, segment), ETaskResult::OK);
        Release(&rowSet);
    }
    // Less than a chunk waits for the finish.
    TRemoteSinkState* queued = nullptr;
    EXPECT_FALSE(channel.SinkQueue().TryPop(queued));
    EXPECT_EQ(sinkCode->Finish(sinkState.get()), ETaskResult::OK);
    std::vector<TDataChunk> chunks;
    bool finished = false;
    ASSERT_TRUE(channel.SinkQueue().TryPop(queued));
    queued->Drain([&](TStreamItem&& item) {
        chunks.push_back(std::move(std::get<TDataChunk>(item)));
    }, [&] {
        finished = true;
    });
    EXPECT_TRUE(finished);
    ASSERT_EQ(chunks.size(), 1u);
    EXPECT_EQ(chunks[0].Segments, (std::vector<uint32_t>{2, 0, 2}));
    ASSERT_TRUE(sourceState->Push(std::move(chunks[0])));
    std::vector<std::pair<uint32_t, int64_t>> received;
    TRowSet rowSet{};
    uint32_t segment = 0;
    while (sourceCode->Next(sourceState.get(), rowSet, segment) == ETaskResult::OK) {
        received.emplace_back(segment, rowSet.RowCount);
        Release(&rowSet);
    }
    EXPECT_EQ(received, batches);
    EXPECT_EQ(destroyed.load(), 3);
}

// A full-chunk stream sends less than a chunk only for a full outbox or its finish.
TEST(DistributedScheduler, RemoteSinkWithFullChunksHoldsAPartialChunk) {
    using namespace NQdb::NScheduler;
    std::atomic<int> destroyed = 0;
    TNotifyCounter wakeups;
    TActorNotificationChannel channel(wakeups, TNotifyCounter::Actor, 2, 2);
    auto [code, state] = MakeRemoteSink(1, TActorId{}, 2, CountedLayouts, channel,
        {.OutboxCapacity = 4, .OutboxBytes = 1 << 20, .ChunkBytes = 256, .WindowBytes = 1 << 20, .WindowChunks = 16,
            .FullChunks = true});
    std::vector<std::vector<int64_t>> sent;
    bool finished = false;
    auto send = [&](TStreamItem&& item) {
        auto& chunk = std::get<TDataChunk>(item);
        auto& rows = sent.emplace_back();
        for (const auto& rowSet : chunk.RowSets) {
            rows.push_back(rowSet.RowCount);
        }
    };
    auto finish = [&] {
        finished = true;
    };
    auto write = [&](int64_t rows) {
        auto rowSet = CountedRows(rows, &destroyed);
        const auto result = code->Write(state.get(), rowSet);
        Release(&rowSet);
        return result;
    };
    TRemoteSinkState* queued = nullptr;

    // Four row sets of 192 bytes fill the outbox: the fifth wakes the actor.
    for (const int64_t rows : {1, 1, 1, 2}) {
        EXPECT_EQ(write(rows), ETaskResult::OK);
    }
    EXPECT_FALSE(channel.SinkQueue().TryPop(queued));
    EXPECT_EQ(write(1), ETaskResult::WAITING);
    ASSERT_TRUE(channel.SinkQueue().TryPop(queued));
    queued->Drain(send, finish);
    EXPECT_EQ(sent, (std::vector<std::vector<int64_t>>{{1, 1, 1, 2}}));

    // A full chunk goes at once.
    EXPECT_EQ(write(20), ETaskResult::OK);
    EXPECT_FALSE(channel.SinkQueue().TryPop(queued));
    EXPECT_EQ(write(8), ETaskResult::OK);
    ASSERT_TRUE(channel.SinkQueue().TryPop(queued));
    queued->Drain(send, finish);
    EXPECT_EQ(sent.back(), (std::vector<int64_t>{20, 8}));

    // The finish sends the rest, then itself.
    EXPECT_EQ(write(1), ETaskResult::OK);
    EXPECT_FALSE(channel.SinkQueue().TryPop(queued));
    EXPECT_EQ(code->Finish(state.get()), ETaskResult::OK);
    ASSERT_TRUE(channel.SinkQueue().TryPop(queued));
    queued->Drain(send, finish);
    EXPECT_EQ(sent.back(), (std::vector<int64_t>{1}));
    EXPECT_TRUE(finished);
    EXPECT_EQ(destroyed.load(), 8);
}

// A row pushed while the actor leaves Drain must still be picked up or announced.
TEST(DistributedScheduler, RemoteSinkNeverStrandsARowAgainstConcurrentDrain) {
    using namespace NQdb::NScheduler;
    constexpr uint64_t total = 20000;
    std::atomic<int> destroyed = 0;
    TNotifyCounter wakeups;
    TActorNotificationChannel channel(wakeups, TNotifyCounter::Actor, 2, 2);
    auto [code, state] = MakeRemoteSink(1, TActorId{}, 2, {}, channel,
        {.OutboxCapacity = 4, .WindowBytes = 1 << 20, .WindowChunks = 1 << 20});
    std::thread worker([&] {
        for (uint64_t i = 0; i < total; ++i) {
            auto rowSet = CountedRows(1, &destroyed);
            while (code->Write(state.get(), rowSet) != ETaskResult::OK) {
                std::this_thread::yield();
            }
            Release(&rowSet);
        }
        while (code->Finish(state.get()) != ETaskResult::OK) {
            std::this_thread::yield();
        }
    });
    uint64_t sent = 0;
    bool finished = false;
    auto send = [&](TStreamItem&& item) {
        auto& chunk = std::get<TDataChunk>(item);
        sent += chunk.RowSets.size();
    };
    auto finish = [&] {
        finished = true;
    };
    const auto deadline = NNet::TClock::now() + std::chrono::seconds(30);
    TRemoteSinkState* queued = nullptr;
    while (!finished && NNet::TClock::now() < deadline) {
        if (channel.SinkQueue().TryPop(queued)) {
            queued->Drain(send, finish);
        }
    }
    worker.join();
    EXPECT_TRUE(finished);
    EXPECT_EQ(sent, total);
}

// The queues are sized by the number of states, so a Write or Finish never fails to wake the actor.
TEST(DistributedScheduler, NotificationChannelHoldsEveryState) {
    using namespace NQdb::NScheduler;
    std::atomic<int> destroyed = 0;
    TNotifyCounter wakeups;
    TActorNotificationChannel channel(wakeups, TNotifyCounter::Actor, 3, 3);
    std::vector<std::shared_ptr<TRemoteSinkState>> sinks;
    std::vector<std::shared_ptr<TRemoteSourceState>> sources;
    for (uint64_t id = 1; id <= 3; ++id) {
        auto [sinkCode, sinkState] = MakeRemoteSink(id, TActorId{}, 0, {}, channel);
        auto rowSet = CountedRows(1, &destroyed);
        EXPECT_EQ(sinkCode->Write(sinkState.get(), rowSet), ETaskResult::OK);
        Release(&rowSet);
        sinks.push_back(sinkState);
        auto [sourceCode, sourceState] = MakeRemoteSource(id, TActorId{}, 0, channel);
        sourceState->Push(TDataChunk(id, 1, {CountedRows(1, &destroyed)}));
        TRowSet out;
        EXPECT_EQ(sourceCode->Next(sourceState.get(), out), ETaskResult::OK);
        Release(&out);
        sources.push_back(sourceState);
    }
    TRemoteSinkState* sink = nullptr;
    TRemoteSourceState* source = nullptr;
    for (int i = 0; i < 3; ++i) {
        EXPECT_TRUE(channel.SinkQueue().TryPop(sink));
        EXPECT_TRUE(channel.SourceQueue().TryPop(source));
    }
    EXPECT_FALSE(channel.SinkQueue().TryPop(sink));
    EXPECT_FALSE(channel.SourceQueue().TryPop(source));
}

// The wakes of scans whose sources waited share one TNotify, as the other queues do; a scan is
// queued once until the actor takes it.
TEST(DistributedScheduler, NotificationChannelQueuesScanWakes) {
    using namespace NQdb::NScheduler;
    TNotifyCounter wakeups;
    TActorNotificationChannel channel(wakeups, TNotifyCounter::Actor, 0, 0, 0, 2);
    channel.NotifyScan(0);
    channel.NotifyScan(1);
    // Still queued: the second wake of scan 0 adds nothing.
    channel.NotifyScan(0);
    EXPECT_EQ(wakeups.Sends.load(), 1u);
    size_t scan = 0;
    EXPECT_TRUE(channel.ScanQueue().TryPop(scan));
    EXPECT_EQ(scan, 0u);
    channel.TakeScan(0);
    EXPECT_TRUE(channel.ScanQueue().TryPop(scan));
    EXPECT_EQ(scan, 1u);
    EXPECT_FALSE(channel.ScanQueue().TryPop(scan));
    // Taken: its next wake queues it again.
    channel.NotifyScan(0);
    EXPECT_TRUE(channel.ScanQueue().TryPop(scan));
    EXPECT_EQ(scan, 0u);
}

TEST(DistributedScheduler, RemoteSourceConfirmsConsumedChunks) {
    using namespace NQdb::NScheduler;
    std::atomic<int> destroyed = 0;
    TNotifyCounter wakeups;
    TActorNotificationChannel channel(wakeups, TNotifyCounter::Actor, 2, 2);
    auto [code, state] = MakeRemoteSource(2, TActorId{}, 1, channel, 2);
    // A chunk with a row set of each count of rows; a refused one releases them.
    auto push = [&](uint64_t seq, std::vector<int64_t> counts) {
        std::vector<TRowSet> rowSets;
        for (const auto rows : counts) {
            rowSets.push_back(CountedRows(rows, &destroyed));
        }
        return state->Push(TDataChunk(2, seq, std::move(rowSets)));
    };
    TRowSet rowSet{};
    auto next = [&] {
        const auto result = code->Next(state.get(), rowSet);
        if (result == ETaskResult::OK) {
            Release(&rowSet);
        }
        return result;
    };

    EXPECT_TRUE(push(1, {1}));
    EXPECT_FALSE(push(3, {3}));
    EXPECT_TRUE(push(2, {2}));
    EXPECT_FALSE(push(3, {3}));
    // Received chunks are not confirmed before the source task takes them.
    TRemoteSourceState* queued = nullptr;
    EXPECT_FALSE(channel.SourceQueue().TryPop(queued));
    EXPECT_EQ(state->TakeApplied(), 0);

    ASSERT_EQ(next(), ETaskResult::OK);
    EXPECT_EQ(rowSet.RowCount, 1);
    ASSERT_TRUE(channel.SourceQueue().TryPop(queued));
    EXPECT_EQ(queued->TakeApplied(), 1);
    EXPECT_EQ(queued->TakeApplied(), 0);

    // A chunk's row sets come in order, and pops between two wakes are
    // confirmed once, with the last Seq taken.
    EXPECT_TRUE(push(3, {3, 4}));
    ASSERT_EQ(next(), ETaskResult::OK);
    EXPECT_EQ(rowSet.RowCount, 2);
    ASSERT_EQ(next(), ETaskResult::OK);
    EXPECT_EQ(rowSet.RowCount, 3);
    ASSERT_EQ(next(), ETaskResult::OK);
    EXPECT_EQ(rowSet.RowCount, 4);
    EXPECT_EQ(next(), ETaskResult::WAITING);
    ASSERT_TRUE(channel.SourceQueue().TryPop(queued));
    EXPECT_FALSE(channel.SourceQueue().TryPop(queued));
    EXPECT_EQ(queued->TakeApplied(), 3);
    EXPECT_EQ(destroyed.load(), 6);
}

// "c<seq>:<rows>,..." for a chunk and "w<seq>:<time>" for a watermark of stream 2.
std::string SentItem(const TStreamItem& item) {
    if (const auto* chunk = std::get_if<TDataChunk>(&item)) {
        auto text = "c" + std::to_string(chunk->Seq) + ":";
        for (size_t i = 0; i < chunk->RowSets.size(); ++i) {
            text += (i ? "," : "") + std::to_string(chunk->RowSets[i].RowCount);
        }
        return text;
    }
    const auto& watermark = std::get<TWatermarkMessage>(item);
    EXPECT_EQ(watermark.DstTaskId, 2u);
    return "w" + std::to_string(watermark.Seq) + ":" + std::to_string(watermark.Time);
}

// A watermark ends the chunk before it and goes alone, with a Seq of its own: a chunk of no
// bytes that takes a place in the window.
TEST(DistributedScheduler, RemoteSinkSendsAWatermarkAsAChunkOfNoBytes) {
    using namespace NQdb::NScheduler;
    std::atomic<int> destroyed = 0;
    TNotifyCounter wakeups;
    TActorNotificationChannel channel(wakeups, TNotifyCounter::Actor, 2, 2);
    auto [code, state] = MakeRemoteSink(1, TActorId{}, 2, CountedLayouts, channel,
        {.OutboxCapacity = 4, .OutboxBytes = 1 << 20, .ChunkBytes = 1 << 20, .WindowBytes = 1 << 20,
            .WindowChunks = 2});
    std::vector<std::string> sent;
    auto send = [&](TStreamItem&& item) {
        sent.push_back(SentItem(item));
    };
    auto finish = [&] {
        sent.push_back("finish");
    };
    auto write = [&](int64_t rows) {
        auto rowSet = CountedRows(rows, &destroyed);
        const auto result = code->Write(state.get(), rowSet);
        Release(&rowSet);
        return result;
    };

    EXPECT_EQ(write(1), ETaskResult::OK);
    EXPECT_EQ(write(2), ETaskResult::OK);
    EXPECT_EQ(code->WriteWatermark(state.get(), {.Time = 10}), ETaskResult::OK);
    EXPECT_EQ(write(3), ETaskResult::OK);
    // The outbox holds four items of any kind.
    EXPECT_EQ(code->WriteWatermark(state.get(), {.Time = 20}), ETaskResult::WAITING);
    TRemoteSinkState* queued = nullptr;
    ASSERT_TRUE(channel.SinkQueue().TryPop(queued));
    queued->Drain(send, finish);
    // The chunk and the watermark fill the window of two, though its bytes leave room.
    EXPECT_EQ(sent, (std::vector<std::string>{"c1:1,2", "w2:10"}));
    EXPECT_EQ(state->InFlight, (std::deque<uint64_t>{CountedBytes(1) + CountedBytes(2), 0}));
    EXPECT_EQ(code->WriteWatermark(state.get(), {.Time = 20}), ETaskResult::OK);
    EXPECT_EQ(code->Finish(state.get()), ETaskResult::OK);
    EXPECT_FALSE(channel.SinkQueue().TryPop(queued));

    // Each confirm frees one place: the chunk of r3, then the watermark behind it and the finish.
    EXPECT_TRUE(state->Confirm(1, send, finish));
    EXPECT_EQ(sent.back(), "c3:3");
    EXPECT_TRUE(state->Confirm(2, send, finish));
    EXPECT_EQ(sent, (std::vector<std::string>{"c1:1,2", "w2:10", "c3:3", "w4:20", "finish"}));
    EXPECT_EQ(state->InFlightBytes, CountedBytes(3));
    EXPECT_EQ(destroyed.load(), 3);
}

// A source hands out chunks and watermarks in Seq order: a gap is refused, a watermark that
// does not rise is passed over, and the task pushes each one where it came.
TEST(DistributedScheduler, RemoteSourceHandsOutWatermarksInSeqOrder) {
    using namespace NQdb::NScheduler;
    std::atomic<int> destroyed = 0;
    TNotifyCounter wakeups;
    TActorNotificationChannel channel(wakeups, TNotifyCounter::Actor, 2, 2);
    auto [code, state] = MakeRemoteSource(2, TActorId{}, 1, channel, 8);
    EXPECT_TRUE(state->Push(TDataChunk(2, 1, {CountedRows(1, &destroyed)})));
    EXPECT_FALSE(state->Push(TWatermarkMessage{.DstTaskId = 2, .Seq = 3, .Time = 20}));
    EXPECT_TRUE(state->Push(TWatermarkMessage{.DstTaskId = 2, .Seq = 2, .Time = 10}));
    EXPECT_TRUE(state->Push(TDataChunk(2, 3, {CountedRows(2, &destroyed), CountedRows(3, &destroyed)})));
    EXPECT_TRUE(state->Push(TWatermarkMessage{.DstTaskId = 2, .Seq = 4, .Time = 10}));
    EXPECT_TRUE(state->Push(TWatermarkMessage{.DstTaskId = 2, .Seq = 5, .Time = 20}));
    EXPECT_FALSE(state->Push(TDataChunk(2, 5, {CountedRows(4, &destroyed)})));
    EXPECT_EQ(destroyed.load(), 1);

    TOneToOneConnection lane(8);
    TSourceTask task(code, state, TOutputPort{.Connection = &lane});
    // A run that pushed a watermark answers OK, which wakes the consumer.
    std::vector<ETaskResult> results;
    for (int run = 0; run < 6; ++run) {
        results.push_back(task.Execute());
    }
    EXPECT_EQ(results, (std::vector<ETaskResult>{ETaskResult::OK, ETaskResult::OK, ETaskResult::OK,
        ETaskResult::OK, ETaskResult::OK, ETaskResult::WAITING}));
    EXPECT_EQ(LaneItems(lane), (std::vector<std::string>{"r1", "w10", "r2", "r3", "w20"}));
    EXPECT_EQ(state->TakeApplied(), 5u);

    // An idle mark passes though its time does not rise; a watermark is the last item of the stream.
    EXPECT_TRUE(state->Push(TWatermarkMessage{.DstTaskId = 2, .Seq = 6, .Time = 20, .Idle = true}));
    EXPECT_TRUE(state->Push(TWatermarkMessage{.DstTaskId = 2, .Seq = 7, .Time = 30}));
    state->Finish();
    EXPECT_EQ(task.Execute(), ETaskResult::OK);
    EXPECT_EQ(task.Execute(), ETaskResult::OK);
    EXPECT_EQ(task.Execute(), ETaskResult::FINISHED);
    EXPECT_EQ(LaneItems(lane), (std::vector<std::string>{"i20", "w30"}));
    EXPECT_EQ(destroyed.load(), 4);
}

// A chunk ends an idle mark, so the sender's next one goes out though its time has not moved;
// the source task, which cannot tell whether the rows reached its consumer, sends W between.
TEST(DistributedScheduler, RemoteSourceSendsAnIdleMarkAgainAfterAChunk) {
    using namespace NQdb::NScheduler;
    std::atomic<int> destroyed = 0;
    TNotifyCounter wakeups;
    TActorNotificationChannel channel(wakeups, TNotifyCounter::Actor, 2, 2);
    auto [code, state] = MakeRemoteSource(2, TActorId{}, 1, channel, 8);
    EXPECT_TRUE(state->Push(TWatermarkMessage{.DstTaskId = 2, .Seq = 1, .Time = 20, .Idle = true}));
    EXPECT_TRUE(state->Push(TDataChunk(2, 2, {CountedRows(1, &destroyed)})));
    EXPECT_TRUE(state->Push(TWatermarkMessage{.DstTaskId = 2, .Seq = 3, .Time = 20, .Idle = true}));

    TOneToOneConnection lane(8);
    TSourceTask task(code, state, TOutputPort{.Connection = &lane});
    for (int run = 0; run < 4; ++run) {
        task.Execute();
    }
    EXPECT_EQ(LaneItems(lane), (std::vector<std::string>{"i20", "r1", "w20", "i20"}));
    EXPECT_EQ(destroyed.load(), 1);
}

// A CTE stream takes no watermark, as its sink task takes none.
TEST(DistributedScheduler, RemoteCteSourceFailsOnAWatermark) {
    using namespace NQdb::NScheduler;
    TNotifyCounter wakeups;
    TActorNotificationChannel channel(wakeups, TNotifyCounter::Actor, 2, 2);
    auto [code, state] = MakeRemoteCteSource(2, TActorId{}, 1, channel);
    ASSERT_TRUE(state->Push(TWatermarkMessage{.DstTaskId = 2, .Seq = 1, .Time = 10}));
    TRowSet rowSet{};
    uint32_t segment = 0;
    EXPECT_THROW(code->Next(state.get(), rowSet, segment), std::logic_error);
}

// The sender's lane refuses a watermark that goes down, so one at a remote source means a
// broken stream.
TEST(DistributedScheduler, RemoteSourceFailsOnAWatermarkThatGoesDown) {
    using namespace NQdb::NScheduler;
    TNotifyCounter wakeups;
    TActorNotificationChannel channel(wakeups, TNotifyCounter::Actor, 2, 2);
    TRemoteSourceState state(2, TActorId{}, 1, channel, 4);
    ASSERT_TRUE(state.Push(TWatermarkMessage{.DstTaskId = 2, .Seq = 1, .Time = 10}));
    ASSERT_TRUE(state.Push(TWatermarkMessage{.DstTaskId = 2, .Seq = 2, .Time = 5}));
    TRowSet rowSet{};
    uint32_t segment = 0;
    EXPECT_EQ(state.Next(rowSet, segment), ETaskResult::WAITING);
    EXPECT_EQ(state.Watermark().Time, 10u);
    try {
        state.Next(rowSet, segment);
        ADD_FAILURE() << "a watermark that goes down passed";
    } catch (const std::logic_error& error) {
        EXPECT_STREQ(error.what(), "remote source 2: the watermark went down from 10 to 5");
    }
}

TEST(DistributedScheduler, ValidatesRemoteEndpoints) {
    using namespace NQdb::NScheduler;
    TNotifyCounter wakeups;
    TActorNotificationChannel channel(wakeups, TNotifyCounter::Actor, 2, 2);
    auto [sinkCode, sinkState] = MakeRemoteSink(1, TActorId{}, 2, {}, channel);
    auto [sourceCode, sourceState] = MakeRemoteSource(2, TActorId{}, 1, channel);
    auto connection = std::make_unique<TOneToOneConnection>();
    auto* connectionPtr = connection.get();
    connectionPtr->SetRowLayouts({TValueLayout{.Width = 8}});
    TTaskGraph graph;
    auto& source = graph.AddOwnedNode(std::make_unique<TSourceTask>(
        nullptr, nullptr, TOutputPort{.Connection = connectionPtr}));
    auto& sink = graph.AddOwnedNode(std::make_unique<TSinkTask>(
        nullptr, nullptr, TInputPort{.Connection = connectionPtr}));
    graph.AddOwnedEdge(source, sink, std::move(connection));
    graph.MarkExternal(sink, 1);
    graph.MarkExternal(source, 2);
    const auto sealed = Unwrap(graph.Seal());

    auto endpoint = [](uint64_t id, ERemoteEndpointKind kind) {
        return TRemoteEndpoint{.Id = id, .Kind = kind};
    };
    const std::vector<TRemoteEndpoint> good{
        endpoint(1, ERemoteEndpointKind::Sink), endpoint(2, ERemoteEndpointKind::Source)};
    EXPECT_EQ(ValidateEndpoints(sealed, good), "");
    // Every source or sink without code needs an endpoint: a null Code would crash the scheduler.
    const std::vector<TRemoteEndpoint> sinkOnly{endpoint(1, ERemoteEndpointKind::Sink)};
    EXPECT_NE(ValidateEndpoints(sealed, sinkOnly), "");
    EXPECT_NE(ValidateEndpoints(sealed, {}), "");
    connectionPtr->SetRowLayouts({});
    EXPECT_NE(ValidateEndpoints(sealed, good), "");
    connectionPtr->SetRowLayouts({TValueLayout{.Width = 8}});
    const std::vector<TRemoteEndpoint> missing{endpoint(3, ERemoteEndpointKind::Sink)};
    EXPECT_NE(ValidateEndpoints(sealed, missing), "");
    const std::vector<TRemoteEndpoint> swapped{
        endpoint(1, ERemoteEndpointKind::Source), endpoint(2, ERemoteEndpointKind::Sink)};
    EXPECT_NE(ValidateEndpoints(sealed, swapped), "");
    const std::vector<TRemoteEndpoint> twice{
        endpoint(1, ERemoteEndpointKind::Sink), endpoint(1, ERemoteEndpointKind::Sink)};
    EXPECT_NE(ValidateEndpoints(sealed, twice), "");

    // A node that already has code is not a remote endpoint.
    static_cast<TSinkTask*>(sink.Task)->BindCode(sinkCode, sinkState);
    EXPECT_NE(ValidateEndpoints(sealed, good), "");
    const std::vector<TRemoteEndpoint> sourceOnly{endpoint(2, ERemoteEndpointKind::Source)};
    EXPECT_EQ(ValidateEndpoints(sealed, sourceOnly), "");
    static_cast<TSourceTask*>(source.Task)->BindCode(sourceCode, sourceState);
    EXPECT_NE(ValidateEndpoints(sealed, sourceOnly), "");
}

// A CTE source and sink take the CTE kinds of endpoint, not the rowset ones.
TEST(DistributedScheduler, ValidatesCteEndpoints) {
    using namespace NQdb::NScheduler;
    auto connection = std::make_unique<TOneToOneConnection>();
    auto* connectionPtr = connection.get();
    auto spool = std::make_shared<TCteSpool>(1, std::vector<TValueLayout>{{.Width = 8}});
    TTaskGraph graph;
    auto& source = graph.AddOwnedNode(std::make_unique<TCteSourceTask>(
        spool, false, std::vector<TOutputPort>{{.Connection = connectionPtr}}));
    auto& sink = graph.AddOwnedNode(std::make_unique<TCteSinkTask>(
        spool, std::vector<uint32_t>{0}, std::vector<TInputPort>{{.Connection = connectionPtr}}));
    graph.AddOwnedEdge(source, sink, std::move(connection));
    graph.MarkExternal(sink, 1);
    graph.MarkExternal(source, 2);
    const auto sealed = Unwrap(graph.Seal());
    EXPECT_EQ(static_cast<TCteSinkTask*>(sink.Task)->RowLayouts().size(), 1u);

    const std::vector<TRemoteEndpoint> good{
        {.Id = 1, .Kind = ERemoteEndpointKind::CteSink}, {.Id = 2, .Kind = ERemoteEndpointKind::CteSource}};
    EXPECT_EQ(ValidateEndpoints(sealed, good), "");
    const std::vector<TRemoteEndpoint> rowset{
        {.Id = 1, .Kind = ERemoteEndpointKind::Sink}, {.Id = 2, .Kind = ERemoteEndpointKind::Source}};
    EXPECT_EQ(ValidateEndpoints(sealed, rowset), "external node 1 is not a sink task");
    const std::vector<TRemoteEndpoint> sinkOnly{good[0]};
    EXPECT_EQ(ValidateEndpoints(sealed, sinkOnly), "a cte source task without code has no endpoint");
}

// Two relays in one fragment: the endpoints of every root are checked.
TEST(DistributedScheduler, ValidatesRemoteEndpointsOfEveryRoot) {
    using namespace NQdb::NScheduler;
    TTaskGraph graph;
    std::vector<TRemoteEndpoint> endpoints;
    for (uint64_t sinkId : {1, 3}) {
        auto connection = std::make_unique<TOneToOneConnection>();
        auto* connectionPtr = connection.get();
        connectionPtr->SetRowLayouts({TValueLayout{.Width = 8}});
        auto& source = graph.AddOwnedNode(std::make_unique<TSourceTask>(
            nullptr, nullptr, TOutputPort{.Connection = connectionPtr}));
        auto& sink = graph.AddOwnedNode(std::make_unique<TSinkTask>(
            nullptr, nullptr, TInputPort{.Connection = connectionPtr}));
        graph.AddOwnedEdge(source, sink, std::move(connection));
        graph.MarkExternal(sink, sinkId);
        graph.MarkExternal(source, sinkId + 1);
        endpoints.push_back({.Id = sinkId, .Kind = ERemoteEndpointKind::Sink});
        endpoints.push_back({.Id = sinkId + 1, .Kind = ERemoteEndpointKind::Source});
    }
    const auto sealed = Unwrap(graph.Seal());
    ASSERT_EQ(sealed.Graphs().size(), 1u);
    ASSERT_EQ(sealed.Graphs().front().size(), 2u);
    EXPECT_EQ(ValidateEndpoints(sealed, endpoints), "");
    endpoints.pop_back();
    EXPECT_EQ(ValidateEndpoints(sealed, endpoints), "a source task without code has no endpoint");
}

namespace {

// Counts what each compute actor reports to the query actor.
class TReportProbe : public IActor {
public:
    TReportProbe(std::map<std::string, int>& statuses, std::vector<std::string>& errors)
        : Statuses_(statuses)
        , Errors_(errors)
    {}

    void Receive(TMessageId messageId, TBlob blob, TActorContext::TPtr ctx) override {
        auto lock = ProbeWrite();
        if (!lock) {
            return;
        }
        if (messageId == TComputeStatus::MessageId) {
            ++Statuses_[ctx->Sender().ToString()];
            // As the query actor answers: a compute actor on another node stops without answers.
            ctx->Send<TQueryStatus>(ctx->Sender(), TQueryStatus{});
        } else {
            ASSERT_EQ(messageId, TComputeError::MessageId);
            Errors_.push_back(ReadMessage<TComputeError>(blob).Message);
        }
    }

private:
    std::map<std::string, int>& Statuses_;
    std::vector<std::string>& Errors_;
};

// Plays the query actor at the end of a pipeline: hands the rows of each chunk
// to `onRows`, confirms the chunk to sink `sinkId` and records the finish. Like
// the query actor, it takes no watermark. A sink on another node sends decoded,
// compacted rows; one on this node hands over its row set.
class TResultProbe : public IActor {
public:
    TResultProbe(uint64_t sinkId, std::function<void(const TRowSet&)> onRows, std::atomic<bool>& finished)
        : SinkId_(sinkId)
        , OnRows_(std::move(onRows))
        , Finished_(finished)
    {}

    void Receive(TMessageId messageId, TBlob blob, TActorContext::TPtr ctx) override {
        auto lock = ProbeWrite();
        if (!lock) {
            return;
        }
        if (messageId == TFinish::MessageId) {
            Finished_.store(true);
            return;
        }
        ASSERT_EQ(messageId, TDataChunk::MessageId);
        // The chunk releases its rows: a decoded one here, a handed-over one with the blob.
        const auto confirm = [&](const TDataChunk& chunk) {
            for (const auto& rowSet : chunk.RowSets) {
                OnRows_(rowSet);
            }
            ctx->Send<TDataConfirm>(ctx->Sender(), TDataConfirm{.SinkId = SinkId_, .LastApplied = chunk.Seq});
        };
        if (blob.Type == TBlob::PointerType::Far) {
            confirm(DeserializeFar<TDataChunk>(blob));
        } else {
            confirm(DeserializeNear<TDataChunk>(blob));
        }
    }

protected:
    uint64_t SinkId_;

private:
    std::function<void(const TRowSet&)> OnRows_;
    std::atomic<bool>& Finished_;
};

// The compute actor of the next stage: it applies chunks and watermarks in Seq order and
// confirms both, as TRemoteSourceState does.
class TStageProbe final : public TResultProbe {
public:
    TStageProbe(uint64_t sinkId, std::function<void(const TRowSet&)> onRows, std::atomic<bool>& finished,
        std::function<void(const TWatermarkMessage&)> onWatermark)
        : TResultProbe(sinkId, std::move(onRows), finished)
        , OnWatermark_(std::move(onWatermark))
    {}

    void Receive(TMessageId messageId, TBlob blob, TActorContext::TPtr ctx) override {
        if (messageId != TWatermarkMessage::MessageId) {
            TResultProbe::Receive(messageId, std::move(blob), std::move(ctx));
            return;
        }
        auto lock = ProbeWrite();
        if (!lock) {
            return;
        }
        const auto watermark = ReadMessage<TWatermarkMessage>(blob);
        OnWatermark_(watermark);
        ctx->Send<TDataConfirm>(ctx->Sender(), TDataConfirm{.SinkId = SinkId_, .LastApplied = watermark.Seq});
    }

private:
    std::function<void(const TWatermarkMessage&)> OnWatermark_;
};

} // namespace

// CA1 (follower): [parquet scan -> filter -> remote sink], lowered from SQL ->
// CA2 (leader): [remote source -> remote sink] -> the result probe (follower).
// Both graphs arrive as bytes with the query's kernel image, CA2's across nodes.
TEST(DistributedScheduler, TwoComputeActorsMoveRowsThroughRemoteTasks) {
    using namespace NQdb::NScheduler;
    const auto fragment = LowerFragment("SELECT id FROM t WHERE id % 3 <> 0");

    // One per node: the runtime of each node wakes its own actor.
    auto followerResources = std::make_shared<TRuntimeResources>();
    auto leaderResources = std::make_shared<TRuntimeResources>();
    for (const auto& resources : {followerResources, leaderResources}) {
        resources->Scheduler.WorkerCount = 2;
        resources->Scheduler.StatusPeriodMs = 5;
    }
    TTestCluster cluster;
    std::map<std::string, int> statuses;
    std::vector<std::string> errors;
    std::vector<int32_t> ids;
    std::atomic<bool> finished = false;
    const auto query = cluster.Follower.Register(std::make_unique<TReportProbe>(statuses, errors));
    const auto result = cluster.Follower.Register(std::make_unique<TResultProbe>(1, [&](const TRowSet& rowSet) {
        const auto* data = reinterpret_cast<const int32_t*>(rowSet.Columns[0].Data);
        ids.insert(ids.end(), data, data + rowSet.RowCount);
    }, finished));
    cluster.Attach(*followerResources, cluster.Follower);
    cluster.Attach(*leaderResources, cluster.Leader);
    const auto ca1 = cluster.Follower.Register(std::unique_ptr<IActor>(CreateComputeActor(followerResources)));
    const auto ca2 = cluster.Leader.Register(std::unique_ptr<IActor>(CreateComputeActor(leaderResources)));

    cluster.Follower.Send<TTaskGraphMessage>(query, ca1, GraphMessage(
        fragment.Spec, {RelayEndpoints(ca2)[0]}, fragment.KernelImage));
    // One kernel image per query: CA2 loads it although its relay runs no kernel.
    cluster.Follower.Send<TTaskGraphMessage>(query, ca2, GraphMessage(
        RelaySpec({{.Width = 4}}), RelayEndpoints(result, ca1), fragment.KernelImage));

    // The deadline only guards against a hang.
    const auto deadline = NNet::TClock::now() + std::chrono::seconds(60);
    auto reported = [&] {
        return statuses.contains(ca1.ToString()) && statuses.contains(ca2.ToString());
    };
    while ((!finished.load() || !reported()) && errors.empty() && NNet::TClock::now() < deadline) {
        cluster.Pump();
    }
    EXPECT_TRUE(finished.load());
    EXPECT_TRUE(reported());
    EXPECT_EQ(errors, std::vector<std::string>{});

    cluster.Follower.Send<TPoison>(query, ca1, TPoison{});
    cluster.Leader.Send<TPoison>(query, ca2, TPoison{});
    cluster.Pump();

    std::vector<int32_t> expected;
    for (int32_t id = 0; id < 256; ++id) {
        if (id % 3 != 0) {
            expected.push_back(id);
        }
    }
    EXPECT_EQ(ids, expected);
}

TEST(DistributedScheduler, ComputeActorReportsKernelImagesItCannotLoad) {
    const auto fragment = LowerFragment("SELECT id FROM t WHERE id % 3 <> 0");
    auto truncated = fragment.KernelImage;
    truncated.pop_back();
    auto unknownEntry = DeserializeKernelImage(fragment.KernelImage);
    unknownEntry.Entrypoints.at(0).at(0) = "qdb_no_such_kernel";

    auto resources = std::make_shared<TRuntimeResources>();
    TTestCluster cluster;
    std::map<std::string, int> statuses;
    std::vector<std::string> errors;
    const auto query = cluster.Follower.Register(std::make_unique<TReportProbe>(statuses, errors));
    const auto actor = cluster.SpawnComputeActor(resources, cluster.Follower);
    // The last image has no kernels for the filter.
    for (const auto& image : {truncated, SerializeKernelImage(unknownEntry), SerializeKernelImage({})}) {
        const auto before = errors.size();
        cluster.Follower.Send<TTaskGraphMessage>(query, actor, GraphMessage(
            fragment.Spec, {RelayEndpoints()[0]}, image));
        cluster.PumpUntil([&] {
            return errors.size() > before;
        });
    }
    ASSERT_EQ(errors.size(), 3u);
    EXPECT_NE(errors[0].find("truncated"), std::string::npos);
    EXPECT_NE(errors[1].find("link failed"), std::string::npos);
    EXPECT_NE(errors[2].find("kernel index"), std::string::npos);
    for (const auto& error : errors) {
        EXPECT_NE(error.find("cannot start graph"), std::string::npos) << error;
    }
    cluster.Follower.Send<TPoison>(query, actor, TPoison{});
    cluster.Pump();
}

namespace {

class TBlackHole : public IActor {
public:
    void Receive(TMessageId, TBlob, TActorContext::TPtr) override { }
};

// Rows with `columns` columns for a sink whose layout count differs.
TRowSet UnsendableRows(int64_t columns, bool selection, std::atomic<int>* destroyed) {
    static TColumn storage[2] = {};
    static uint8_t selected[1] = {1};
    auto rows = CountedRows(1, destroyed);
    rows.Columns = storage;
    rows.ColumnCount = columns;
    rows.Selection = selection ? selected : nullptr;
    return rows;
}

} // namespace

// The relay gets a row set that does not match its sink's layouts, so the send
// fails and must reach the query actor as TComputeError.
TEST(DistributedScheduler, ComputeActorReportsAFailedSendAndReleasesTheRowSet) {
    using namespace NQdb::NScheduler;
    struct TCase {
        int64_t Columns;
        bool Selection;
        size_t Layouts;
    };
    for (const auto& c : {TCase{2, false, 1}, TCase{1, false, 2}}) {
        std::atomic<int> destroyed = 0;
        auto resources = std::make_shared<TRuntimeResources>();
        resources->Scheduler.WorkerCount = 2;
        TTestCluster cluster;
        std::map<std::string, int> statuses;
        std::vector<std::string> errors;
        const auto query = cluster.Follower.Register(std::make_unique<TReportProbe>(statuses, errors));
        const auto peer = cluster.Leader.Register(std::make_unique<TBlackHole>());
        const auto actor = cluster.SpawnComputeActor(resources, cluster.Follower);
        cluster.Follower.Send<TTaskGraphMessage>(query, actor, GraphMessage(
            RelaySpec(std::vector(c.Layouts, TValueLayout{.Width = 8})), RelayEndpoints(peer, peer)));
        cluster.Follower.Send<TDataChunk>(query, actor,
            TDataChunk(2, 1, {UnsendableRows(c.Columns, c.Selection, &destroyed)}));
        cluster.PumpUntil([&] {
            return !errors.empty() && destroyed.load() >= 1;
        });
        ASSERT_EQ(errors.size(), 1u);
        EXPECT_NE(errors[0].find("compute actor failed"), std::string::npos);
        EXPECT_GE(destroyed.load(), 1);
        cluster.Follower.Send<TPoison>(query, actor, TPoison{});
        cluster.Pump();
    }
}

// The peer never confirms, so the window stays closed and the rows stay queued.
TEST(DistributedScheduler, RemoteSinkReleasesItsOutboxOnTeardown) {
    using namespace NQdb::NScheduler;
    std::atomic<int> destroyed = 0;
    // No more chunks than the source's inbox holds; each row set alone fills the
    // sink's byte window (8 MB of 8-byte rows, never read on a single node).
    constexpr int produced = 8;
    {
        auto resources = std::make_shared<TRuntimeResources>();
        resources->Scheduler.WorkerCount = 2;
        TTestCluster cluster;
        std::map<std::string, int> statuses;
        std::vector<std::string> errors;
        const auto query = cluster.Follower.Register(std::make_unique<TReportProbe>(statuses, errors));
        const auto peer = cluster.Follower.Register(std::make_unique<TBlackHole>());
        const auto actor = cluster.SpawnComputeActor(resources, cluster.Follower);
        cluster.Follower.Send<TTaskGraphMessage>(query, actor, GraphMessage(RelaySpec(), RelayEndpoints(peer, peer)));
        for (uint64_t seq = 1; seq <= produced; ++seq) {
            cluster.Follower.Send<TDataChunk>(query, actor, TDataChunk(2, seq, {CountedRows(1 << 20, &destroyed)}));
        }
        cluster.PumpFor(std::chrono::milliseconds(200));
        EXPECT_EQ(errors, std::vector<std::string>{});
        cluster.Follower.Send<TPoison>(query, actor, TPoison{});
        cluster.Pump();
    }
    EXPECT_EQ(destroyed.load(), produced);
}

namespace {

// One int64 column with `values`; only the rows with selection[i] != 0 are real.
struct TSelectedInts {
    std::vector<int64_t> Values;
    std::vector<uint8_t> Selection;
    std::vector<int64_t> OriginalValues;
    std::vector<uint8_t> OriginalSelection;
    std::atomic<bool>* Intact = nullptr;
    TColumn Column{};
};

// `intact` is set on destruction: true if the sender's buffers were not modified.
TRowSet SelectedInts(std::vector<int64_t> values, std::vector<uint8_t> selection, std::atomic<bool>* intact) {
    auto* data = new TSelectedInts{.Values = values, .Selection = selection,
        .OriginalValues = values, .OriginalSelection = selection, .Intact = intact};
    data->Column.Data = reinterpret_cast<char*>(data->Values.data());
    return TRowSet{
        .ColumnCount = 1,
        .RowCount = static_cast<int64_t>(data->Values.size()),
        .Columns = &data->Column,
        .Selection = data->Selection.data(),
        .Destroy = [](TRowSet* rowSet) {
            auto* data = static_cast<TSelectedInts*>(rowSet->Private);
            data->Intact->store(data->Values == data->OriginalValues &&
                data->Selection == data->OriginalSelection && rowSet->RowCount == 4);
            delete data;
        },
        .Private = data,
        .RefCount = 1,
    };
}

} // namespace

// A compute actor on the follower relays a selected row set to the result
// probe on the leader: only the selected rows cross, the sender's stay intact.
TEST(DistributedScheduler, SelectedRowsCrossNodesCompacted) {
    using namespace NQdb::NScheduler;
    std::atomic<bool> senderIntact = false;
    std::vector<int64_t> received;
    std::atomic<bool> finished = false;
    auto resources = std::make_shared<TRuntimeResources>();
    resources->Scheduler.WorkerCount = 2;
    TTestCluster cluster;
    std::map<std::string, int> statuses;
    std::vector<std::string> errors;
    const auto query = cluster.Follower.Register(std::make_unique<TReportProbe>(statuses, errors));
    const auto result = cluster.Leader.Register(std::make_unique<TResultProbe>(1, [&](const TRowSet& rowSet) {
        const auto* data = reinterpret_cast<const int64_t*>(rowSet.Columns[0].Data);
        received.insert(received.end(), data, data + rowSet.RowCount);
    }, finished));
    const auto peer = cluster.Follower.Register(std::make_unique<TBlackHole>());
    const auto actor = cluster.SpawnComputeActor(resources, cluster.Follower);
    cluster.Follower.Send<TTaskGraphMessage>(query, actor, GraphMessage(RelaySpec(), RelayEndpoints(result, peer)));
    cluster.Follower.Send<TDataChunk>(query, actor,
        TDataChunk(2, 1, {SelectedInts({10, 20, 30, 40}, {1, 0, 1, 0}, &senderIntact)}));
    cluster.Follower.Send<TFinish>(query, actor, TFinish{.DstTaskId = 2});
    const auto deadline = NNet::TClock::now() + std::chrono::seconds(10);
    while (!finished.load() && errors.empty() && NNet::TClock::now() < deadline) {
        cluster.Pump();
    }
    EXPECT_TRUE(finished.load());
    EXPECT_EQ(errors, std::vector<std::string>{});
    cluster.Follower.Send<TPoison>(query, actor, TPoison{});
    // The loop that writes or reads the chunk releases its rows after it.
    cluster.PumpUntil([&] {
        return senderIntact.load();
    });
    EXPECT_EQ(received, (std::vector<int64_t>{10, 30}));
    EXPECT_TRUE(senderIntact.load());
}

namespace {

// Keeps every chunk it gets, as a sort or the build of a join keeps its input until it ends.
class TChunkHoarder : public IActor {
public:
    explicit TChunkHoarder(std::vector<TDataChunk>& chunks)
        : Chunks_(chunks)
    {}

    void Receive(TMessageId messageId, TBlob blob, TActorContext::TPtr) override {
        ASSERT_EQ(messageId, TDataChunk::MessageId);
        // Parsed on the loop of the connection, so its row sets point into the read buffers.
        ASSERT_EQ(blob.Type, TBlob::PointerType::Near);
        auto chunk = std::move(*static_cast<TDataChunk*>(blob.Data.get()));
        if (auto lock = ProbeWrite()) {
            Chunks_.push_back(std::move(chunk));
        }
    }

private:
    std::vector<TDataChunk>& Chunks_;
};

} // namespace

// A receiver keeps what it received, as a sort or a join build does, and the connection reads
// on, though the received row sets keep 80 MiB of its 16 MiB read chunks.
TEST(DistributedScheduler, PoolReceiverHoldsWhatItReceived) {
    constexpr int64_t Rows = 128 << 10;
    constexpr uint64_t Chunks = 80;
    static const std::vector<int64_t> values(Rows, 7);
    static TColumn column{.Data = reinterpret_cast<char*>(const_cast<int64_t*>(values.data()))};
    const std::vector<NQdb::TValueLayout> layouts{{.Width = 8}};
    std::vector<TDataChunk> received;
    TTestCluster cluster;
    const auto hoarder = cluster.Follower.Register(std::make_unique<TChunkHoarder>(received));
    for (uint64_t seq = 1; seq <= Chunks; ++seq) {
        // A view with RefCount 0: the chunk never releases it.
        const TRowSet rows{.ColumnCount = 1, .RowCount = Rows, .Columns = &column};
        cluster.Leader.Send<TDataChunk>(hoarder, hoarder, TDataChunk(1, seq, {rows}, layouts.data()));
    }
    cluster.PumpUntil([&] {
        return received.size() == Chunks;
    });
    EXPECT_EQ(received.size(), Chunks);
    received.clear();
}

// qdbd opts TDataChunk in on both sides: the nodes write chunks on the loops of their sockets,
// and the inbound connections parse them there into Near chunks.
TEST(DistributedSerialization, ChunkPayloadWriterAndDeserializerRoundTrip) {
    TMessagesFactory factory;
    RegisterMessages(factory);
    EXPECT_EQ(factory.PayloadWriter(TDataChunk::MessageId), nullptr);
    factory.RegisterPayloadWriter<TDataChunk>();
    factory.RegisterDeserializer<TDataChunk>();
    EXPECT_NE(factory.PayloadWriter(TDataChunk::MessageId), nullptr);

    std::atomic<bool> intact = false;
    const std::vector<NQdb::TValueLayout> layouts{{.Width = 8}};
    auto* chunk = new TDataChunk(2, 1, {SelectedInts({10, 20, 30, 40}, {1, 0, 1, 0}, &intact)}, layouts.data());
    TBlob near{TBlob::TRawPtr(chunk, TBlobDeleter{[](void* ptr) {
        delete static_cast<TDataChunk*>(ptr);
    }}), sizeof(TDataChunk), TBlob::PointerType::Near};
    auto parsed = factory.DeserializeFar(TDataChunk::MessageId, factory.SerializeFar(TDataChunk::MessageId, std::move(near)));
    ASSERT_EQ(parsed.Type, TBlob::PointerType::Near);
    const auto& rowSet = static_cast<const TDataChunk*>(parsed.Data.get())->RowSets.at(0);
    ASSERT_EQ(rowSet.RowCount, 2);
    const auto* data = reinterpret_cast<const int64_t*>(rowSet.Columns[0].Data);
    EXPECT_EQ(data[0], 10);
    EXPECT_EQ(data[1], 30);
    EXPECT_TRUE(intact.load());
}

namespace {

// A compute actor on node 1 sends to Result on node 2, which does not listen yet: the chunk
// waits in node 1's node to node 2 as an object. Once the node holds it, the actor is stopped,
// which destroys its graph; only then does node 2 listen and get what was queued.
struct TChunkQueuedAtStop : TProbePump {
    TChunkQueuedAtStop() {
        RegisterMessages(Factory);
        Factory.RegisterPayloadWriter<TDataChunk>();
        Factory.RegisterDeserializer<TDataChunk>();
        Sender.Listen(SenderPort);
        Sender.Connect(2, NNet::THostPort("127.0.0.1", ReceiverPort), Factory);
        Sender.Attach(Compile);
        Resources->Scheduler.WorkerCount = 2;
        Resources->Runtime = &Sender.Runtime();
        Resources->Compile = &Compile;
        Query = Sender.Register(std::make_unique<TReportProbe>(Statuses, Errors));
        Peer = Sender.Register(std::make_unique<TBlackHole>());
        Actor = Sender.Register(std::unique_ptr<IActor>(CreateComputeActor(Resources)));
        Sender.Start();
    }

    ~TChunkQueuedAtStop() {
        StopLoops([this] {
            if (Receiver) {
                Receiver->Stop();
            }
            Sender.Stop();
        });
    }

    // The bytes framed into the node to node 2, whose first message is the chunk.
    uint64_t Framed() {
        auto& node = Sender.Node();
        std::lock_guard lock(node.ProducerLock());
        return node.Offset();
    }

    void Stop() {
        PumpUntil([&] {
            return Framed() > 0 || !Errors.empty();
        });
        ASSERT_GT(Framed(), 0u);
        const auto actors = Sender.ActorsSize();
        Sender.Send<TPoison>(Query, Actor, TPoison{});
        PumpUntil([&] {
            return Sender.ActorsSize() < actors;
        });
        ASSERT_EQ(Sender.ActorsSize(), actors - 1);
    }

    // Node 2 hands the rows it gets to `onRows`. The node connects after its back-off of a
    // second; what the stopped actor had not queued yet never comes, so after the first rows
    // the test takes what else arrives within a short while.
    void Receive(std::function<void(const TRowSet&)> onRows, const std::vector<int64_t>& received) {
        Receiver = std::make_unique<TTestNode>(2, ActorThreads);
        Receiver->Listen(ReceiverPort);
        Receiver->Connect(1, NNet::THostPort("127.0.0.1", SenderPort), Factory);
        Receiver->RegisterWellKnown(Result.ActorId(), std::make_unique<TResultProbe>(1, std::move(onRows), Finished));
        Receiver->Start();
        PumpUntil([&] {
            return !received.empty();
        });
        const auto deadline = NNet::TClock::now() + std::chrono::milliseconds(200);
        while (!Finished.load() && NNet::TClock::now() < deadline) {
            Pump();
        }
    }

    // The nodes write and parse with it, so it outlives them.
    TMessagesFactory Factory;
    const std::array<int, 2> Ports = FreePorts<2>();
    const int SenderPort = Ports[0];
    const int ReceiverPort = Ports[1];
    TTestNode Sender{1, ActorThreads};
    // Declared after the sender, so it stops before the sender's system goes.
    TCompileThread Compile;
    std::shared_ptr<TRuntimeResources> Resources = std::make_shared<TRuntimeResources>();
    std::map<std::string, int> Statuses;
    std::vector<std::string> Errors;
    TActorId Query;
    TActorId Peer;
    TActorId Actor;
    const TActorId Result{2, 5, WellKnownCookie};
    std::atomic<bool> Finished = false;
    std::unique_ptr<TTestNode> Receiver;
};

// The lowered `sql`, whose sink sends to node 2 while the actor is stopped. Returns the
// int column `column` of the rows node 2 got; `width` is its byte width.
std::vector<int64_t> RunLoweredWithChunkQueuedAtStop(const std::string& sql, size_t width, bool& finished,
    std::vector<std::string>& errors)
{
    const auto fragment = LowerFragment(sql);
    std::vector<int64_t> received;
    TChunkQueuedAtStop scenario;
    scenario.Sender.Send<TTaskGraphMessage>(scenario.Query, scenario.Actor, GraphMessage(
        fragment.Spec, {RelayEndpoints(scenario.Result)[0]}, fragment.KernelImage));
    EXPECT_NO_FATAL_FAILURE(scenario.Stop());
    if (::testing::Test::HasFatalFailure()) {
        return received;
    }
    scenario.Receive([&](const TRowSet& rowSet) {
        const char* data = rowSet.Columns[0].Data;
        for (int64_t row = 0; row < rowSet.RowCount; ++row) {
            if (!rowSet.Selection || rowSet.Selection[row]) {
                int64_t value = 0;
                if (width == 4) {
                    int32_t narrow;
                    std::memcpy(&narrow, data + row * width, width);
                    value = narrow;
                } else {
                    std::memcpy(&value, data + row * width, width);
                }
                received.push_back(value);
            }
        }
    }, received);
    finished = scenario.Finished.load();
    errors = scenario.Errors;
    return received;
}

} // namespace

// A relay's chunk waits for the loop of its node's socket while its compute actor is stopped:
// the chunk holds its rows and the layouts of the graph that is gone, and node 2 gets it intact.
TEST(DistributedScheduler, ChunkWaitingForItsSocketOutlivesItsComputeActor) {
    std::atomic<bool> senderIntact = false;
    std::vector<int64_t> received;
    TChunkQueuedAtStop scenario;
    auto& sender = scenario.Sender;
    sender.Send<TTaskGraphMessage>(scenario.Query, scenario.Actor,
        GraphMessage(RelaySpec(), RelayEndpoints(scenario.Result, scenario.Peer)));
    sender.Send<TDataChunk>(scenario.Query, scenario.Actor,
        TDataChunk(2, 1, {SelectedInts({10, 20, 30, 40}, {1, 0, 1, 0}, &senderIntact)}));
    sender.Send<TFinish>(scenario.Query, scenario.Actor, TFinish{.DstTaskId = 2});
    ASSERT_NO_FATAL_FAILURE(scenario.Stop());
    // Not serialized yet: the queued chunk still holds the rows.
    EXPECT_FALSE(senderIntact.load());
    scenario.Receive([&](const TRowSet& rowSet) {
        const auto* data = reinterpret_cast<const int64_t*>(rowSet.Columns[0].Data);
        for (int64_t row = 0; row < rowSet.RowCount; ++row) {
            received.push_back(data[row]);
        }
    }, received);
    EXPECT_EQ(scenario.Errors, std::vector<std::string>{});
    EXPECT_EQ(received, (std::vector<int64_t>{10, 30}));
    scenario.PumpUntil([&] {
        return senderIntact.load();
    });
    EXPECT_TRUE(senderIntact.load());
}

// The same with the rows of the engine: adopted kernel output of an aggregate and of a join,
// and CTE spool views. Each queued row arrives intact; with the finish, all of them.
TEST(DistributedScheduler, AggregateChunkWaitingForItsSocketOutlivesItsComputeActor) {
    bool finished = false;
    std::vector<std::string> errors;
    const auto received = RunLoweredWithChunkQueuedAtStop("SELECT count(*) FROM t GROUP BY id % 4", 8, finished, errors);
    EXPECT_EQ(errors, std::vector<std::string>{});
    ASSERT_FALSE(received.empty());
    EXPECT_LE(received.size(), 4u);
    for (const auto value : received) {
        EXPECT_EQ(value, 64);
    }
    if (finished) {
        EXPECT_EQ(received.size(), 4u);
    }
}

TEST(DistributedScheduler, JoinChunkWaitingForItsSocketOutlivesItsComputeActor) {
    bool finished = false;
    std::vector<std::string> errors;
    auto received = RunLoweredWithChunkQueuedAtStop("SELECT a.id FROM t a JOIN t b ON a.id = b.id", 4, finished, errors);
    EXPECT_EQ(errors, std::vector<std::string>{});
    ASSERT_FALSE(received.empty());
    std::sort(received.begin(), received.end());
    EXPECT_EQ(std::adjacent_find(received.begin(), received.end()), received.end());
    EXPECT_GE(received.front(), 0);
    EXPECT_LT(received.back(), 256);
    if (finished) {
        EXPECT_EQ(received.size(), 256u);
    }
}

TEST(DistributedScheduler, CteChunkWaitingForItsSocketOutlivesItsComputeActor) {
    bool finished = false;
    std::vector<std::string> errors;
    const auto received = RunLoweredWithChunkQueuedAtStop(
        "WITH c AS (SELECT id FROM t WHERE id < 8) SELECT id FROM c UNION ALL SELECT id FROM c", 4, finished, errors);
    EXPECT_EQ(errors, std::vector<std::string>{});
    ASSERT_FALSE(received.empty());
    std::map<int64_t, int> counts;
    for (const auto value : received) {
        EXPECT_GE(value, 0);
        EXPECT_LT(value, 8);
        ++counts[value];
    }
    for (const auto& [value, count] : counts) {
        EXPECT_LE(count, 2) << value;
    }
    if (finished) {
        EXPECT_EQ(received.size(), 16u);
    }
}

// The relay's sink sends to a probe on its own node: the probe gets the sink's
// row set, selection included, and the rows stay alive while it reads them.
TEST(DistributedScheduler, RemoteSinkHandsItsRowsToAPeerOnItsNode) {
    using namespace NQdb::NScheduler;
    std::atomic<bool> senderIntact = false;
    std::vector<int64_t> received;
    std::atomic<bool> finished = false;
    auto resources = std::make_shared<TRuntimeResources>();
    resources->Scheduler.WorkerCount = 2;
    TTestCluster cluster;
    std::map<std::string, int> statuses;
    std::vector<std::string> errors;
    const auto query = cluster.Follower.Register(std::make_unique<TReportProbe>(statuses, errors));
    const auto result = cluster.Follower.Register(std::make_unique<TResultProbe>(1, [&](const TRowSet& rowSet) {
        // Set only when the row set is destroyed.
        EXPECT_FALSE(senderIntact.load());
        const auto* data = reinterpret_cast<const int64_t*>(rowSet.Columns[0].Data);
        for (int64_t row = 0; row < rowSet.RowCount; ++row) {
            if (!rowSet.Selection || rowSet.Selection[row]) {
                received.push_back(data[row]);
            }
        }
    }, finished));
    const auto peer = cluster.Follower.Register(std::make_unique<TBlackHole>());
    const auto actor = cluster.SpawnComputeActor(resources, cluster.Follower);
    cluster.Follower.Send<TTaskGraphMessage>(query, actor, GraphMessage(RelaySpec(), RelayEndpoints(result, peer)));
    cluster.Follower.Send<TDataChunk>(query, actor,
        TDataChunk(2, 1, {SelectedInts({10, 20, 30, 40}, {1, 0, 1, 0}, &senderIntact)}));
    cluster.Follower.Send<TFinish>(query, actor, TFinish{.DstTaskId = 2});
    const auto deadline = NNet::TClock::now() + std::chrono::seconds(10);
    while (!finished.load() && errors.empty() && NNet::TClock::now() < deadline) {
        cluster.Pump();
    }
    EXPECT_TRUE(finished.load());
    EXPECT_EQ(errors, std::vector<std::string>{});
    cluster.Follower.Send<TPoison>(query, actor, TPoison{});
    // The loop that writes or reads the chunk releases its rows after it.
    cluster.PumpUntil([&] {
        return senderIntact.load();
    });
    EXPECT_EQ(received, (std::vector<int64_t>{10, 30}));
    EXPECT_TRUE(senderIntact.load());
}

// A chunk owns its references: a move hands them over, Take() gives them away,
// and the chunk that still holds them releases each once.
TEST(DistributedSerialization, DataChunkReleasesItsRowSetsOnce) {
    std::atomic<int> destroyed = 0;
    {
        TDataChunk chunk(2, 1, {CountedRows(1, &destroyed)});
        TDataChunk moved(std::move(chunk));
        TDataChunk assigned;
        assigned = std::move(moved);
        EXPECT_EQ(destroyed.load(), 0);
        assigned = TDataChunk(2, 2, {CountedRows(2, &destroyed), CountedRows(3, &destroyed)});
        EXPECT_EQ(destroyed.load(), 1);
        auto taken = assigned.Take();
        for (auto& rowSet : taken) {
            Release(&rowSet);
        }
        EXPECT_EQ(destroyed.load(), 3);
        TDataChunk view;
        view.RowSets = {{.RowCount = 3}};
    }
    EXPECT_EQ(destroyed.load(), 3);
}

// Every chunk a relay sends to a probe on its node is released exactly once.
TEST(DistributedScheduler, RemoteSinkReleasesEachDeliveredChunkOnce) {
    using namespace NQdb::NScheduler;
    std::atomic<int> destroyed = 0;
    std::atomic<bool> finished = false;
    int64_t rows = 0;
    auto resources = std::make_shared<TRuntimeResources>();
    resources->Scheduler.WorkerCount = 2;
    {
        TTestCluster cluster;
        std::map<std::string, int> statuses;
        std::vector<std::string> errors;
        const auto query = cluster.Follower.Register(std::make_unique<TReportProbe>(statuses, errors));
        const auto result = cluster.Follower.Register(std::make_unique<TResultProbe>(1, [&](const TRowSet& rowSet) {
            rows += rowSet.RowCount;
        }, finished));
        const auto peer = cluster.Follower.Register(std::make_unique<TBlackHole>());
        const auto actor = cluster.SpawnComputeActor(resources, cluster.Follower);
        cluster.Follower.Send<TTaskGraphMessage>(query, actor, GraphMessage(RelaySpec(), RelayEndpoints(result, peer)));
        for (uint64_t seq = 1; seq <= 3; ++seq) {
            cluster.Follower.Send<TDataChunk>(query, actor, TDataChunk(2, seq, {CountedRows(seq, &destroyed)}));
        }
        cluster.Follower.Send<TFinish>(query, actor, TFinish{.DstTaskId = 2});
        const auto deadline = NNet::TClock::now() + std::chrono::seconds(10);
        while (!finished.load() && errors.empty() && NNet::TClock::now() < deadline) {
            cluster.Pump();
        }
        EXPECT_TRUE(finished.load());
        EXPECT_EQ(errors, std::vector<std::string>{});
        cluster.Follower.Send<TPoison>(query, actor, TPoison{});
        cluster.Pump();
    }
    EXPECT_EQ(rows, 6);
    EXPECT_EQ(destroyed.load(), 3);
}

// A relay's sink sends to an actor on its node that is already gone: the
// undelivered chunk still releases its rows.
TEST(DistributedScheduler, RemoteSinkChunkToAStoppedActorIsReleased) {
    using namespace NQdb::NScheduler;
    std::atomic<bool> intact = false;
    auto resources = std::make_shared<TRuntimeResources>();
    resources->Scheduler.WorkerCount = 2;
    TTestCluster cluster;
    std::map<std::string, int> statuses;
    std::vector<std::string> errors;
    const auto query = cluster.Follower.Register(std::make_unique<TReportProbe>(statuses, errors));
    const auto dead = cluster.Follower.Register(std::make_unique<TBlackHole>());
    const auto alive = cluster.Follower.ActorsSize();
    cluster.Follower.Send<TPoison>(query, dead, TPoison{});
    cluster.PumpUntil([&] {
        return cluster.Follower.ActorsSize() < alive;
    });
    ASSERT_EQ(cluster.Follower.ActorsSize(), alive - 1) << "the peer did not stop";
    const auto confirms = cluster.Follower.Register(std::make_unique<TBlackHole>());
    const auto actor = cluster.SpawnComputeActor(resources, cluster.Follower);
    cluster.Follower.Send<TTaskGraphMessage>(query, actor, GraphMessage(RelaySpec(), RelayEndpoints(dead, confirms)));
    cluster.Follower.Send<TDataChunk>(query, actor,
        TDataChunk(2, 1, {SelectedInts({10, 20, 30, 40}, {1, 0, 1, 0}, &intact)}));
    cluster.Follower.Send<TFinish>(query, actor, TFinish{.DstTaskId = 2});
    cluster.PumpUntil([&] {
        return intact.load();
    });
    cluster.Follower.Send<TPoison>(query, actor, TPoison{});
    cluster.Pump();
    EXPECT_TRUE(intact.load()) << "the row set was never destroyed";
}

// A peer may start sending before the compute actor gets its graph: the chunks,
// the watermark between them and the finish wait for it, then the relay
// delivers them in order.
TEST(DistributedScheduler, ComputeActorKeepsWhatArrivesBeforeItsGraph) {
    using namespace NQdb::NScheduler;
    std::atomic<bool> senderIntact = false;
    std::atomic<bool> secondIntact = false;
    std::vector<std::string> received;
    std::atomic<bool> finished = false;
    auto resources = std::make_shared<TRuntimeResources>();
    resources->Scheduler.WorkerCount = 2;
    TTestCluster cluster;
    std::map<std::string, int> statuses;
    std::vector<std::string> errors;
    const auto query = cluster.Follower.Register(std::make_unique<TReportProbe>(statuses, errors));
    const auto result = cluster.Leader.Register(std::make_unique<TStageProbe>(1, [&](const TRowSet& rowSet) {
        const auto* data = reinterpret_cast<const int64_t*>(rowSet.Columns[0].Data);
        for (int64_t row = 0; row < rowSet.RowCount; ++row) {
            received.push_back(std::to_string(data[row]));
        }
    }, finished, [&](const TWatermarkMessage& watermark) {
        received.push_back("w" + std::to_string(watermark.Time));
    }));
    const auto peer = cluster.Follower.Register(std::make_unique<TBlackHole>());
    const auto actor = cluster.SpawnComputeActor(resources, cluster.Follower);
    cluster.Follower.Send<TDataChunk>(peer, actor,
        TDataChunk(2, 1, {SelectedInts({10, 20, 30, 40}, {1, 0, 1, 0}, &senderIntact)}));
    cluster.Follower.Send<TWatermarkMessage>(peer, actor, TWatermarkMessage{.DstTaskId = 2, .Seq = 2, .Time = 15});
    cluster.Follower.Send<TDataChunk>(peer, actor,
        TDataChunk(2, 3, {SelectedInts({50, 60, 70, 80}, {0, 1, 0, 1}, &secondIntact)}));
    cluster.Follower.Send<TFinish>(peer, actor, TFinish{.DstTaskId = 2});
    cluster.Pump();
    cluster.Follower.Send<TTaskGraphMessage>(query, actor, GraphMessage(RelaySpec(), RelayEndpoints(result, peer)));
    const auto deadline = NNet::TClock::now() + std::chrono::seconds(10);
    while (!finished.load() && errors.empty() && NNet::TClock::now() < deadline) {
        cluster.Pump();
    }
    EXPECT_TRUE(finished.load());
    EXPECT_EQ(errors, std::vector<std::string>{});
    cluster.Follower.Send<TPoison>(query, actor, TPoison{});
    // The loop that writes or reads the chunk releases its rows after it.
    cluster.PumpUntil([&] {
        return senderIntact.load() && secondIntact.load();
    });
    EXPECT_EQ(received, (std::vector<std::string>{"10", "30", "w15", "60", "80"}));
    EXPECT_TRUE(senderIntact.load());
    EXPECT_TRUE(secondIntact.load());
}

// A watermark out of Seq order is dropped like such a chunk, and the query actor hears of it.
TEST(DistributedScheduler, ComputeActorReportsAWatermarkOutOfOrder) {
    using namespace NQdb::NScheduler;
    std::atomic<bool> finished = false;
    auto resources = std::make_shared<TRuntimeResources>();
    resources->Scheduler.WorkerCount = 2;
    TTestCluster cluster;
    std::map<std::string, int> statuses;
    std::vector<std::string> errors;
    const auto query = cluster.Follower.Register(std::make_unique<TReportProbe>(statuses, errors));
    const auto result = cluster.Follower.Register(std::make_unique<TResultProbe>(1, [](const TRowSet&) {
    }, finished));
    const auto peer = cluster.Follower.Register(std::make_unique<TBlackHole>());
    const auto actor = cluster.SpawnComputeActor(resources, cluster.Follower);
    cluster.Follower.Send<TTaskGraphMessage>(query, actor, GraphMessage(RelaySpec(), RelayEndpoints(result, peer)));
    cluster.Follower.Send<TWatermarkMessage>(peer, actor, TWatermarkMessage{.DstTaskId = 2, .Seq = 2, .Time = 15});
    cluster.PumpUntil([&] {
        return !errors.empty();
    });
    EXPECT_EQ(errors, (std::vector<std::string>{
        "dropped watermark 2 for task 2: out of order or beyond the window"}));
    cluster.Follower.Send<TPoison>(query, actor, TPoison{});
    cluster.Pump();
}

namespace {

// Event times First, First + Step, ... up to Last, in batches of Batch rows. Its watermark is
// the last time it handed out, as a stream partition's, an idle mark once Idle; after the last
// batch it waits until Release.
struct TTimeStream {
    int64_t Next = 1;
    int64_t Step = 1;
    int64_t Last = 0;
    size_t Batch = 1;
    std::atomic<bool> Release = false;
    std::atomic<bool> Idle = false;
    uint64_t Watermark = 0;
};

struct TOwnedInts {
    std::vector<int64_t> Values;
    TColumn Column{};
};

TRowSet OwnedInts(std::vector<int64_t> values) {
    auto* data = new TOwnedInts{.Values = std::move(values)};
    data->Column.Data = reinterpret_cast<char*>(data->Values.data());
    return TRowSet{
        .ColumnCount = 1,
        .RowCount = static_cast<int64_t>(data->Values.size()),
        .Columns = &data->Column,
        .Destroy = [](TRowSet* rowSet) {
            delete static_cast<TOwnedInts*>(rowSet->Private);
        },
        .Private = data,
        .RefCount = 1,
    };
}

std::shared_ptr<NQdb::NScheduler::TSourceCode> TimeStreamCode() {
    using namespace NQdb::NScheduler;
    auto code = std::make_shared<TSourceCode>([](void* raw, TRowSet& rowSet) {
        auto& stream = *static_cast<TTimeStream*>(raw);
        if (stream.Next > stream.Last) {
            return stream.Release.load() ? ETaskResult::FINISHED : ETaskResult::WAITING;
        }
        std::vector<int64_t> times;
        for (; stream.Next <= stream.Last && times.size() < stream.Batch; stream.Next += stream.Step) {
            times.push_back(stream.Next);
        }
        stream.Watermark = static_cast<uint64_t>(times.back());
        rowSet = OwnedInts(std::move(times));
        return ETaskResult::OK;
    });
    code->Watermark = [](void* raw) {
        const auto& stream = *static_cast<TTimeStream*>(raw);
        return TWatermark{
            .Tag = stream.Idle.load() ? TWatermark::IdleTag : TWatermark::ActiveTag, .Time = stream.Watermark};
    };
    return code;
}

// The remote sinks of a graph built in the test, and what wakes their tasks.
struct TSenderSinks {
    std::shared_ptr<NQdb::NScheduler::TActorNotificationChannel> Channel;
    std::map<uint64_t, std::pair<std::shared_ptr<NQdb::NScheduler::TRemoteSinkState>,
        NQdb::NScheduler::TTaskNode*>> States;
    std::unique_ptr<NQdb::NScheduler::TSchedulerChannel> Wake;
};

// Plays the compute actor of those sinks as TComputeActor does: sends what they queue and hands
// them their confirms. Filled in before the graph runs, so before its first TNotify.
class TSinkDriver : public IActor {
public:
    explicit TSinkDriver(std::shared_ptr<TSenderSinks> sinks)
        : Sinks_(std::move(sinks))
    {}

    void Receive(TMessageId messageId, TBlob blob, TActorContext::TPtr ctx) override {
        // Also keeps it from waking a scheduler the test has left.
        auto lock = ProbeWrite();
        if (!lock) {
            return;
        }
        if (messageId == TNotify::MessageId) {
            Sinks_->Channel->ReleaseWakeup();
            NQdb::NScheduler::TRemoteSinkState* state = nullptr;
            while (Sinks_->Channel->SinkQueue().TryPop(state)) {
                state->SendQueue(ctx);
                Sinks_->Wake->Notify(Sinks_->States.at(state->Id).second);
            }
            return;
        }
        ASSERT_EQ(messageId, TDataConfirm::MessageId);
        const auto confirm = ReadMessage<TDataConfirm>(blob);
        auto& [state, node] = Sinks_->States.at(confirm.SinkId);
        EXPECT_TRUE(state->OnConfirm(confirm.LastApplied, ctx));
        Sinks_->Wake->Notify(node);
    }

private:
    std::shared_ptr<TSenderSinks> Sinks_;
};

} // namespace

// On the follower, stream A goes through a hash shuffle to remote sinks 2 and 3, and the slower
// stream B to remote sink 4. A compute actor on the leader gathers its sources 2, 3 and 4 into
// remote sink 1, which sends to a stage probe beside it. The probe sees the minimum of the
// streams' watermarks rise to B's last time while both streams wait, to A's once B is idle, and
// an idle mark at A's once A is idle too; never a row older than a watermark it saw.
TEST(DistributedScheduler, WatermarksCrossNodesThroughAShuffleToAGather) {
    using namespace NQdb::NScheduler;
    const std::vector<TValueLayout> layouts{{.Width = 8}};
    TGraphSpec spec;
    spec.Connections = {{.Kind = EConnectionKind::Gather, .SrcCount = 3, .RowLayouts = layouts}};
    spec.Nodes = {
        {.DebugKind = "source", .Body = TRemoteSourceNode{.Out = {0, 0}}},
        {.DebugKind = "source", .Body = TRemoteSourceNode{.Out = {0, 1}}},
        {.DebugKind = "source", .Body = TRemoteSourceNode{.Out = {0, 2}}},
        {.DebugKind = "sink", .Body = TRemoteSinkNode{.In = {0, 0}}},
    };
    spec.Edges = {
        {.Src = 0, .Dst = 3, .Connection = 0},
        {.Src = 1, .Dst = 3, .Connection = 0, .SrcLane = 1},
        {.Src = 2, .Dst = 3, .Connection = 0, .SrcLane = 2},
    };
    spec.Externals = {{.Id = 1, .Node = 3}, {.Id = 2, .Node = 0}, {.Id = 3, .Node = 1}, {.Id = 4, .Node = 2}};
    // Small windows, so that watermarks often wait for their places.
    const TRemoteStreamLimits limits{
        .OutboxCapacity = 4, .OutboxBytes = 1024, .ChunkBytes = 256, .WindowBytes = 1024, .WindowChunks = 2};

    // {false, time} for a row and {true, time} for a watermark, as the probe takes them.
    std::vector<std::pair<bool, int64_t>> received;
    std::atomic<uint64_t> lastWatermark = 0;
    std::optional<uint64_t> idleAt;
    std::atomic<bool> finished = false;
    auto resources = std::make_shared<TRuntimeResources>();
    resources->Scheduler.WorkerCount = 2;
    resources->Transport = {.OutboxRowSets = limits.OutboxCapacity, .OutboxBytes = limits.OutboxBytes,
        .ChunkBytes = limits.ChunkBytes, .WindowBytes = limits.WindowBytes, .WindowChunks = limits.WindowChunks};
    TTestCluster cluster;
    std::map<std::string, int> statuses;
    std::vector<std::string> errors;
    const auto query = cluster.Leader.Register(std::make_unique<TReportProbe>(statuses, errors));
    const auto result = cluster.Leader.Register(std::make_unique<TStageProbe>(1, [&](const TRowSet& rowSet) {
        const auto* data = reinterpret_cast<const int64_t*>(rowSet.Columns[0].Data);
        for (int64_t row = 0; row < rowSet.RowCount; ++row) {
            if (!rowSet.Selection || rowSet.Selection[row]) {
                received.emplace_back(false, data[row]);
            }
        }
    }, finished, [&](const TWatermarkMessage& watermark) {
        if (watermark.Idle) {
            idleAt = watermark.Time;
            return;
        }
        received.emplace_back(true, static_cast<int64_t>(watermark.Time));
        lastWatermark.store(watermark.Time);
    }));
    auto sinks = std::make_shared<TSenderSinks>();
    const auto driver = cluster.Follower.Register(std::make_unique<TSinkDriver>(sinks));
    const auto actor = cluster.SpawnComputeActor(resources, cluster.Leader);
    std::vector<TRemoteEndpoint> endpoints{{.Id = 1, .Kind = ERemoteEndpointKind::Sink, .PeerActor = result,
        .PeerTaskId = 2}};
    for (uint64_t id = 2; id <= 4; ++id) {
        endpoints.push_back({.Id = id, .Kind = ERemoteEndpointKind::Source, .PeerActor = driver, .PeerTaskId = id});
    }
    cluster.Leader.Send<TTaskGraphMessage>(query, actor, GraphMessage(spec, endpoints));

    // The sender: A -> shuffle by time -> sinks 2 and 3; B -> sink 4.
    sinks->Channel = std::make_shared<TActorNotificationChannel>(cluster.Follower.Runtime(), driver, 3, 0);
    std::shared_ptr<TTimeStream> streamA(new TTimeStream{.Last = 1000, .Batch = 10});
    std::shared_ptr<TTimeStream> streamB(new TTimeStream{.Next = 2, .Step = 2, .Last = 500, .Batch = 25});
    // A -> shuffle, shuffle -> sinks 2 and 3, B -> sink 4.
    std::vector<std::unique_ptr<IConnection>> lanes;
    for (int i = 0; i < 4; ++i) {
        lanes.push_back(std::make_unique<TOneToOneConnection>(2));
    }
    TTaskGraph graph;
    auto& sourceA = graph.AddOwnedNode(std::make_unique<TSourceTask>(
        TimeStreamCode(), streamA, TOutputPort{.Connection = lanes[0].get()}));
    auto& sourceB = graph.AddOwnedNode(std::make_unique<TSourceTask>(
        TimeStreamCode(), streamB, TOutputPort{.Connection = lanes[3].get()}));
    auto shuffleCode = std::make_shared<THashShuffleCode>(
        [](TRowSet* batch, uint64_t* hashes) {
            const auto* times = reinterpret_cast<const int64_t*>(batch->Columns[0].Data);
            for (int64_t row = 0; row < batch->RowCount; ++row) {
                hashes[row] = static_cast<uint64_t>(times[row]);
            }
            return true;
        },
        layouts, 16, 64, 1 << 20);
    auto& shuffle = graph.AddOwnedNode(std::make_unique<THashShuffleTask>(shuffleCode,
        TInputPort{.Connection = lanes[0].get()},
        std::vector<TOutputPort>{{.Connection = lanes[1].get()}, {.Connection = lanes[2].get()}}));
    std::array<TTaskNode*, 3> sinkNodes{};
    for (uint64_t id = 2; id <= 4; ++id) {
        auto [code, state] = MakeRemoteSink(id, actor, id, layouts, *sinks->Channel, limits);
        sinkNodes[id - 2] = &graph.AddOwnedNode(std::make_unique<TSinkTask>(
            code, state, TInputPort{.Connection = lanes[id - 1].get()}));
        sinks->States.emplace(id, std::pair{state, sinkNodes[id - 2]});
    }
    graph.AddOwnedEdge(sourceA, shuffle, std::move(lanes[0]));
    graph.AddOwnedEdge(shuffle, *sinkNodes[0], std::move(lanes[1]));
    graph.AddOwnedEdge(shuffle, *sinkNodes[1], std::move(lanes[2]));
    graph.AddOwnedEdge(sourceB, *sinkNodes[2], std::move(lanes[3]));
    const auto sealed = Unwrap(graph.Seal());
    TThreadedScheduler scheduler(sealed, TestWorkerPool(), 2);
    sinks->Wake = std::make_unique<TSchedulerChannel>(scheduler);
    ASSERT_TRUE(Succeeded(scheduler.Start()));

    // B's last time bounds the gather while both streams wait for more.
    cluster.PumpUntil([&] {
        return lastWatermark.load() >= 500 || !errors.empty();
    });
    EXPECT_EQ(errors, std::vector<std::string>{});
    EXPECT_EQ(lastWatermark.load(), 500u);
    const auto beforeIdle = received.size();
    // Idle B leaves the gather's minimum through remote sink and source 4, idle A through the shuffle.
    streamB->Idle.store(true);
    sinks->Wake->Notify(&sourceB);
    cluster.PumpUntil([&] {
        return lastWatermark.load() >= 1000 || !errors.empty();
    });
    EXPECT_EQ(lastWatermark.load(), 1000u);
    streamA->Idle.store(true);
    sinks->Wake->Notify(&sourceA);
    cluster.PumpUntil([&] {
        return idleAt || !errors.empty();
    });
    EXPECT_EQ(idleAt, 1000u);
    for (auto* stream : {streamA.get(), streamB.get()}) {
        stream->Release.store(true);
    }
    sinks->Wake->Notify(&sourceA);
    sinks->Wake->Notify(&sourceB);
    cluster.PumpUntil([&] {
        return finished.load() || !errors.empty();
    });
    EXPECT_TRUE(finished.load());
    if (!finished.load()) {
        // The senders wait for confirms of a failed run: stop them, so the test fails, not hangs.
        scheduler.Cancel();
    }
    EXPECT_TRUE(Succeeded(scheduler.Wait()));
    EXPECT_EQ(errors, std::vector<std::string>{});
    cluster.Leader.Send<TPoison>(query, actor, TPoison{});
    cluster.Pump();

    // Every row came, and none after a watermark above its time.
    std::multiset<int64_t> rows;
    int64_t watermark = 0;
    for (size_t i = 0; i < received.size(); ++i) {
        const auto [isWatermark, time] = received[i];
        if (isWatermark) {
            EXPECT_GT(time, watermark) << "the gather sends a watermark only when it rises";
            EXPECT_LE(time, i < beforeIdle ? 500 : 1000) << "w" << time;
            watermark = time;
            continue;
        }
        EXPECT_GE(time, watermark) << "row " << time << " after w" << watermark;
        rows.insert(time);
    }
    std::multiset<int64_t> expected;
    for (int64_t time = 1; time <= 1000; ++time) {
        expected.insert(time);
    }
    for (int64_t time = 2; time <= 500; time += 2) {
        expected.insert(time);
    }
    EXPECT_EQ(rows, expected);
}

// A chunk kept for a graph that never comes is released once, with the actor.
TEST(DistributedScheduler, ComputeActorReleasesWhatItKeptForAGraphThatNeverCame) {
    std::atomic<int> destroyed = 0;
    TTestCluster cluster;
    const auto peer = cluster.Follower.Register(std::make_unique<TBlackHole>());
    const auto actor = cluster.Follower.Register(
        std::unique_ptr<IActor>(CreateComputeActor(std::make_shared<TRuntimeResources>())));
    cluster.Follower.Send<TDataChunk>(peer, actor, TDataChunk(2, 1, {CountedRows(3, &destroyed)}));
    cluster.Pump();
    EXPECT_EQ(destroyed.load(), 0);
    cluster.Follower.Send<TPoison>(peer, actor, TPoison{});
    cluster.PumpUntil([&] {
        return destroyed.load() == 1;
    });
    EXPECT_EQ(destroyed.load(), 1);
}

// A chunk kept for a graph that then fails to start: the error reaches the
// query actor, and the rows are released once, with the actor.
TEST(DistributedScheduler, ComputeActorReleasesWhatItKeptForAGraphThatFailedToStart) {
    std::atomic<int> destroyed = 0;
    TTestCluster cluster;
    std::map<std::string, int> statuses;
    std::vector<std::string> errors;
    const auto query = cluster.Follower.Register(std::make_unique<TReportProbe>(statuses, errors));
    const auto peer = cluster.Follower.Register(std::make_unique<TBlackHole>());
    auto resources = std::make_shared<TRuntimeResources>();
    const auto actor = cluster.SpawnComputeActor(resources, cluster.Follower);
    cluster.Follower.Send<TDataChunk>(peer, actor, TDataChunk(2, 1, {CountedRows(3, &destroyed)}));
    cluster.Pump();
    // The relay's source has no endpoint, so the graph cannot start.
    cluster.Follower.Send<TTaskGraphMessage>(query, actor, GraphMessage(RelaySpec(), {RelayEndpoints(peer)[0]}));
    cluster.PumpUntil([&] {
        return !errors.empty();
    });
    ASSERT_EQ(errors.size(), 1u);
    EXPECT_NE(errors[0].find("cannot start graph"), std::string::npos) << errors[0];
    EXPECT_EQ(destroyed.load(), 0);
    cluster.Follower.Send<TPoison>(query, actor, TPoison{});
    cluster.PumpUntil([&] {
        return destroyed.load() == 1;
    });
    EXPECT_EQ(destroyed.load(), 1);
}

// One remote source feeds two remote sinks through a broadcast: a fragment
// with two roots, like the partitioner cuts them. Each sink sends every row.
TEST(DistributedScheduler, ComputeActorRunsAFragmentWithTwoRemoteSinks) {
    using namespace NQdb::NScheduler;
    TGraphSpec spec;
    spec.Connections = {{.Kind = EConnectionKind::Broadcast, .DstCount = 2, .RowLayouts = {{.Width = 8}}}};
    spec.Nodes = {
        {.DebugKind = "source", .Body = TRemoteSourceNode{.Out = {0, 0}}},
        {.DebugKind = "sink", .Body = TRemoteSinkNode{.In = {0, 0}}},
        {.DebugKind = "sink", .Body = TRemoteSinkNode{.In = {0, 1}}},
    };
    spec.Edges = {{.Src = 0, .Dst = 1, .Connection = 0}, {.Src = 0, .Dst = 2, .Connection = 0, .DstLane = 1}};
    spec.Externals = {{.Id = 1, .Node = 1}, {.Id = 2, .Node = 0}, {.Id = 3, .Node = 2}};

    std::atomic<bool> senderIntact = false;
    std::array<std::vector<int64_t>, 2> received;
    std::array<std::atomic<bool>, 2> finished{};
    auto resources = std::make_shared<TRuntimeResources>();
    resources->Scheduler.WorkerCount = 2;
    TTestCluster cluster;
    std::map<std::string, int> statuses;
    std::vector<std::string> errors;
    const auto query = cluster.Follower.Register(std::make_unique<TReportProbe>(statuses, errors));
    const auto peer = cluster.Follower.Register(std::make_unique<TBlackHole>());
    std::vector<TRemoteEndpoint> endpoints{{.Id = 2, .Kind = ERemoteEndpointKind::Source, .PeerActor = peer}};
    for (size_t i = 0; i < 2; ++i) {
        const uint64_t sinkId = 1 + 2 * i;
        const auto result = cluster.Leader.Register(std::make_unique<TResultProbe>(sinkId, [&, i](const TRowSet& rowSet) {
            const auto* data = reinterpret_cast<const int64_t*>(rowSet.Columns[0].Data);
            received[i].insert(received[i].end(), data, data + rowSet.RowCount);
        }, finished[i]));
        endpoints.push_back({.Id = sinkId, .Kind = ERemoteEndpointKind::Sink, .PeerActor = result});
    }
    const auto actor = cluster.SpawnComputeActor(resources, cluster.Follower);
    cluster.Follower.Send<TTaskGraphMessage>(query, actor, GraphMessage(spec, endpoints));
    cluster.Follower.Send<TDataChunk>(query, actor,
        TDataChunk(2, 1, {SelectedInts({10, 20, 30, 40}, {1, 0, 1, 0}, &senderIntact)}));
    cluster.Follower.Send<TFinish>(query, actor, TFinish{.DstTaskId = 2});
    const auto deadline = NNet::TClock::now() + std::chrono::seconds(10);
    while (!(finished[0].load() && finished[1].load()) && errors.empty() && NNet::TClock::now() < deadline) {
        cluster.Pump();
    }
    EXPECT_TRUE(finished[0].load());
    EXPECT_TRUE(finished[1].load());
    EXPECT_EQ(errors, std::vector<std::string>{});
    cluster.Follower.Send<TPoison>(query, actor, TPoison{});
    cluster.PumpUntil([&] {
        return senderIntact.load();
    });
    EXPECT_EQ(received[0], (std::vector<int64_t>{10, 30}));
    EXPECT_EQ(received[1], (std::vector<int64_t>{10, 30}));
    EXPECT_TRUE(senderIntact.load());
}

// Two relays in one fragment: relay 1 gets its rows and finishes while relay 0
// still waits on its remote source; relay 0 finishes once its rows arrive.
TEST(DistributedScheduler, ComputeActorFinishesARootWhileAnotherWaitsOnItsSource) {
    using namespace NQdb::NScheduler;
    TGraphSpec spec;
    spec.Connections = {{.RowLayouts = {{.Width = 8}}}, {.RowLayouts = {{.Width = 8}}}};
    spec.Nodes = {
        {.DebugKind = "source", .Body = TRemoteSourceNode{.Out = {0, 0}}},
        {.DebugKind = "sink", .Body = TRemoteSinkNode{.In = {0, 0}}},
        {.DebugKind = "source", .Body = TRemoteSourceNode{.Out = {1, 0}}},
        {.DebugKind = "sink", .Body = TRemoteSinkNode{.In = {1, 0}}},
    };
    spec.Edges = {{.Src = 0, .Dst = 1, .Connection = 0}, {.Src = 2, .Dst = 3, .Connection = 1}};
    // Relay i: source 2 + 2 * i -> sink 1 + 2 * i.
    spec.Externals = {{.Id = 1, .Node = 1}, {.Id = 2, .Node = 0}, {.Id = 3, .Node = 3}, {.Id = 4, .Node = 2}};

    std::array<std::atomic<bool>, 2> senderIntact{};
    std::array<std::vector<int64_t>, 2> received;
    std::array<std::atomic<bool>, 2> finished{};
    auto resources = std::make_shared<TRuntimeResources>();
    resources->Scheduler.WorkerCount = 2;
    TTestCluster cluster;
    std::map<std::string, int> statuses;
    std::vector<std::string> errors;
    const auto query = cluster.Follower.Register(std::make_unique<TReportProbe>(statuses, errors));
    const auto peer = cluster.Follower.Register(std::make_unique<TBlackHole>());
    std::vector<TRemoteEndpoint> endpoints;
    for (size_t i = 0; i < 2; ++i) {
        const uint64_t sinkId = 1 + 2 * i;
        const auto result = cluster.Leader.Register(std::make_unique<TResultProbe>(sinkId, [&, i](const TRowSet& rowSet) {
            const auto* data = reinterpret_cast<const int64_t*>(rowSet.Columns[0].Data);
            received[i].insert(received[i].end(), data, data + rowSet.RowCount);
        }, finished[i]));
        endpoints.push_back({.Id = sinkId + 1, .Kind = ERemoteEndpointKind::Source, .PeerActor = peer});
        endpoints.push_back({.Id = sinkId, .Kind = ERemoteEndpointKind::Sink, .PeerActor = result});
    }
    const auto actor = cluster.SpawnComputeActor(resources, cluster.Follower);
    cluster.Follower.Send<TTaskGraphMessage>(query, actor, GraphMessage(spec, endpoints));
    auto deliver = [&](size_t relay, std::vector<int64_t> values) {
        const uint64_t source = 2 + 2 * relay;
        cluster.Follower.Send<TDataChunk>(query, actor,
            TDataChunk(source, 1, {SelectedInts(std::move(values), {1, 0, 1, 0}, &senderIntact[relay])}));
        cluster.Follower.Send<TFinish>(query, actor, TFinish{.DstTaskId = source});
    };
    // The deadlines only guard against a hang.
    auto pumpUntil = [&](auto done, std::chrono::milliseconds limit) {
        const auto deadline = NNet::TClock::now() + limit;
        while (!done() && errors.empty() && NNet::TClock::now() < deadline) {
            cluster.Pump();
        }
    };

    deliver(1, {50, 60, 70, 80});
    pumpUntil([&] { return finished[1].load(); }, std::chrono::seconds(10));
    EXPECT_TRUE(finished[1].load());
    // The workers park with one root finished; relay 0 still waits.
    pumpUntil([] { return false; }, std::chrono::milliseconds(100));
    EXPECT_FALSE(finished[0].load());
    deliver(0, {10, 20, 30, 40});
    pumpUntil([&] { return finished[0].load(); }, std::chrono::seconds(10));
    EXPECT_TRUE(finished[0].load());
    EXPECT_EQ(errors, std::vector<std::string>{});
    cluster.Follower.Send<TPoison>(query, actor, TPoison{});
    cluster.PumpUntil([&] {
        return senderIntact[0].load() && senderIntact[1].load();
    });
    EXPECT_EQ(received[0], (std::vector<int64_t>{10, 30}));
    EXPECT_EQ(received[1], (std::vector<int64_t>{50, 70}));
    EXPECT_TRUE(senderIntact[0].load());
    EXPECT_TRUE(senderIntact[1].load());
}

constexpr const char* JoinSql = "SELECT a.id, b.id AS bid FROM t a JOIN t b ON a.id = b.id WHERE a.id % 5 = 0";

// A join and a cross join over four scan lanes per side, each colored into three
// fragments: shuffle and gather cuts move output ports, broadcast cuts input ports.
// Each fragment spec stands alone: the ports of its records, including those Apply
// moved, match its edges, and it holds the placeholders of its side of each cut.
TEST(DistributedScheduler, SplitsALoweredPlanIntoFragmentSpecs) {
    using namespace NQdb::NScheduler;
    TSettings settings;
    settings.ScanSplit.MaxScanTasks = 4;
    constexpr const char* crossJoinSql =
        "SELECT a.id, b.id AS bid FROM t a CROSS JOIN t b WHERE a.id % 5 = 0 AND b.id % 7 = 0";
    std::set<EReboundPort> rebound;
    for (const char* sql : {JoinSql, crossJoinSql}) {
        SCOPED_TRACE(sql);
        TSplitQuery query(sql, settings);
        auto& lowered = query.Lowered;
        auto plan = query.Partition(3);
        for (const auto& split : plan.Splits) {
            rebound.insert(split.ReboundPort);
        }

        const auto split = ApplySplit(lowered, std::move(plan));
        const auto fragments = ExtractFragmentSpecs(lowered);
        ASSERT_EQ(fragments.size(), 3u);
        ASSERT_EQ(split.Graphs().size(), 3u);
        auto image = CompileKernelImage(lowered.Kernels, *lowered.Annotation.Modules);
        std::vector<std::shared_ptr<TKernelSlot>> slots;
        for (size_t i = 0; i < image.Entrypoints.size(); ++i) {
            slots.push_back(std::make_shared<TKernelSlot>());
        }
        LoadKernelImage(image, slots);

        size_t nodes = 0;
        std::vector<std::unique_ptr<TTaskGraph>> graphs;
        std::vector<TSealedTaskGraph> sealed;
        for (const auto& fragment : fragments) {
            const auto bytes = SerializeGraphSpec(fragment);
            EXPECT_EQ(SerializeGraphSpec(DeserializeGraphSpec(bytes)), bytes);
            auto& graph = graphs.emplace_back(MaterializeGraph(DeserializeGraphSpec(bytes), &query.Sink, slots));
            sealed.push_back(Unwrap(graph->Seal()));
            nodes += graph->Nodes().size();
            // A no-op rebind finds a task's port bound to the lane of its edge.
            for (const auto& edge : graph->Edges()) {
                if (edge->Kind != ETaskEdgeKind::Rowset) {
                    continue;
                }
                const auto lane = [&](EPortKind kind, size_t index) {
                    return TPortRebind{.Kind = kind, .From = edge->Connection, .FromLane = index,
                        .To = edge->Connection, .ToLane = index};
                };
                EXPECT_TRUE(edge->Src->Task->RebindPort(lane(EPortKind::Output, edge->SrcLane)))
                    << edge->Src->DebugKind << " -> " << edge->Dst->DebugKind;
                EXPECT_TRUE(edge->Dst->Task->RebindPort(lane(EPortKind::Input, edge->DstLane)))
                    << edge->Src->DebugKind << " -> " << edge->Dst->DebugKind;
            }
        }
        EXPECT_EQ(nodes, lowered.Graph->Nodes().size());
        const auto cuts = split.Cuts();
        ASSERT_FALSE(cuts.empty());
        for (size_t i = 0; i < cuts.size(); ++i) {
            const auto* sinkNode = sealed.at(cuts[i].SinkColor).ExternalNode(2 * i);
            const auto* sourceNode = sealed.at(cuts[i].SourceColor).ExternalNode(2 * i + 1);
            ASSERT_TRUE(sinkNode && sourceNode);
            EXPECT_TRUE(dynamic_cast<const TSinkTask*>(sinkNode->Task));
            EXPECT_TRUE(dynamic_cast<const TSourceTask*>(sourceNode->Task));
        }
        size_t externals = 0;
        for (const auto& fragment : fragments) {
            externals += fragment.Externals.size();
        }
        EXPECT_EQ(externals, 2 * cuts.size());
    }
    EXPECT_EQ(rebound.size(), 2u) << "the plans should move both input and output ports";
}

// The lanes of a scan with morsels keep their row groups in their fragment, so
// each fragment's queue holds its own lanes' row groups and no other's.
TEST(DistributedScheduler, SplitsTheMorselsOfAScanByFragment) {
    using namespace NQdb::NScheduler;
    TSettings settings;
    settings.ScanSplit.MaxScanTasks = 4;
    settings.ScanSplit.MorselRows = 1;
    TSplitQuery query(JoinSql, settings);
    auto& lowered = query.Lowered;
    ApplySplit(lowered, query.Partition(3));
    const auto fragments = ExtractFragmentSpecs(lowered);
    ASSERT_EQ(fragments.size(), 3u);

    // Row groups by queue, then by fragment.
    std::map<uint32_t, std::map<size_t, std::vector<int32_t>>> queues;
    for (size_t fragment = 0; fragment < fragments.size(); ++fragment) {
        for (const auto& node : fragments[fragment].Nodes) {
            const auto* scan = std::get_if<TParquetScanNode>(&node.Body);
            if (!scan) {
                continue;
            }
            ASSERT_TRUE(scan->Morsels && scan->RowGroups);
            // One row group per morsel.
            EXPECT_EQ(scan->Morsels->Ends.size(), scan->RowGroups->size());
            auto& rowGroups = queues[scan->Morsels->Queue][fragment];
            rowGroups.insert(rowGroups.end(), scan->RowGroups->begin(), scan->RowGroups->end());
        }
    }
    ASSERT_EQ(queues.size(), 2u);
    for (const auto& [queue, byFragment] : queues) {
        EXPECT_GT(byFragment.size(), 1u) << "queue " << queue;
        std::vector<int32_t> all;
        for (const auto& [fragment, rowGroups] : byFragment) {
            all.insert(all.end(), rowGroups.begin(), rowGroups.end());
        }
        std::ranges::sort(all);
        std::vector<int32_t> expected(16);
        std::iota(expected.begin(), expected.end(), 0);
        EXPECT_EQ(all, expected) << "queue " << queue;
    }
}

// With dictionary strings on, each scan lane filters and decodes its codes in its own task:
// every cut carries dense rows, which the wire takes.
TEST(DistributedScheduler, CutsOnlyDenseRowsOfDictionaryScans) {
    using namespace NQdb::NScheduler;
    const std::string path = ::testing::TempDir() + "qdb_dictionary_split.parquet";
    {
        arrow::StringBuilder modes;
        arrow::Int64Builder ids;
        for (int64_t row = 0; row < 4000; ++row) {
            ASSERT_TRUE(modes.Append(row % 3 == 0 ? "MAIL" : "AIR").ok());
            ASSERT_TRUE(ids.Append(row).ok());
        }
        auto schema = arrow::schema({arrow::field("s", arrow::utf8(), false), arrow::field("id", arrow::int64(), false)});
        auto table = arrow::Table::Make(schema, {modes.Finish().ValueOrDie(), ids.Finish().ValueOrDie()});
        auto output = arrow::io::FileOutputStream::Open(path).ValueOrDie();
        ASSERT_TRUE(parquet::arrow::WriteTable(*table, arrow::default_memory_pool(), output, 500).ok());
    }
    TParquetFile source(path);
    TSettings settings;
    settings.ScanSplit.MaxScanTasks = 4;
    auto lowered = LowerSql("SELECT s, count(*) FROM t WHERE id % 7 <> 0 GROUP BY s", source, settings);
    auto carriesCodes = [](const IConnection& connection) {
        return std::ranges::any_of(connection.RowLayouts(), &TValueLayout::Dictionary);
    };
    size_t codeConnections = 0;
    for (const auto& connection : lowered.Graph->Connections()) {
        codeConnections += carriesCodes(*connection);
    }
    EXPECT_EQ(codeConnections, 0u);
    TNoSink sink;
    AttachSink(lowered, sink);
    TPartitioner partitioner(Unwrap(lowered.Graph->Seal()), 3);
    partitioner.Do();
    const auto split = ApplySplit(lowered, partitioner.TakePlan());
    ASSERT_FALSE(split.Cuts().empty());
    for (const auto& cut : split.Cuts()) {
        for (const auto* edge : cut.Sink->Inbound) {
            EXPECT_FALSE(carriesCodes(*edge->Connection)) << edge->Src->DebugKind;
        }
    }
    const auto fragments = ExtractFragmentSpecs(lowered);
    ASSERT_EQ(fragments.size(), 3u);
    size_t scans = 0;
    for (const auto& fragment : fragments) {
        size_t fragmentScans = 0;
        size_t decoders = 0;
        for (const auto& node : fragment.Nodes) {
            if (const auto* scan = std::get_if<TParquetScanNode>(&node.Body)) {
                EXPECT_EQ(scan->DictionaryColumns, (std::vector<TDictionaryColumn>{{.Name = "s"}}));
                ++fragmentScans;
            }
            decoders += node.DebugKind == "dict-decode";
        }
        EXPECT_EQ(fragmentScans, decoders);
        scans += fragmentScans;
    }
    EXPECT_EQ(scans, 4u);
}

// The partitions of one shuffle lane in another fragment cross in one stream:
// the lane routes them to one sink, and a relay there routes them to their
// consumers by the same hash and partition count.
TEST(DistributedScheduler, SplitsEachShuffleLaneIntoOneStreamPerFragment) {
    using namespace NQdb::NScheduler;
    TSettings settings;
    settings.Scheduler.WorkerCount = 8;
    settings.ScanSplit.MaxScanTasks = 4;
    TSplitQuery query(JoinSql, settings);
    auto& lowered = query.Lowered;
    auto plan = query.Partition(3);
    // The partition count of each shuffle lane, by slot.
    std::map<size_t, size_t> partitions;
    for (size_t slot = 0; slot < lowered.NodeSpecs.size(); ++slot) {
        const auto& record = lowered.NodeSpecs[slot];
        if (const auto* shuffle = record ? std::get_if<THashShuffleNode>(&record->Body) : nullptr) {
            partitions.emplace(slot, shuffle->Out.size());
        }
    }
    const auto split = ApplySplit(lowered, std::move(plan));

    std::set<std::pair<const TTaskNode*, int>> streams;
    size_t relays = 0;
    for (const auto& cut : split.Cuts()) {
        const auto* lane = cut.Sink->Inbound.front()->Src;
        if (cut.Kind != ETaskEdgeKind::Rowset || !partitions.contains(lane->ExecutionSlot)) {
            continue;
        }
        EXPECT_TRUE(streams.emplace(lane, cut.SourceColor).second) << "lane n" << lane->ExecutionSlot;
        if (!cut.Relay) {
            continue;
        }
        ++relays;
        const auto& sender = std::get<THashShuffleNode>(lowered.NodeSpecs[lane->ExecutionSlot]->Body);
        const auto& relay = std::get<THashShuffleNode>(lowered.NodeSpecs[cut.Relay->ExecutionSlot]->Body);
        const auto toSink = std::get<TRemoteSinkNode>(lowered.NodeSpecs[cut.Sink->ExecutionSlot]->Body).In;
        ASSERT_EQ(sender.Routes.size(), partitions.at(lane->ExecutionSlot));
        ASSERT_EQ(relay.Routes.size(), sender.Routes.size());
        EXPECT_EQ(relay.Out.size(), cut.Relay->Outbound.size());
        EXPECT_FALSE(relay.UseInputHash);
        for (size_t partition = 0; partition < relay.Routes.size(); ++partition) {
            EXPECT_EQ(relay.Routes[partition] != THashShuffleNode::NoRoute,
                sender.Out.at(sender.Routes[partition]) == toSink) << partition;
        }
    }
    EXPECT_GT(relays, 0u);
}

namespace {

// Plays the client of a query actor and keeps the whole answer once its last part comes.
class TAnswerProbe : public IActor {
public:
    explicit TAnswerProbe(std::optional<TExecuteQueryResponse>& answer)
        : Answer_(answer)
    {}

    void Receive(TMessageId messageId, TBlob blob, TActorContext::TPtr ctx) override {
        ASSERT_EQ(messageId, TExecuteQueryResponse::MessageId);
        auto answer = Parts_.Take(blob, ctx);
        if (!answer) {
            return;
        }
        if (auto lock = ProbeWrite()) {
            Answer_ = std::move(answer);
        }
    }

private:
    std::optional<TExecuteQueryResponse>& Answer_;
    TAnswerParts Parts_;
};

const TPlanPassOptions WithoutRuntimeFilters{.EnableCbo = false, .EnableRuntimeFilters = false};
// A filter at every join, whatever the estimates.
const TPlanPassOptions WithRuntimeFilters{.EnableCbo = false, .ForceRuntimeFilters = true};

// Table t is decimals.parquet; each reference gets its own source, as column
// pruning narrows a source.
struct TDecimalsCompiler {
    explicit TDecimalsCompiler(TPlanPassOptions options = WithoutRuntimeFilters)
        : Options(options)
    {}

    TPlanPassOptions Options;
    TExternalModuleCatalog Catalog;
    std::vector<std::unique_ptr<TParquetFile>> Sources;
    NCompiler::TQueryCompiler Compiler{TestModuleBase(), Catalog, [this](NQumir::NAst::TTypeFactory& types, std::string_view) -> std::expected<TOperatorPtr, NQumir::TError> {
        auto& source = Sources.emplace_back(std::make_unique<TParquetFile>(DecimalsPath));
        return NQumir::MakeIntrusive<TSourceOperator>(types, Borrow(*source), "t");
    }, Options};

    // A compiler that owns its sources, as the daemon makes one per query.
    std::unique_ptr<NCompiler::TQueryCompiler> MakeQueryCompiler()
    {
        auto sources = std::make_shared<std::vector<std::unique_ptr<TParquetFile>>>();
        return std::make_unique<NCompiler::TQueryCompiler>(TestModuleBase(), Catalog, [sources](NQumir::NAst::TTypeFactory& types, std::string_view) -> std::expected<TOperatorPtr, NQumir::TError> {
            auto& source = sources->emplace_back(std::make_unique<TParquetFile>(DecimalsPath));
            return NQumir::MakeIntrusive<TSourceOperator>(types, Borrow(*source), "t");
        }, Options);
    }
};

// The prepared `sql`, as the query actor prepares it: its plan is built in the
// compiler's own type factory, which lowering must use too.
NCompiler::TPreparedQuery PlanQuery(NCompiler::TQueryCompiler& compiler, const std::string& sql)
{
    std::istringstream input(sql);
    auto parsed = compiler.Parse(input);
    if (!parsed) {
        throw std::runtime_error(parsed.error().ToString());
    }
    auto prepared = compiler.Prepare(parsed->Statements.at(0));
    if (!prepared || !*prepared) {
        throw std::runtime_error("cannot prepare " + sql);
    }
    return std::move(**prepared);
}

// The CSV rows of `sql` planned by `compiler` and run in this process, as the CLI runs it; `dropped`
// gets the late and the duplicate rows its stream scans dropped and the late window rows of its
// windowed aggregates, which the CLI prints.
std::string RunLocally(NCompiler::TQueryCompiler& compiler, const std::string& sql,
    const NQdb::NScheduler::TSettings& settings, TDroppedRows* dropped = nullptr)
{
    using namespace NQdb::NScheduler;
    const auto prepared = PlanQuery(compiler, sql);
    auto lowered = LowerPlanToGraph(prepared.Plan, prepared.Types, settings, nullptr, prepared.Annotation);
    FinalizeKernels(lowered.Kernels, prepared.Types, lowered.Annotation, settings.Kernel.Backend);
    std::vector<TColumnSchema> columns;
    for (const auto& [name, type] : static_cast<const NQumir::NAst::TStructType&>(*lowered.OutputType).Fields) {
        columns.push_back({.Name = name, .Type = type});
    }
    const TSchema schema{columns};
    std::ostringstream out;
    TCsvSink sink(schema, out);
    if (auto run = RunPlanIntoSink(lowered, sink, settings, TestWorkerPool(), nullptr); !run) {
        throw std::runtime_error(run.error().what());
    }
    if (dropped) {
        *dropped = DroppedRows(lowered);
    }
    return out.str();
}

// The CSV rows of `sql` over the decimals file run in this process.
std::string RunLocally(const std::string& sql, const NQdb::NScheduler::TSettings& settings)
{
    TDecimalsCompiler compiler;
    return RunLocally(compiler.Compiler, sql, settings);
}

// The cuts through a relay when the query actor plans `sql` for `width`
// workers and splits it over the two nodes of a TQueryCluster.
size_t RelayCuts(TDecimalsCompiler& compiler, const std::string& sql,
    NQdb::NScheduler::TSettings settings, size_t width)
{
    using namespace NQdb::NScheduler;
    settings.Scheduler.WorkerCount = width;
    const auto prepared = PlanQuery(compiler.Compiler, sql);
    auto lowered = LowerPlanToGraph(prepared.Plan, prepared.Types, settings, nullptr, prepared.Annotation);
    AttachRemoteSink(lowered);
    TPartitioner partitioner(Unwrap(lowered.Graph->Seal()), 2);
    partitioner.Do();
    const auto split = ApplySplit(lowered, partitioner.TakePlan());
    return std::ranges::count_if(split.Cuts(), [](const TCut& cut) {
        return cut.Relay != nullptr;
    });
}

} // namespace

// A wide top-3 that fetches its columns by locator after the sort.
constexpr const char* LateLookupSql = "SELECT id, d9, d15, d18, d38, s FROM t ORDER BY d9, id LIMIT 3";

// Each late lookup writes its own connection, so a cut between a lookup and the
// merge carries the layouts of the columns that lookup reads.
TEST(DistributedScheduler, SplitsALateLookupWithTheLayoutsOfItsColumns) {
    using namespace NQdb::NScheduler;
    TSettings settings;
    settings.Scheduler.WorkerCount = 2;
    settings.ScanSplit.MaxScanTasks = 4;
    TSplitQuery query(LateLookupSql, settings);
    auto& lowered = query.Lowered;
    const auto split = ApplySplit(lowered, query.Partition(2));
    size_t lookupCuts = 0;
    for (const auto& cut : split.Cuts()) {
        const auto& edge = *cut.Sink->Inbound.front();
        if (edge.Src->DebugKind != "late-lookup") {
            continue;
        }
        ++lookupCuts;
        const auto& lookup = std::get<TLateLookupNode>(lowered.NodeSpecs[edge.Src->ExecutionSlot]->Body);
        EXPECT_EQ(edge.Connection->RowLayouts().size(), lookup.Columns.size());
        EXPECT_FALSE(lookup.Columns.empty());
    }
    EXPECT_GT(lookupCuts, 0u);
}

// An inner join; with forced runtime filters its build lanes publish a filter
// that the probe side's scans wait for.
constexpr const char* RuntimeFilterJoinSql =
    "SELECT a.id, b.s, b.d38 FROM t a JOIN t b ON a.id = b.id WHERE a.id % 5 = 0 ORDER BY a.id";

// Each fragment that probes a filter gets partials for every build lane: its
// own lanes' and, through one runtime filter source per other fragment with
// lanes, the merge of that fragment's lanes.
TEST(DistributedScheduler, SplitsRuntimeFiltersSoEveryProbeMergesEveryBuildLane) {
    using namespace NQdb::NScheduler;
    TSettings settings;
    settings.Scheduler.WorkerCount = 4;
    settings.ScanSplit.MaxScanTasks = 4;
    TSplitQuery query(RuntimeFilterJoinSql, settings, WithRuntimeFilters);
    auto& lowered = query.Lowered;
    ASSERT_FALSE(lowered.RuntimeFilterBindings.empty());
    const auto split = ApplySplit(lowered, query.Partition(3));
    const auto fragments = ExtractFragmentSpecs(lowered);
    ASSERT_EQ(fragments.size(), 3u);

    using TPlace = std::pair<size_t, uint32_t>;
    std::map<uint64_t, TPlace> externals;
    for (size_t fragment = 0; fragment < fragments.size(); ++fragment) {
        for (const auto& external : fragments[fragment].Externals) {
            externals.emplace(external.Id, TPlace{fragment, external.Node});
        }
    }
    // The build lanes behind each runtime filter source, from its peer sink.
    std::map<TPlace, size_t> remoteLanes;
    const auto cuts = split.Cuts();
    for (size_t i = 0; i < cuts.size(); ++i) {
        if (cuts[i].Kind != ETaskEdgeKind::Dependency) {
            continue;
        }
        const auto sinkAt = externals.at(2 * i);
        const auto sourceAt = externals.at(2 * i + 1);
        EXPECT_EQ(sinkAt.first, static_cast<size_t>(cuts[i].SinkColor));
        EXPECT_EQ(sourceAt.first, static_cast<size_t>(cuts[i].SourceColor));
        const auto& sinkSpec = fragments[sinkAt.first];
        EXPECT_EQ(std::get<TRuntimeFilterSinkNode>(sinkSpec.Nodes[sinkAt.second].Body).Filter,
            std::get<TRuntimeFilterSourceNode>(fragments[sourceAt.first].Nodes[sourceAt.second].Body).Filter);
        remoteLanes[sourceAt] = std::ranges::count_if(sinkSpec.Edges, [&](const TEdgeSpec& edge) {
            return edge.Kind == ETaskEdgeKind::Dependency && edge.Dst == sinkAt.second;
        });
    }
    ASSERT_FALSE(remoteLanes.empty()) << "no fragment probes a filter of another one's build lanes";

    for (uint32_t filter = 0; filter < lowered.RuntimeFilterBindings.size(); ++filter) {
        SCOPED_TRACE(filter);
        const size_t producers = lowered.RuntimeFilterBindings[filter].ProducerCount;
        size_t lanes = 0;
        for (size_t fragment = 0; fragment < fragments.size(); ++fragment) {
            size_t local = 0;
            size_t probes = 0;
            size_t remote = 0;
            const auto& nodes = fragments[fragment].Nodes;
            for (uint32_t node = 0; node < nodes.size(); ++node) {
                const auto& body = nodes[node].Body;
                if (const auto* build = std::get_if<TRuntimeFilterBuildNode>(&body)) {
                    local += build->Filter == filter;
                } else if (const auto* probe = std::get_if<TRuntimeFilterNode>(&body)) {
                    probes += probe->Filter == filter;
                } else if (const auto* scan = std::get_if<TParquetScanNode>(&body)) {
                    probes += std::ranges::count(scan->Probes, filter, &TScanProbeSpec::Filter);
                } else if (const auto* from = std::get_if<TRuntimeFilterSourceNode>(&body)) {
                    remote += from->Filter == filter ? remoteLanes.at({fragment, node}) : 0;
                }
            }
            lanes += local;
            EXPECT_EQ(local + remote, probes ? producers : local) << "fragment " << fragment;
        }
        EXPECT_EQ(lanes, producers);
    }

    // The fragments build, with the placeholders of each cut on their ends.
    auto image = CompileKernelImage(lowered.Kernels, *lowered.Annotation.Modules);
    std::vector<std::shared_ptr<TKernelSlot>> slots;
    for (size_t i = 0; i < image.Entrypoints.size(); ++i) {
        slots.push_back(std::make_shared<TKernelSlot>());
    }
    LoadKernelImage(image, slots);
    for (const auto& fragment : fragments) {
        const auto graph = MaterializeGraph(DeserializeGraphSpec(SerializeGraphSpec(fragment)), &query.Sink, slots);
        const auto sealed = Unwrap(graph->Seal());
        for (const auto& external : fragment.Externals) {
            const auto* task = sealed.ExternalNode(external.Id)->Task;
            const auto& body = fragment.Nodes[external.Node].Body;
            if (std::holds_alternative<TRuntimeFilterSinkNode>(body)) {
                EXPECT_TRUE(dynamic_cast<const TRuntimeFilterSinkTask*>(task));
            } else if (std::holds_alternative<TRuntimeFilterSourceNode>(body)) {
                EXPECT_TRUE(dynamic_cast<const TRuntimeFilterSourceTask*>(task));
            }
        }
    }
}

// A runtime filter over a dictionary scan decodes the string column that its consumer
// reads as strings; the connection it writes must still carry the row layouts for a remote sink.
TEST(DistributedScheduler, SinksOfDecodedRuntimeFilterRowsHaveLayouts) {
    using namespace NQdb::NScheduler;
    const std::string path = ::testing::TempDir() + "qdb_dictionary_filter_split.parquet";
    {
        arrow::StringBuilder modes;
        arrow::Int64Builder ids;
        for (int64_t row = 0; row < 4000; ++row) {
            ASSERT_TRUE(modes.Append(row % 3 == 0 ? "MAIL" : "AIR").ok());
            ASSERT_TRUE(ids.Append(row).ok());
        }
        auto schema = arrow::schema({arrow::field("s", arrow::utf8(), false), arrow::field("id", arrow::int64(), false)});
        auto table = arrow::Table::Make(schema, {modes.Finish().ValueOrDie(), ids.Finish().ValueOrDie()});
        auto output = arrow::io::FileOutputStream::Open(path).ValueOrDie();
        ASSERT_TRUE(parquet::arrow::WriteTable(*table, arrow::default_memory_pool(), output, 500).ok());
    }
    TParquetFile source(path);
    TSettings settings;
    settings.ScanSplit.MaxScanTasks = 4;
    settings.Scan.DictionaryStrings = true;
    auto lowered = LowerSql(
        "SELECT a.id, a.s, b.s FROM t a JOIN t b ON a.id = b.id WHERE a.id % 5 = 0 ORDER BY a.id",
        source, settings, WithRuntimeFilters);
    ASSERT_FALSE(lowered.RuntimeFilterBindings.empty());
    TNoSink sink;
    AttachSink(lowered, sink);
    Unwrap(lowered.Graph->Seal());
    // A remote sink replaces the consumer of any such connection, so each needs its layouts.
    size_t decoded = 0;
    for (const auto& node : lowered.Graph->Nodes()) {
        if (node->DebugKind != "dict-decode") {
            continue;
        }
        for (const auto* edge : node->Outbound) {
            EXPECT_FALSE(edge->Connection->RowLayouts().empty());
            ++decoded;
        }
    }
    EXPECT_GT(decoded, 0u);
}

// A CTE read twice; its definition has a lane per scan task, each with
// several batches.
constexpr const char* CteSql =
    "WITH r AS (SELECT id, d9 FROM t WHERE id % 3 <> 0) "
    "SELECT COUNT(*) AS n, SUM(id) AS s FROM (SELECT id FROM r UNION ALL SELECT id FROM r WHERE id > 100) u";

// The publish task hears of every producer lane once, from the lane itself or
// from a CTE source that writes every segment of another fragment's producer
// lanes. Each other fragment with consumers reads a copy of only the segments
// of its consumer lanes, which its CTE source seals.
TEST(DistributedScheduler, SplitsACteIntoSegmentAndSpoolCuts) {
    using namespace NQdb::NScheduler;
    TSettings settings;
    settings.Scheduler.WorkerCount = 4;
    settings.ScanSplit.MaxScanTasks = 4;
    TSplitQuery query(CteSql, settings);
    auto& lowered = query.Lowered;
    ASSERT_EQ(lowered.CteSpools.size(), 1u);
    const auto segments = lowered.CteSpools[0].Segments;
    ASSERT_GT(segments, 1u);
    const auto split = ApplySplit(lowered, query.Partition(3));
    const auto fragments = ExtractFragmentSpecs(lowered);
    ASSERT_EQ(fragments.size(), 3u);

    using TPlace = std::pair<size_t, uint32_t>;
    std::map<uint64_t, TPlace> externals;
    std::optional<size_t> publishAt;
    for (size_t fragment = 0; fragment < fragments.size(); ++fragment) {
        for (const auto& external : fragments[fragment].Externals) {
            externals.emplace(external.Id, TPlace{fragment, external.Node});
        }
        for (const auto& node : fragments[fragment].Nodes) {
            if (std::holds_alternative<TCtePublishNode>(node.Body)) {
                publishAt = fragment;
            }
        }
    }
    ASSERT_TRUE(publishAt);
    auto body = [&](TPlace place) -> const TNodeBody& {
        return fragments[place.first].Nodes[place.second].Body;
    };

    std::vector<uint32_t> all(segments);
    std::iota(all.begin(), all.end(), 0u);
    std::vector<uint32_t> published;
    std::map<size_t, uint32_t> copies;
    std::map<size_t, std::vector<uint32_t>> copied;
    size_t segmentCuts = 0;
    const auto cuts = split.Cuts();
    for (size_t i = 0; i < cuts.size(); ++i) {
        const auto sinkAt = externals.at(2 * i);
        const auto sourceAt = externals.at(2 * i + 1);
        const auto* to = std::get_if<TCteSinkNode>(&body(sinkAt));
        if (!to) {
            continue;
        }
        const auto& from = std::get<TCteSourceNode>(body(sourceAt));
        if (from.Seal) {
            EXPECT_EQ(sinkAt.first, *publishAt);
            EXPECT_TRUE(copies.emplace(sourceAt.first, from.Spool).second);
            copied.emplace(sourceAt.first, to->Segments);
        } else {
            ++segmentCuts;
            EXPECT_EQ(sourceAt.first, *publishAt);
            EXPECT_EQ(to->Segments, all);
            for (const auto& out : from.Out) {
                published.push_back(out.Lane);
            }
        }
    }
    EXPECT_GT(segmentCuts, 0u);
    EXPECT_FALSE(copies.empty());

    size_t consumers = 0;
    std::map<size_t, std::set<uint32_t>> consumerLanes;
    for (size_t fragment = 0; fragment < fragments.size(); ++fragment) {
        const auto& spec = fragments[fragment];
        for (const auto& node : spec.Nodes) {
            if (const auto* producer = std::get_if<TCteProducerNode>(&node.Body)) {
                if (fragment == *publishAt) {
                    published.push_back(producer->Out.Lane);
                }
            } else if (const auto* consumer = std::get_if<TCteConsumerNode>(&node.Body)) {
                ++consumers;
                const auto spool = spec.CteConsumerStates.at(consumer->State).Spool;
                EXPECT_EQ(spool, fragment == *publishAt ? 0u : copies.at(fragment)) << "fragment " << fragment;
                if (fragment != *publishAt) {
                    consumerLanes[fragment].insert(consumer->Lane);
                }
            }
        }
    }
    std::ranges::sort(published);
    EXPECT_EQ(published, all);
    EXPECT_EQ(consumers, 2 * segments);
    for (const auto& [fragment, lanes] : consumerLanes) {
        EXPECT_EQ(copied.at(fragment), std::vector<uint32_t>(lanes.begin(), lanes.end())) << "fragment " << fragment;
    }
    // Some copy holds fewer segments than the spool.
    EXPECT_TRUE(std::ranges::any_of(copied, [&](const auto& copy) {
        return copy.second.size() < segments;
    }));

    // The fragments build, with the placeholders of each cut on their ends.
    auto image = CompileKernelImage(lowered.Kernels, *lowered.Annotation.Modules);
    std::vector<std::shared_ptr<TKernelSlot>> slots;
    for (size_t i = 0; i < image.Entrypoints.size(); ++i) {
        slots.push_back(std::make_shared<TKernelSlot>());
    }
    LoadKernelImage(image, slots);
    for (const auto& fragment : fragments) {
        const auto graph = MaterializeGraph(DeserializeGraphSpec(SerializeGraphSpec(fragment)), &query.Sink, slots);
        const auto sealed = Unwrap(graph->Seal());
        for (const auto& external : fragment.Externals) {
            const auto* task = sealed.ExternalNode(external.Id)->Task;
            const auto& node = fragment.Nodes[external.Node].Body;
            if (std::holds_alternative<TCteSinkNode>(node)) {
                EXPECT_TRUE(dynamic_cast<const TCteSinkTask*>(task));
            } else if (std::holds_alternative<TCteSourceNode>(node)) {
                EXPECT_TRUE(dynamic_cast<const TCteSourceTask*>(task));
            }
        }
    }
}

namespace {

// Query actors over the two nodes of a test cluster, one compute actor on each.
struct TQueryCluster {
    NQdb::NScheduler::TSettings Settings;
    TTestCluster Cluster;
    size_t LeaderActors = 0;
    // As in qdbd, each node destroys the graphs of finished queries on its cleaner's thread.
    size_t RetiredGraphs = 2;
    std::vector<std::shared_ptr<NQdb::NScheduler::TGraphCleaner>> Cleaners;
    // Of the leader and the follower.
    std::vector<std::shared_ptr<TRuntimeResources>> Resources;
    // Opens the tables that the compute actors scan; null opens each path as a Parquet file.
    TTableResolver TableResolver;
    // Off: only the leader runs compute actors, so each fragment is remote to the query actors.
    bool FollowerComputes = true;

    TQueryCluster() {
        using namespace NQdb::NScheduler;
        Settings.Scheduler.WorkerCount = 2;
        Settings.ScanSplit.MaxScanTasks = 4;
    }

    void Start() {
        const auto leaderId = Cluster.LeaderScheduler.NodeId();
        for (auto* system : {&Cluster.Leader, &Cluster.Follower}) {
            Cleaners.push_back(std::make_shared<NQdb::NScheduler::TGraphCleaner>(RetiredGraphs));
            auto resources = std::make_shared<TRuntimeResources>();
            resources->Scheduler = Settings.Scheduler;
            resources->Transport = Settings.Transport;
            resources->GraphCleaner = Cleaners.back();
            resources->TableResolver = TableResolver;
            Cluster.Attach(*resources, *system);
            Resources.push_back(resources);
            if (system == &Cluster.Follower && !FollowerComputes) {
                continue;
            }
            system->RegisterWellKnown(
                static_cast<TLocalActorId>(EWellKnownActors::LocalScheduler),
                std::unique_ptr<IActor>(CreateLocalScheduler(leaderId, 1, std::move(resources))));
        }
        const size_t nodes = FollowerComputes ? 2 : 1;
        const auto deadline = NNet::TClock::now() + std::chrono::seconds(2);
        do {
            ASSERT_NO_FATAL_FAILURE(Cluster.Spawn(2));
        } while (Cluster.Responses.back().ActorIds.size() < nodes && NNet::TClock::now() < deadline);
        ASSERT_EQ(Cluster.Responses.back().ActorIds.size(), nodes);
        LeaderActors = Cluster.Leader.ActorsSize();
    }

    // The answer to `sql` planned for `width` workers; `log` gets the query actor's lines.
    std::optional<TExecuteQueryResponse> Run(TDecimalsCompiler& compiler, const std::string& sql,
        std::optional<size_t> width, std::vector<std::string>& log)
    {
        return RunAtOnce(compiler, {sql}, width, log).front();
    }

    // The answers to `sqls`, which run at the same time.
    std::vector<std::optional<TExecuteQueryResponse>> RunAtOnce(TDecimalsCompiler& compiler,
        const std::vector<std::string>& sqls, std::optional<size_t> width, std::vector<std::string>& log)
    {
        return RunAtOnce([&] { return compiler.MakeQueryCompiler(); }, sqls, width, log);
    }

    // The answers to `sqls` planned by the compilers of `compilers`.
    std::vector<std::optional<TExecuteQueryResponse>> RunAtOnce(const TCompilerFactory& compilers,
        const std::vector<std::string>& sqls, std::optional<size_t> width, std::vector<std::string>& log)
    {
        std::vector<std::optional<TExecuteQueryResponse>> answers(sqls.size());
        std::vector<TActorId> clients;
        for (size_t i = 0; i < sqls.size(); ++i) {
            clients.push_back(Cluster.Follower.Register(std::make_unique<TAnswerProbe>(answers[i])));
            const auto query = Cluster.Follower.Register(std::unique_ptr<IActor>(CreateQueryActor(
                compilers, Settings, Cluster.Compile, ProbeLog(log))));
            Cluster.Follower.Send<TExecuteQuery>(
                clients.back(), query, TExecuteQuery{.Query = sqls[i], .PlanWidth = width});
        }
        const auto answered = [&] {
            return std::ranges::all_of(answers, [](const auto& answer) {
                return answer.has_value();
            });
        };
        // The deadline only guards against a hang.
        const auto deadline = NNet::TClock::now() + std::chrono::seconds(60);
        while (!answered() && NNet::TClock::now() < deadline) {
            Cluster.Pump();
        }
        // The query stops its compute actors; over sockets the stops take a few steps.
        const auto stopDeadline = NNet::TClock::now() + std::chrono::seconds(10);
        do {
            Cluster.Pump();
        } while (Cluster.Leader.ActorsSize() != LeaderActors && NNet::TClock::now() < stopDeadline);
        EXPECT_EQ(Cluster.Leader.ActorsSize(), LeaderActors);
        for (const auto client : clients) {
            Cluster.Follower.Send<TPoison>(client, client, TPoison{});
        }
        return answers;
    }

    // Runs `sql` on the cluster; it must start two fragments and return the rows of a local run.
    void ExpectRowsOfLocalRun(TDecimalsCompiler& compiler, const std::string& sql,
        std::optional<size_t> width, const NQdb::NScheduler::TSettings& local)
    {
        std::vector<std::string> log;
        const auto answer = Run(compiler, sql, width, log);
        ASSERT_TRUE(answer);
        ASSERT_TRUE(answer->Response) << answer->Response.error().ToString();
        EXPECT_TRUE(std::ranges::contains(log, std::string("Query: started 2 fragments")));
        EXPECT_EQ(*answer->Response, RunLocally(sql, local));
    }

    // The threads of the leader's and the follower's worker pools.
    std::vector<size_t> WorkerThreads() const {
        std::vector<size_t> threads;
        for (const auto& resources : Resources) {
            threads.push_back(resources->Workers.Threads());
        }
        return threads;
    }
};

} // namespace

// The query actor lowers each query, splits it over one compute actor per node
// and gets the rows of the local run, in CSV.
TEST(DistributedScheduler, QueryActorRunsAQueryOnEveryNode) {
    TQueryCluster cluster;
    ASSERT_NO_FATAL_FAILURE(cluster.Start());
    TDecimalsCompiler compiler;
    size_t index = 0;
    for (const std::string sql : {
             "SELECT id % 7 AS k, COUNT(*) AS n, SUM(d15) AS total, MIN(s) AS lo FROM t "
             "WHERE id % 3 <> 0 GROUP BY id % 7 ORDER BY k",
             "SELECT a.id, b.s, b.d38 FROM t a JOIN t b ON a.id = b.id WHERE a.id % 5 = 0 ORDER BY a.id",
             "SELECT id, d9 FROM t WHERE id % 3 <> 0 ORDER BY id DESC LIMIT 10",
             // Late materialization: the split cuts lookups from their merge.
             LateLookupSql,
             // A SELECT without FROM: its one-row source opens no table.
             "SELECT id, k FROM t CROSS JOIN (SELECT 7 AS k) c WHERE id % 3 <> 0 ORDER BY id",
         }) {
        SCOPED_TRACE(sql);
        // Every other query plans for a width of 4 instead of the query actor's 2 workers.
        const auto width = index++ % 2 == 1 ? std::optional<size_t>(4) : std::nullopt;
        std::vector<std::string> log;
        const auto answer = cluster.Run(compiler, sql, width, log);
        ASSERT_TRUE(answer);
        ASSERT_TRUE(answer->Response) << answer->Response.error().ToString();
        const auto lowered = "Query: lowered for " + std::to_string(width.value_or(2)) + " workers";
        EXPECT_TRUE(std::ranges::contains(log, lowered));
        EXPECT_TRUE(std::ranges::contains(log, std::string("Query: started 2 fragments")));
        const auto expected = RunLocally(sql, cluster.Settings);
        EXPECT_GT(std::ranges::count(expected, '\n'), 2);
        EXPECT_EQ(*answer->Response, expected);
        ASSERT_TRUE(answer->Timing);
        // The CSV has a header line.
        EXPECT_EQ(static_cast<int64_t>(answer->Timing->Rows), std::ranges::count(expected, '\n') - 1);
        EXPECT_GT(answer->Timing->Execute, 0);
    }
}

namespace {

// A retired graph whose teardown waits until it is released.
struct THeldTeardown {
    std::shared_future<void> Released;

    ~THeldTeardown()
    {
        Released.wait();
    }
};

// Keeps each cleaner busy with a held teardown while in scope.
class THeldCleaners {
public:
    explicit THeldCleaners(const std::vector<std::shared_ptr<NQdb::NScheduler::TGraphCleaner>>& cleaners)
    {
        for (const auto& cleaner : cleaners) {
            cleaner->Retire(std::make_shared<THeldTeardown>(Released_));
        }
    }

    ~THeldCleaners()
    {
        Release_.set_value();
    }

private:
    std::promise<void> Release_;
    std::shared_future<void> Released_ = Release_.get_future().share();
};

} // namespace

// While each node's teardown is held, a query gets its answer and the next one
// runs: their graphs wait in the cleaners, which then hold a further one back.
TEST(DistributedScheduler, QueryActorRepliesBeforeItsGraphsAreDestroyed) {
    TQueryCluster cluster;
    // The held teardown and the graphs of both queries.
    cluster.RetiredGraphs = 3;
    ASSERT_NO_FATAL_FAILURE(cluster.Start());
    TDecimalsCompiler compiler;
    const std::string sql = "SELECT a.id, b.s, b.d38 FROM t a JOIN t b ON a.id = b.id WHERE a.id % 5 = 0 ORDER BY a.id";
    const auto expected = RunLocally(sql, cluster.Settings);
    std::atomic<bool> fourthRetired = false;
    std::thread fourth;
    {
        THeldCleaners held(cluster.Cleaners);
        for (int query = 0; query < 2; ++query) {
            SCOPED_TRACE(query);
            std::vector<std::string> log;
            const auto answer = cluster.Run(compiler, sql, std::nullopt, log);
            ASSERT_TRUE(answer);
            ASSERT_TRUE(answer->Response) << answer->Response.error().ToString();
            EXPECT_TRUE(std::ranges::contains(log, std::string("Query: started 2 fragments")));
            EXPECT_EQ(*answer->Response, expected);
        }
        fourth = std::thread([&] {
            cluster.Cleaners.front()->Retire(std::make_shared<int>());
            fourthRetired = true;
        });
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
        EXPECT_FALSE(fourthRetired.load());
    }
    fourth.join();
    EXPECT_TRUE(fourthRetired.load());
}

// A graph still running when its actor stops: the peer never confirms, so its sink waits
// with rows queued. The cleaner takes it as it is and frees those rows only when it gets to it.
TEST(DistributedScheduler, CleanerTakesAGraphStoppedWhileItRuns) {
    using namespace NQdb::NScheduler;
    std::atomic<int> destroyed = 0;
    // As in RemoteSinkReleasesItsOutboxOnTeardown: each row set alone fills the sink's window.
    constexpr int produced = 8;
    auto cleaner = std::make_shared<TGraphCleaner>(2);
    {
        THeldCleaners held({cleaner});
        auto resources = std::make_shared<TRuntimeResources>();
        resources->Scheduler.WorkerCount = 2;
        resources->GraphCleaner = cleaner;
        TTestCluster cluster;
        std::map<std::string, int> statuses;
        std::vector<std::string> errors;
        const auto query = cluster.Follower.Register(std::make_unique<TReportProbe>(statuses, errors));
        const auto peer = cluster.Follower.Register(std::make_unique<TBlackHole>());
        const auto actor = cluster.SpawnComputeActor(resources, cluster.Follower);
        cluster.Follower.Send<TTaskGraphMessage>(query, actor, GraphMessage(RelaySpec(), RelayEndpoints(peer, peer)));
        for (uint64_t seq = 1; seq <= produced; ++seq) {
            cluster.Follower.Send<TDataChunk>(query, actor, TDataChunk(2, seq, {CountedRows(1 << 20, &destroyed)}));
        }
        cluster.PumpFor(std::chrono::milliseconds(200));
        EXPECT_EQ(errors, std::vector<std::string>{});
        const int released = destroyed.load();
        EXPECT_LT(released, produced);
        const auto actors = cluster.Follower.ActorsSize();
        cluster.Follower.Send<TPoison>(query, actor, TPoison{});
        cluster.PumpUntil([&] {
            return cluster.Follower.ActorsSize() == actors - 1;
        });
        EXPECT_EQ(cluster.Follower.ActorsSize(), actors - 1);
        EXPECT_EQ(destroyed.load(), released);
    }
    const auto deadline = NNet::TClock::now() + std::chrono::seconds(10);
    while (destroyed.load() < produced && NNet::TClock::now() < deadline) {
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    EXPECT_EQ(destroyed.load(), produced);
}

// Back-to-back queries run on the threads of the one before; queries at the same time
// each take threads of their own, which then stay for the next queries.
TEST(DistributedScheduler, QueryActorsShareTheWorkerThreadsOfEachNode) {
    TQueryCluster cluster;
    ASSERT_NO_FATAL_FAILURE(cluster.Start());
    TDecimalsCompiler compiler;
    const std::string sql = "SELECT a.id, b.s, b.d38 FROM t a JOIN t b ON a.id = b.id WHERE a.id % 5 = 0 ORDER BY a.id";
    const auto expected = RunLocally(sql, cluster.Settings);
    const auto workers = cluster.Settings.Scheduler.WorkerCount;
    for (int query = 0; query < 4; ++query) {
        SCOPED_TRACE(query);
        std::vector<std::string> log;
        const auto answer = cluster.Run(compiler, sql, std::nullopt, log);
        ASSERT_TRUE(answer);
        ASSERT_TRUE(answer->Response) << answer->Response.error().ToString();
        EXPECT_EQ(*answer->Response, expected);
        EXPECT_EQ(cluster.WorkerThreads(), std::vector<size_t>(2, workers));
    }
    constexpr size_t atOnce = 3;
    std::vector<std::string> log;
    for (const auto& answer : cluster.RunAtOnce(compiler, std::vector<std::string>(atOnce, sql), std::nullopt, log)) {
        ASSERT_TRUE(answer);
        ASSERT_TRUE(answer->Response) << answer->Response.error().ToString();
        EXPECT_EQ(*answer->Response, expected);
    }
    const auto threads = cluster.WorkerThreads();
    for (const auto count : threads) {
        EXPECT_GE(count, workers);
        EXPECT_LE(count, atOnce * workers);
    }
    const auto answer = cluster.Run(compiler, sql, std::nullopt, log);
    ASSERT_TRUE(answer);
    EXPECT_EQ(cluster.WorkerThreads(), threads);
}

namespace {

// 256^5 joined rows: the query runs far longer than a test.
constexpr const char* EndlessCrossJoinSql = "SELECT sum(a.id + b.id + c.id + d.id + e.id) AS total FROM t a, t b, t c, t d, t e";

// Plays the client of a query actor: keeps every answer.
class TAnswersProbe : public IActor {
public:
    explicit TAnswersProbe(std::vector<TExecuteQueryResponse>& answers)
        : Answers_(answers)
    {}

    void Receive(TMessageId messageId, TBlob blob, TActorContext::TPtr) override {
        ASSERT_EQ(messageId, TExecuteQueryResponse::MessageId);
        if (auto lock = ProbeWrite()) {
            Answers_.push_back(DeserializeNear<TExecuteQueryResponse>(blob));
        }
    }

private:
    std::vector<TExecuteQueryResponse>& Answers_;
};

// What a request waits on for its client to hang up; resuming Waiter hangs up.
struct THangUp {
    std::coroutine_handle<> Waiter;

    bool await_ready() const noexcept
    {
        return false;
    }

    void await_suspend(std::coroutine_handle<> waiter) noexcept
    {
        if (auto lock = ProbeWrite()) {
            Waiter = waiter;
        }
    }

    void await_resume() const noexcept
    {
    }
};

} // namespace

// A client that hangs up while its query runs cancels it: the compute actors of both
// nodes stop, and their workers are back in the pools for the next query.
TEST(DistributedScheduler, QueryActorStopsEveryNodeWhenItsClientHangsUp) {
    // Declared before the cluster: it goes once the loops are joined, as loop 0 may still
    // be finishing the request after it sets `handled`.
    NNet::TFuture<void> serving;
    TQueryCluster cluster;
    ASSERT_NO_FATAL_FAILURE(cluster.Start());
    TDecimalsCompiler compiler;
    std::vector<std::string> log;
    auto& follower = cluster.Cluster.Follower;
    const auto gateway = follower.Register(std::unique_ptr<IActor>(CreateGatewayActor(
        [&] { return compiler.MakeQueryCompiler(); }, cluster.Settings, cluster.Cluster.Compile, ProbeLog(log))));
    const auto followerActors = follower.ActorsSize();
    const std::chrono::milliseconds writeTimeout(100);
    auto router = NHttp::CreateRouter(&follower.Runtime(), gateway, writeTimeout, ProbeLog(log));
    const std::string sql = EndlessCrossJoinSql;
    std::string_view body = sql;
    THangUp hangUp;
    NNet::TRequest request("POST /api/run HTTP/1.1\r\nContent-Length: " + std::to_string(sql.size()) + "\r\n\r\n",
        [&body](char* buffer, size_t size) -> NNet::TFuture<ssize_t> {
            const auto copied = std::min(size, body.size());
            std::memcpy(buffer, body.data(), copied);
            body.remove_prefix(copied);
            co_return static_cast<ssize_t>(copied);
        },
        {},
        [&hangUp]() -> NNet::TFuture<void> {
            co_await hangUp;
        });
    std::string output;
    NNet::TResponse response([&](const void* data, size_t size) -> NNet::TFuture<ssize_t> {
        output.append(static_cast<const char*>(data), size);
        co_return size;
    });
    // The request runs where the Asks of the router resume: loop 0 of a pool.
    bool handled = false;
    std::exception_ptr failure;
    follower.RunOnHome([&] {
        serving = HandleAndNote(*router, request, response, handled, failure);
    });
    const auto started = [&] {
        return std::ranges::contains(log, std::string("Query: started 2 fragments"));
    };
    // The deadlines only guard against a hang.
    auto deadline = NNet::TClock::now() + std::chrono::seconds(60);
    while (!started() && !handled && NNet::TClock::now() < deadline) {
        cluster.Cluster.Pump();
    }
    ASSERT_TRUE(started());
    ASSERT_FALSE(handled);
    ASSERT_TRUE(hangUp.Waiter);
    follower.RunOnHome([&] {
        std::exchange(hangUp.Waiter, {}).resume();
    });
    deadline = NNet::TClock::now() + std::chrono::seconds(60);
    while (!handled && NNet::TClock::now() < deadline) {
        cluster.Cluster.Pump();
    }
    ASSERT_TRUE(handled);
    ASSERT_FALSE(failure);
    EXPECT_EQ(response.StatusCode(), 400);
    EXPECT_NE(output.find("query cancelled"), std::string::npos);
    EXPECT_TRUE(std::ranges::contains(log, std::string("Query: cancelled")));
    // Over sockets the stops take a few steps.
    deadline = NNet::TClock::now() + std::chrono::seconds(10);
    do {
        cluster.Cluster.Pump();
    } while ((cluster.Cluster.Leader.ActorsSize() != cluster.LeaderActors || follower.ActorsSize() != followerActors)
        && NNet::TClock::now() < deadline);
    EXPECT_EQ(cluster.Cluster.Leader.ActorsSize(), cluster.LeaderActors);
    EXPECT_EQ(follower.ActorsSize(), followerActors);
    for (const auto& resources : cluster.Resources) {
        EXPECT_EQ(resources->UsedSlots.load(), 0u);
    }
    const std::string next = "SELECT id, d9 FROM t WHERE id % 3 <> 0 ORDER BY id DESC LIMIT 10";
    std::vector<std::string> nextLog;
    const auto answer = cluster.Run(compiler, next, std::nullopt, nextLog);
    ASSERT_TRUE(answer);
    ASSERT_TRUE(answer->Response) << answer->Response.error().ToString();
    EXPECT_EQ(*answer->Response, RunLocally(next, cluster.Settings));
    EXPECT_EQ(cluster.WorkerThreads(), std::vector<size_t>(2, cluster.Settings.Scheduler.WorkerCount));
}

// The leader runs the query actor and stops while the query runs, as a node that dies or is cut
// off: no TPoison comes, and the follower's compute actor stops its graph and frees its slot.
TEST(DistributedScheduler, QueryActorLostWithItsNodeLeavesNoGraphOnTheOtherNode) {
    TQueryCluster cluster;
    // The follower gives the query up after 10 unanswered statuses, within 500 ms.
    cluster.Settings.Scheduler.StatusPeriodMs = 50;
    ASSERT_NO_FATAL_FAILURE(cluster.Start());
    TDecimalsCompiler compiler;
    auto& leader = cluster.Cluster.Leader;
    auto& follower = cluster.Cluster.Follower;
    auto& followerResources = *cluster.Resources[1];
    const auto followerActors = follower.ActorsSize();
    std::optional<TExecuteQueryResponse> answer;
    const auto client = leader.Register(std::make_unique<TAnswerProbe>(answer));
    const auto query = leader.Register(std::unique_ptr<IActor>(CreateQueryActor(
        [&] { return compiler.MakeQueryCompiler(); }, cluster.Settings, cluster.Cluster.Compile,
        [](const std::string&) {})));
    leader.Send<TExecuteQuery>(client, query, TExecuteQuery{.Query = EndlessCrossJoinSql});
    // The follower's graph runs: its scheduler has taken workers.
    cluster.Cluster.PumpUntil([&] {
        return followerResources.Workers.Threads() > 0;
    });
    ASSERT_GT(followerResources.Workers.Threads(), 0u);
    // While the leader answers, the follower's graph runs on, past 10 periods.
    cluster.Cluster.PumpFor(std::chrono::seconds(1));
    ASSERT_EQ(followerResources.UsedSlots.load(), 1u);
    ASSERT_FALSE(answer);
    cluster.Cluster.StopNode(leader);
    cluster.Cluster.PumpUntil([&] {
        return follower.ActorsSize() == followerActors;
    });
    EXPECT_EQ(follower.ActorsSize(), followerActors);
    EXPECT_EQ(followerResources.UsedSlots.load(), 0u);
}

namespace {

// 65536 rows in sorted order: with small chunks the answer takes many of them.
constexpr const char* StreamedSql = "SELECT a.id AS x, b.id AS y FROM t a, t b ORDER BY x, y";

// The body and the trailer fields of a chunked response; Ended once its last chunk has come.
struct TChunkedBody {
    std::string Data;
    std::string Trailers;
    bool Ended = false;
};

TChunkedBody DecodeChunked(std::string_view response)
{
    TChunkedBody body;
    auto pos = response.find("\r\n\r\n");
    if (pos == std::string_view::npos) {
        return body;
    }
    pos += 4;
    while (pos < response.size()) {
        const auto lineEnd = response.find("\r\n", pos);
        size_t size = 0;
        if (lineEnd == std::string_view::npos
            || std::from_chars(response.data() + pos, response.data() + lineEnd, size, 16).ec != std::errc())
        {
            break;
        }
        pos = lineEnd + 2;
        if (size == 0) {
            body.Trailers = response.substr(pos);
            body.Ended = true;
            break;
        }
        body.Data += response.substr(pos, size);
        pos += size + 2;
    }
    return body;
}

// A request to /api/run through a router on the follower. Its client takes writes up to ReadUpTo
// bytes, as a client that reads that far; once Gone they fail, as after a hang-up. Declared
// before the cluster: the request goes once the loops are joined.
struct TStreamedRun {
    // `headers` are header lines, each with its CRLF.
    explicit TStreamedRun(std::string sql = StreamedSql, const std::string& headers = {})
        : Sql(std::move(sql))
        , Request("POST /api/run HTTP/1.1\r\n" + headers + "Content-Length: " + std::to_string(Body.size())
                + "\r\n\r\n",
            [this](char* buffer, size_t size) -> NNet::TFuture<ssize_t> {
                const auto copied = std::min(size, Body.size());
                std::memcpy(buffer, Body.data(), copied);
                Body.remove_prefix(copied);
                co_return static_cast<ssize_t>(copied);
            },
            {},
            [this]() -> NNet::TFuture<void> {
                co_await HangUp;
            })
        , Response([this](const void* data, size_t size) -> NNet::TFuture<ssize_t> {
            co_await TGate{*this};
            auto lock = ProbeWrite();
            if (!lock || Gone) {
                co_return -1;
            }
            // As a socket, a write takes only what the client has made room for.
            const auto taken = std::min(size, ReadUpTo - Output.size());
            Output.append(static_cast<const char*>(data), taken);
            co_return static_cast<ssize_t>(taken);
        })
    { }

    // What a write waits on while the client does not read.
    struct TGate {
        TStreamedRun& Run;
        std::coroutine_handle<> Mine;

        // Any destroys the frame of a write it outruns: its handle must not be resumed later.
        ~TGate()
        {
            if (auto lock = ProbeWrite(); lock && Run.Waiter == Mine) {
                Run.Waiter = {};
            }
        }

        bool await_ready() const noexcept
        {
            return false;
        }

        bool await_suspend(std::coroutine_handle<> waiter) noexcept
        {
            auto lock = ProbeWrite();
            if (!lock || Run.Output.size() < Run.ReadUpTo || Run.Gone) {
                return false;
            }
            Run.Waiter = Mine = waiter;
            return true;
        }

        void await_resume() const noexcept
        {
        }
    };

    void Start(TQueryCluster& cluster, TDecimalsCompiler& compiler)
    {
        auto& follower = cluster.Cluster.Follower;
        const auto gateway = follower.Register(std::unique_ptr<IActor>(CreateGatewayActor(
            [&] { return compiler.MakeQueryCompiler(); }, cluster.Settings, cluster.Cluster.Compile, ProbeLog(Log),
            &Times)));
        Start(cluster, gateway);
    }

    // The request goes to `gateway`, which may be a probe.
    void Start(TQueryCluster& cluster, TActorId gateway)
    {
        auto& follower = cluster.Cluster.Follower;
        FollowerActors = follower.ActorsSize();
        Router = NHttp::CreateRouter(&follower.Runtime(), gateway, WriteTimeout, ProbeLog(Log));
        // The request runs where the Asks of the router resume: loop 0 of a pool.
        follower.RunOnHome([this] {
            Serving = HandleAndNote(*Router, Request, Response, Handled, Failure);
        });
    }

    // The client reads up to `bytes`; a write that waits goes on, on loop 0.
    void Read(TQueryCluster& cluster, size_t bytes = std::numeric_limits<size_t>::max())
    {
        ReadUpTo = bytes;
        if (const auto waiter = std::exchange(Waiter, {})) {
            cluster.Cluster.Follower.RunOnHome([waiter] {
                waiter.resume();
            });
        }
    }

    // The chunks of the result sink that have reached the query actor.
    uint64_t ChunksReceived() const
    {
        std::ostringstream report;
        Times.Report(report);
        const std::string prefix = "[QumirDB]   query " + std::to_string(TDataChunk::MessageId) + " ";
        std::istringstream lines(report.str());
        for (std::string line; std::getline(lines, line);) {
            if (line.starts_with(prefix)) {
                uint64_t count = 0;
                std::from_chars(line.data() + prefix.size(), line.data() + line.size(), count);
                return count;
            }
        }
        return 0;
    }

    // Pumps until the query actor and the compute actors of both nodes are gone.
    void ExpectStopped(TQueryCluster& cluster)
    {
        auto& follower = cluster.Cluster.Follower;
        cluster.Cluster.PumpUntil([&] {
            return cluster.Cluster.Leader.ActorsSize() == cluster.LeaderActors
                && follower.ActorsSize() == FollowerActors;
        });
        EXPECT_EQ(cluster.Cluster.Leader.ActorsSize(), cluster.LeaderActors);
        EXPECT_EQ(follower.ActorsSize(), FollowerActors);
        for (const auto& resources : cluster.Resources) {
            EXPECT_EQ(resources->UsedSlots.load(), 0u);
        }
    }

    std::string Sql;
    std::string_view Body = Sql;
    std::chrono::milliseconds WriteTimeout{0};
    THangUp HangUp;
    std::string Output;
    size_t ReadUpTo = 0;
    bool Gone = false;
    std::coroutine_handle<> Waiter;
    NNet::TRequest Request;
    NNet::TResponse Response;
    std::vector<std::string> Log;
    THandlerTimes Times;
    size_t FollowerActors = 0;
    std::unique_ptr<NNet::IRouter> Router;
    bool Handled = false;
    std::exception_ptr Failure;
    NNet::TFuture<void> Serving;
};

} // namespace

// The answer leaves in chunks as the rows come. A client that does not read holds the query:
// no more than the result sink's window reaches the query actor, and nothing finishes.
// Once the client reads, the whole answer comes, with the row count as a trailer.
TEST(DistributedScheduler, QueryActorStreamsTheAnswerAsItsClientReads) {
    TStreamedRun run;
    TQueryCluster cluster;
    cluster.Settings.Transport.ChunkBytes = 4 << 10;
    cluster.Settings.Transport.WindowChunks = 2;
    ASSERT_NO_FATAL_FAILURE(cluster.Start());
    TDecimalsCompiler compiler;
    run.Start(cluster, compiler);
    // The first part has come: the router waits to write the headers.
    cluster.Cluster.PumpUntil([&] {
        return static_cast<bool>(run.Waiter);
    });
    ASSERT_TRUE(run.Waiter);
    cluster.Cluster.PumpFor(std::chrono::milliseconds(300));
    EXPECT_FALSE(run.Handled);
    EXPECT_TRUE(run.Output.empty());
    EXPECT_EQ(run.ChunksReceived(), cluster.Settings.Transport.WindowChunks);
    EXPECT_GT(cluster.Resources[0]->UsedSlots.load() + cluster.Resources[1]->UsedSlots.load(), 0u);

    run.Read(cluster);
    cluster.Cluster.PumpUntil([&] {
        return run.Handled;
    });
    ASSERT_TRUE(run.Handled);
    ASSERT_FALSE(run.Failure);
    EXPECT_GT(run.ChunksReceived(), 4 * cluster.Settings.Transport.WindowChunks);
    EXPECT_TRUE(run.Output.starts_with("HTTP/1.1 200 OK\r\n"));
    const auto body = DecodeChunked(run.Output);
    ASSERT_TRUE(body.Ended);
    EXPECT_EQ(body.Data, RunLocally(StreamedSql, cluster.Settings));
    EXPECT_TRUE(body.Trailers.starts_with("X-Qdb-Duplicate-Rows: 0\r\nX-Qdb-Execute-Seconds: "));
    EXPECT_TRUE(body.Trailers.ends_with("\r\nX-Qdb-Rows: 65536\r\n\r\n"));
    EXPECT_TRUE(run.Response.IsComplete());
    run.ExpectStopped(cluster);
}

// A client that stops reading and then hangs up in the middle of the answer cancels the
// query: the compute actors of both nodes stop, and the body has no last chunk. So does one
// that reads server-sent events.
TEST(DistributedScheduler, QueryActorStopsEveryNodeWhenItsClientHangsUpMidStream) {
    for (const std::string headers : {"", "Accept: text/event-stream\r\n"}) {
        SCOPED_TRACE(headers);
        TStreamedRun run(StreamedSql, headers);
        TQueryCluster cluster;
        cluster.Settings.Transport.ChunkBytes = 4 << 10;
        cluster.Settings.Transport.WindowChunks = 2;
        ASSERT_NO_FATAL_FAILURE(cluster.Start());
        TDecimalsCompiler compiler;
        run.Start(cluster, compiler);
        // The client reads a part of the answer, then stops.
        run.Read(cluster, 16 << 10);
        cluster.Cluster.PumpUntil([&] {
            return static_cast<bool>(run.Waiter);
        });
        ASSERT_TRUE(run.Waiter);
        ASSERT_FALSE(run.Handled);
        EXPECT_FALSE(DecodeChunked(run.Output).Data.empty());
        ASSERT_TRUE(run.HangUp.Waiter);
        run.Gone = true;
        cluster.Cluster.Follower.RunOnHome([&run] {
            std::exchange(run.HangUp.Waiter, {}).resume();
        });
        run.Read(cluster);
        cluster.Cluster.PumpUntil([&] {
            return run.Handled;
        });
        ASSERT_TRUE(run.Handled);
        ASSERT_FALSE(run.Failure);
        EXPECT_TRUE(std::ranges::contains(run.Log, std::string("Query: cancelled")));
        EXPECT_FALSE(DecodeChunked(run.Output).Ended);
        EXPECT_FALSE(run.Response.IsComplete());
        run.ExpectStopped(cluster);
    }
}

// A client that stops reading in the middle of the answer and stays connected cancels the
// query once a part has waited the write timeout for it, as a hang-up does.
TEST(DistributedScheduler, QueryActorStopsEveryNodeWhenItsClientStopsReading) {
    TStreamedRun run;
    run.WriteTimeout = std::chrono::milliseconds(100);
    TQueryCluster cluster;
    cluster.Settings.Transport.ChunkBytes = 4 << 10;
    cluster.Settings.Transport.WindowChunks = 2;
    ASSERT_NO_FATAL_FAILURE(cluster.Start());
    TDecimalsCompiler compiler;
    run.Start(cluster, compiler);
    run.Read(cluster, 16 << 10);
    cluster.Cluster.PumpUntil([&] {
        return run.Handled;
    });
    ASSERT_TRUE(run.Handled);
    ASSERT_FALSE(run.Failure);
    EXPECT_TRUE(std::ranges::contains(run.Log,
        std::string("HTTP: a client left a part of its answer unread for 100 ms; closing the connection")));
    EXPECT_TRUE(std::ranges::contains(run.Log, std::string("Query: cancelled")));
    const auto body = DecodeChunked(run.Output);
    EXPECT_FALSE(body.Data.empty());
    EXPECT_FALSE(body.Ended);
    // An unended chunked body closes the connection.
    EXPECT_FALSE(run.Response.IsComplete());
    run.ExpectStopped(cluster);
}

namespace {

// Plays the gateway and its query actor: a first part with more to come, then the last part
// once it gets TWakeUp, as a query that computes in silence between its parts.
class TSilentQueryProbe : public IActor {
public:
    explicit TSilentQueryProbe(std::atomic<bool>& cancelled, std::string first = "first;")
        : Cancelled_(cancelled)
        , First_(std::move(first))
    {}

    void Receive(TMessageId messageId, TBlob, TActorContext::TPtr ctx) override
    {
        if (messageId == TSpawnQueryActor::MessageId) {
            ctx->Send<TSpawnQueryActorResponse>(ctx->Sender(), TSpawnQueryActorResponse{.ActorId = ctx->Self()});
        } else if (messageId == TExecuteQuery::MessageId) {
            ctx->Send<TExecuteQueryResponse>(ctx->Sender(),
                TExecuteQueryResponse{.Response = First_, .More = true, .Seq = 1});
        } else if (messageId == TFetchQueryResult::MessageId) {
            Fetch_ = ctx->Sender();
        } else if (messageId == TWakeUp::MessageId) {
            ctx->Send<TExecuteQueryResponse>(Fetch_, TExecuteQueryResponse{.Response = std::string("last"),
                .Timing = TQueryTiming{.Rows = 2, .Execute = 0.5}});
        } else if (messageId == TCancelQuery::MessageId) {
            Cancelled_ = true;
        }
    }

private:
    std::atomic<bool>& Cancelled_;
    std::string First_;
    TActorId Fetch_;
};

} // namespace

// A write that waits for its client but wins its race against the write timeout leaves no clock
// behind: the query may then be silent for longer than the timeout, as one that waits for Kafka.
TEST(DistributedScheduler, QuerySilentLongerThanTheWriteTimeoutAfterAWinningWriteIsNotCancelled) {
    TStreamedRun run;
    run.WriteTimeout = std::chrono::milliseconds(300);
    std::atomic<bool> cancelled = false;
    TQueryCluster cluster;
    ASSERT_NO_FATAL_FAILURE(cluster.Start());
    auto& follower = cluster.Cluster.Follower;
    const auto probe = follower.Register(std::make_unique<TSilentQueryProbe>(cancelled));
    run.Start(cluster, probe);
    cluster.Cluster.PumpUntil([&] {
        return static_cast<bool>(run.Waiter);
    });
    ASSERT_TRUE(run.Waiter);
    // The client reads after a sixth of the timeout.
    cluster.Cluster.PumpFor(std::chrono::milliseconds(50));
    run.Read(cluster);
    // Silence for more than the timeout.
    cluster.Cluster.PumpFor(std::chrono::milliseconds(450));
    EXPECT_FALSE(run.Handled);
    EXPECT_FALSE(cancelled);
    EXPECT_EQ(DecodeChunked(run.Output).Data, "first;");
    follower.Send<TWakeUp>(cluster.Cluster.Client, probe, TWakeUp{});
    cluster.Cluster.PumpUntil([&] {
        return run.Handled;
    });
    ASSERT_TRUE(run.Handled);
    ASSERT_FALSE(run.Failure);
    const auto body = DecodeChunked(run.Output);
    EXPECT_TRUE(body.Ended);
    EXPECT_EQ(body.Data, "first;last");
    EXPECT_TRUE(run.Response.IsComplete());
    EXPECT_FALSE(cancelled);
    EXPECT_TRUE(run.Log.empty());
}

// A client that reads steadily, though slower than a whole part per write timeout, keeps its
// query: the clock counts the chunks of a part, not the part.
TEST(DistributedScheduler, QueryWhoseClientReadsSlowlyButSteadilyIsNotCancelled) {
    TStreamedRun run;
    run.WriteTimeout = std::chrono::milliseconds(250);
    std::atomic<bool> cancelled = false;
    TQueryCluster cluster;
    ASSERT_NO_FATAL_FAILURE(cluster.Start());
    auto& follower = cluster.Cluster.Follower;
    const std::string first(512 << 10, 'x');
    const auto probe = follower.Register(std::make_unique<TSilentQueryProbe>(cancelled, first));
    run.Start(cluster, probe);
    // 32 KiB every 20 ms: a 64 KiB chunk waits about 60 ms for the client, the whole part over 300 ms.
    while (!cancelled && DecodeChunked(run.Output).Data.size() < first.size()) {
        cluster.Cluster.PumpFor(std::chrono::milliseconds(20));
        run.Read(cluster, run.ReadUpTo + (32 << 10));
    }
    follower.Send<TWakeUp>(cluster.Cluster.Client, probe, TWakeUp{});
    run.Read(cluster);
    cluster.Cluster.PumpUntil([&] {
        return run.Handled;
    });
    ASSERT_TRUE(run.Handled);
    ASSERT_FALSE(run.Failure);
    EXPECT_FALSE(cancelled);
    EXPECT_TRUE(run.Log.empty());
    const auto body = DecodeChunked(run.Output);
    EXPECT_TRUE(body.Ended);
    EXPECT_TRUE(body.Data == first + "last");
}

// A cancel while the collector gathers the compute actors waits for its answer and stops
// the actors it names, so a reply still on its way leaves no actor behind.
TEST(DistributedScheduler, QueryActorCancelledWhileItGathersComputeActorsStopsThem) {
    TTestCluster cluster;
    const auto worker = cluster.AddWorker(true, 10);
    cluster.Worker(worker).DropReply = true;
    cluster.Ping(worker);
    TDecimalsCompiler compiler;
    NQdb::NScheduler::TSettings settings;
    std::vector<std::string> log;
    std::optional<TExecuteQueryResponse> answer;
    const auto client = cluster.Follower.Register(std::make_unique<TAnswerProbe>(answer));
    const auto query = cluster.Follower.Register(std::unique_ptr<IActor>(CreateQueryActor(
        [&] { return compiler.MakeQueryCompiler(); }, settings, cluster.Compile, ProbeLog(log))));
    cluster.Follower.Send<TExecuteQuery>(client, query, TExecuteQuery{.Query = "SELECT id FROM t"});
    const auto deadline = NNet::TClock::now() + std::chrono::seconds(10);
    while (!cluster.Worker(worker).LastResponse && NNet::TClock::now() < deadline) {
        cluster.Pump();
    }
    ASSERT_TRUE(cluster.Worker(worker).LastResponse);
    cluster.Follower.Send<TCancelQuery>(client, query, TCancelQuery{});
    cluster.PumpFor(std::chrono::milliseconds(20));
    EXPECT_FALSE(answer);
    EXPECT_EQ(cluster.Worker(worker).Resources->UsedSlots.load(), 1u);
    cluster.Reply(worker, *cluster.Worker(worker).LastResponse);
    cluster.PumpUntil([&] {
        return answer && cluster.Worker(worker).Resources->UsedSlots.load() == 0;
    });
    ASSERT_TRUE(answer) << "the cancelled query did not answer";
    ASSERT_FALSE(answer->Response);
    EXPECT_NE(answer->Response.error().ToString().find("query cancelled"), std::string::npos);
    EXPECT_FALSE(std::ranges::contains(log, std::string("Query: started 1 fragments")));
    EXPECT_EQ(cluster.Worker(worker).Resources->UsedSlots.load(), 0u);
}

// The end of a query and a cancel in one pass: the query answers once, with its end, and
// stops the compute actors of both nodes.
TEST(DistributedScheduler, QueryActorAnswersOnceWhenItsEndMeetsACancel) {
    TTestCluster cluster;
    TDecimalsCompiler compiler;
    NQdb::NScheduler::TSettings settings;
    settings.Scheduler.WorkerCount = 2;
    settings.ScanSplit.MaxScanTasks = 4;
    // Local schedulers that note the compute actors they create: the end comes from one of them.
    std::vector<TActorId> workers;
    for (auto* node : {&cluster.Leader, &cluster.Follower}) {
        workers.push_back(cluster.AddWorker(node == &cluster.Leader, 10));
        auto& resources = *cluster.Worker(workers.back()).Resources;
        resources.Scheduler = settings.Scheduler;
        cluster.Attach(resources, *node);
        cluster.Ping(workers.back());
    }
    auto& follower = cluster.Follower;
    for (const bool failed : {false, true}) {
        SCOPED_TRACE(failed ? "compute error" : "finish");
        std::vector<std::string> log;
        std::vector<TExecuteQueryResponse> answers;
        const auto leaderActors = cluster.Leader.ActorsSize();
        const auto followerActors = follower.ActorsSize();
        const auto client = follower.Register(std::make_unique<TAnswersProbe>(answers));
        const auto query = follower.Register(std::unique_ptr<IActor>(CreateQueryActor(
            [&] { return compiler.MakeQueryCompiler(); }, settings, cluster.Compile, ProbeLog(log))));
        follower.Send<TExecuteQuery>(client, query, TExecuteQuery{.Query = EndlessCrossJoinSql});
        const auto started = [&] {
            return std::ranges::contains(log, std::string("Query: started 2 fragments"));
        };
        // The deadlines only guard against a hang.
        auto deadline = NNet::TClock::now() + std::chrono::seconds(60);
        while (!started() && answers.empty() && NNet::TClock::now() < deadline) {
            cluster.Pump();
        }
        ASSERT_TRUE(started());
        ASSERT_TRUE(answers.empty());
        const auto computeActor = cluster.Worker(workers.front()).LastResponse->ActorIds.front();
        // Both wait in the query actor's mailbox until the next pass.
        if (failed) {
            follower.Send<TComputeError>(computeActor, query, TComputeError{.Message = "fragment failed"});
        } else {
            follower.Send<TFinish>(computeActor, query, TFinish{});
        }
        follower.Send<TCancelQuery>(client, query, TCancelQuery{});
        deadline = NNet::TClock::now() + std::chrono::seconds(10);
        do {
            cluster.Pump();
        } while ((cluster.Leader.ActorsSize() != leaderActors || follower.ActorsSize() != followerActors + 1
                     || answers.empty())
            && NNet::TClock::now() < deadline);
        ASSERT_EQ(answers.size(), 1u);
        EXPECT_EQ(answers.front().Response.has_value(), !failed);
        EXPECT_FALSE(std::ranges::contains(log, std::string("Query: cancelled")));
        EXPECT_EQ(cluster.Leader.ActorsSize(), leaderActors);
        EXPECT_EQ(follower.ActorsSize(), followerActors + 1);
        for (const auto worker : workers) {
            EXPECT_EQ(cluster.Worker(worker).Resources->UsedSlots.load(), 0u);
        }
        // On the pool one pump does not process the poison; the next iteration's baseline must not count the client.
        follower.Send<TPoison>(client, client, TPoison{});
        cluster.PumpUntil([&] {
            return follower.ActorsSize() == followerActors;
        });
        EXPECT_EQ(follower.ActorsSize(), followerActors);
    }
}

// After its node restarts, a query actor may get the id of one that died, whose compute actors on
// other nodes still send to it: what does not come from its own compute actors must not end it.
TEST(DistributedScheduler, QueryActorTakesItsEndOnlyFromItsComputeActors) {
    TQueryCluster cluster;
    ASSERT_NO_FATAL_FAILURE(cluster.Start());
    TDecimalsCompiler compiler;
    auto& follower = cluster.Cluster.Follower;
    std::vector<std::string> log;
    std::vector<TExecuteQueryResponse> answers;
    const auto client = follower.Register(std::make_unique<TAnswersProbe>(answers));
    const auto query = follower.Register(std::unique_ptr<IActor>(CreateQueryActor(
        [&] { return compiler.MakeQueryCompiler(); }, cluster.Settings, cluster.Cluster.Compile, ProbeLog(log))));
    follower.Send<TExecuteQuery>(client, query, TExecuteQuery{.Query = EndlessCrossJoinSql});
    cluster.Cluster.PumpUntil([&] {
        return std::ranges::contains(log, std::string("Query: started 2 fragments"));
    });
    ASSERT_TRUE(std::ranges::contains(log, std::string("Query: started 2 fragments")));
    follower.Send<TFinish>(client, query, TFinish{});
    follower.Send<TComputeError>(client, query, TComputeError{.Message = "an orphan stopped"});
    cluster.Cluster.PumpFor(std::chrono::milliseconds(100));
    EXPECT_TRUE(answers.empty());
    follower.Send<TCancelQuery>(client, query, TCancelQuery{});
    cluster.Cluster.PumpUntil([&] {
        return !answers.empty();
    });
    ASSERT_EQ(answers.size(), 1u);
    ASSERT_FALSE(answers.front().Response);
    EXPECT_NE(answers.front().Response.error().ToString().find("query cancelled"), std::string::npos);
}

namespace {

// A query compiler whose table factory waits for Released; it notes whether a table was
// opened and the thread the compiler is destroyed on.
struct THeldCompiler {
    std::shared_future<void> Released;
    std::atomic<bool> Opened = false;
    std::atomic<bool> Destroyed = false;
    std::atomic<std::thread::id> DestroyedOn;

    std::unique_ptr<NCompiler::TQueryCompiler> Make(TDecimalsCompiler& base)
    {
        // The compiler holds the table factory, so this goes with the compiler.
        std::shared_ptr<void> note(nullptr, [this](void*) {
            DestroyedOn = std::this_thread::get_id();
            Destroyed = true;
        });
        auto sources = std::make_shared<std::vector<std::unique_ptr<TParquetFile>>>();
        return std::make_unique<NCompiler::TQueryCompiler>(TestModuleBase(), base.Catalog,
            [this, note, sources](NQumir::NAst::TTypeFactory& types, std::string_view)
                -> std::expected<TOperatorPtr, NQumir::TError> {
                Opened = true;
                Released.wait();
                auto& source = sources->emplace_back(std::make_unique<TParquetFile>(DecimalsPath));
                return NQumir::MakeIntrusive<TSourceOperator>(types, Borrow(*source), "t");
            }, base.Options);
    }
};

} // namespace

// The first query holds the compile thread in its planning, the second waits behind it.
// A cancel answers each at once. Released, the first compile ends and its result is dropped;
// the second never compiles. Both plans are freed off the actor thread, and no node is asked.
TEST(DistributedScheduler, QueryActorCancelledWhileItCompilesAnswersAtOnce) {
    // The compilers outlive the compile thread; a failed check releases them before it stops.
    TDecimalsCompiler compiler;
    std::array<THeldCompiler, 2> held;
    TTestCluster cluster;
    std::promise<void> release;
    const auto released = release.get_future().share();
    for (auto& compile : held) {
        compile.Released = released;
    }
    const auto worker = cluster.AddWorker(true, 10);
    cluster.Ping(worker);
    NQdb::NScheduler::TSettings settings;
    std::vector<TExecuteQueryResponse> answers;
    const auto client = cluster.Follower.Register(std::make_unique<TAnswersProbe>(answers));
    const auto actors = cluster.Follower.ActorsSize();
    std::array<TActorId, 2> queries;
    for (size_t i = 0; i < queries.size(); ++i) {
        queries[i] = cluster.Follower.Register(std::unique_ptr<IActor>(CreateQueryActor(
            [&, i] { return held[i].Make(compiler); }, settings, cluster.Compile, [](const std::string&) {})));
        cluster.Follower.Send<TExecuteQuery>(client, queries[i], TExecuteQuery{.Query = "SELECT id FROM t"});
    }
    cluster.PumpUntil([&] {
        return held[0].Opened.load();
    });
    ASSERT_TRUE(held[0].Opened.load());
    for (const auto query : queries) {
        cluster.Follower.Send<TCancelQuery>(client, query, TCancelQuery{});
    }
    cluster.PumpUntil([&] {
        return answers.size() >= 2 && cluster.Follower.ActorsSize() == actors;
    });
    ASSERT_EQ(answers.size(), 2u) << "a cancel did not answer at once";
    for (const auto& answer : answers) {
        ASSERT_FALSE(answer.Response);
        EXPECT_NE(answer.Response.error().ToString().find("query cancelled"), std::string::npos);
    }
    EXPECT_EQ(cluster.Follower.ActorsSize(), actors);

    release.set_value();
    cluster.PumpUntil([&] {
        return held[0].Destroyed.load() && held[1].Destroyed.load();
    });
    for (const auto& compile : held) {
        EXPECT_TRUE(compile.Destroyed.load());
        EXPECT_NE(compile.DestroyedOn.load(), std::this_thread::get_id());
    }
    EXPECT_FALSE(held[1].Opened.load());
    // A result taken for a live query would ask the scheduler for compute actors.
    cluster.PumpFor(std::chrono::milliseconds(20));
    EXPECT_EQ(answers.size(), 2u);
    EXPECT_FALSE(cluster.Worker(worker).LastRequest);
    EXPECT_EQ(cluster.Worker(worker).Resources->UsedSlots.load(), 0u);
}

// The lexer throws on an unterminated comment: the query answers with the error,
// and the node serves the next query.
TEST(DistributedScheduler, QueryActorAnswersAnErrorThrownWhileItCompiles) {
    TQueryCluster cluster;
    ASSERT_NO_FATAL_FAILURE(cluster.Start());
    TDecimalsCompiler compiler;
    std::vector<std::string> log;
    const auto failed = cluster.Run(compiler, "/* unterminated", std::nullopt, log);
    ASSERT_TRUE(failed);
    ASSERT_FALSE(failed->Response);
    EXPECT_NE(failed->Response.error().ToString().find("unterminated block comment"), std::string::npos)
        << failed->Response.error().ToString();
    const std::string next = "SELECT id, d9 FROM t WHERE id % 3 <> 0 ORDER BY id DESC LIMIT 10";
    const auto answer = cluster.Run(compiler, next, std::nullopt, log);
    ASSERT_TRUE(answer);
    ASSERT_TRUE(answer->Response) << answer->Response.error().ToString();
    EXPECT_EQ(*answer->Response, RunLocally(next, cluster.Settings));
}

// A task that throws on a compute node ends the query with its error instead of a hang.
TEST(DistributedScheduler, QueryActorAnswersAnErrorThrownByATask) {
    TQueryCluster cluster;
    ASSERT_NO_FATAL_FAILURE(cluster.Start());
    TDecimalsCompiler compiler;
    std::vector<std::string> log;
    // d15 holds values far beyond 99.99, so the cast throws while the scans run.
    const auto failed = cluster.Run(compiler, "SELECT CAST(d15 AS DECIMAL(4,2)) AS c FROM t", std::nullopt, log);
    ASSERT_TRUE(failed);
    ASSERT_FALSE(failed->Response);
    EXPECT_NE(failed->Response.error().ToString().find("value does not fit DECIMAL precision 4"), std::string::npos)
        << failed->Response.error().ToString();
}

namespace {

// A table whose scans throw an exception without a message.
struct TSilentlyFailingTable final : TMockSource {
    bool Next(TRowSet&) override {
        throw std::runtime_error("");
    }
};

} // namespace

// The scheduler gives a task's exception without a message a text of its own, so it still fails the query.
TEST(DistributedScheduler, QueryActorAnswersAnErrorWithoutAMessageThrownByATask) {
    TQueryCluster cluster;
    const auto table = std::make_shared<TSilentlyFailingTable>();
    cluster.TableResolver = [table](const std::string&) {
        return table;
    };
    ASSERT_NO_FATAL_FAILURE(cluster.Start());
    TDecimalsCompiler compiler;
    std::vector<std::string> log;
    const auto failed = cluster.Run(compiler, "SELECT id FROM t", std::nullopt, log);
    ASSERT_TRUE(failed);
    ASSERT_FALSE(failed->Response);
    EXPECT_NE(failed->Response.error().ToString().find("scheduler task failed with an exception without a message"),
        std::string::npos) << failed->Response.error().ToString();
}

// The plan of an answered query is freed on the compile thread, not with the actor.
TEST(DistributedScheduler, QueryActorFreesItsPlanOnTheCompileThread) {
    TDecimalsCompiler compiler;
    THeldCompiler held;
    TTestCluster cluster;
    std::promise<void> release;
    held.Released = release.get_future().share();
    release.set_value();
    std::vector<TExecuteQueryResponse> answers;
    const auto client = cluster.Follower.Register(std::make_unique<TAnswersProbe>(answers));
    const auto query = cluster.Follower.Register(std::unique_ptr<IActor>(CreateQueryActor(
        [&] { return held.Make(compiler); }, NQdb::NScheduler::TSettings{}, cluster.Compile, [](const std::string&) {})));
    cluster.Follower.Send<TExecuteQuery>(client, query, TExecuteQuery{.Query = "EXPLAIN SELECT id FROM t"});
    // The answer and the free on the compile thread may come in either order.
    cluster.PumpUntil([&] {
        return held.Destroyed.load() && !answers.empty();
    });
    ASSERT_EQ(answers.size(), 1u) << "the query did not answer";
    ASSERT_TRUE(answers.front().Response) << answers.front().Response.error().ToString();
    EXPECT_TRUE(held.Opened.load());
    EXPECT_TRUE(held.Destroyed.load());
    EXPECT_NE(held.DestroyedOn.load(), std::this_thread::get_id());
}

// Joins whose build lanes and probes the split puts on both nodes: each node's
// filter merges every build lane, so the rows are those of a local run without
// filters. One build side is empty; one key range, [40, 50], lets the scan
// lanes of `a` skip all but two of t's 16 row groups.
TEST(DistributedScheduler, QueryActorRunsRuntimeFiltersAcrossNodes) {
    TQueryCluster cluster;
    ASSERT_NO_FATAL_FAILURE(cluster.Start());
    TDecimalsCompiler compiler(WithRuntimeFilters);
    const std::string boundedSql =
        "SELECT a.id, b.s FROM t a JOIN t b ON a.id = b.id WHERE b.id BETWEEN 40 AND 50 ORDER BY a.id";
    TSplitQuery bounded(boundedSql, cluster.Settings, WithRuntimeFilters);
    EXPECT_TRUE(std::ranges::any_of(bounded.Lowered.NodeSpecs, [](const auto& node) {
        const auto* scan = node ? std::get_if<NQdb::NScheduler::TParquetScanNode>(&node->Body) : nullptr;
        return scan && scan->Morsels && !scan->Morsels->RuntimeFilters.empty();
    }));
    for (const std::string sql : {std::string(RuntimeFilterJoinSql),
             std::string("SELECT id, d9 FROM t WHERE id IN (SELECT id FROM t WHERE id % 7 = 0) ORDER BY id"),
             std::string("SELECT a.id, b.s FROM t a JOIN t b ON a.id = b.id WHERE b.id < 0 ORDER BY a.id"),
             boundedSql}) {
        for (const std::optional<size_t> width : {std::optional<size_t>(), std::optional<size_t>(4)}) {
            SCOPED_TRACE(sql + " width " + std::to_string(width.value_or(2)));
            ASSERT_NO_FATAL_FAILURE(cluster.ExpectRowsOfLocalRun(compiler, sql, width, cluster.Settings));
        }
    }
}

// Morsels of one row group: the scan lanes on each node take the row groups
// of each other's ranges, and the rows are those of static ranges.
TEST(DistributedScheduler, QueryActorRunsScanMorselsOnEveryNode) {
    TQueryCluster cluster;
    cluster.Settings.ScanSplit.MorselRows = 1;
    ASSERT_NO_FATAL_FAILURE(cluster.Start());
    auto staticRanges = cluster.Settings;
    staticRanges.ScanSplit.MorselRows = 0;
    TDecimalsCompiler compiler(WithRuntimeFilters);
    for (const std::string sql : {
             std::string("SELECT id % 7 AS k, COUNT(*) AS n, SUM(d15) AS total, MIN(s) AS lo FROM t "
                 "WHERE id % 3 <> 0 GROUP BY id % 7 ORDER BY k"),
             std::string(RuntimeFilterJoinSql),
             std::string(LateLookupSql),
         }) {
        for (const std::optional<size_t> width : {std::optional<size_t>(), std::optional<size_t>(4)}) {
            SCOPED_TRACE(sql + " width " + std::to_string(width.value_or(2)));
            ASSERT_NO_FATAL_FAILURE(cluster.ExpectRowsOfLocalRun(compiler, sql, width, staticRanges));
        }
    }
}

// With more partitions than nodes, a shuffle lane has several partitions on
// the other node: they cross through one relay, which routes them to their
// consumers, with and without the lane's runtime filter.
TEST(DistributedScheduler, QueryActorRunsShufflesThroughRelays) {
    TQueryCluster cluster;
    cluster.Settings.HashShuffle.PartitionCount = 4;
    ASSERT_NO_FATAL_FAILURE(cluster.Start());
    for (const auto& options : {WithoutRuntimeFilters, WithRuntimeFilters}) {
        TDecimalsCompiler compiler(options);
        for (const std::string sql : {
                 std::string("SELECT id % 7 AS k, COUNT(*) AS n, SUM(d15) AS total, MIN(s) AS lo FROM t "
                     "WHERE id % 3 <> 0 GROUP BY id % 7 ORDER BY k"),
                 std::string(RuntimeFilterJoinSql),
                 std::string("SELECT id, d9 FROM t WHERE id IN (SELECT id FROM t WHERE id % 7 = 0) ORDER BY id"),
                 // Without filters, the second join reads the first one's lanes wherever the split puts them.
                 std::string("SELECT a.id, c.d9 FROM t a JOIN t b ON a.id = b.id JOIN t c ON a.id = c.id "
                     "WHERE a.id % 5 = 0 ORDER BY a.id"),
             }) {
            SCOPED_TRACE(sql);
            EXPECT_GT(RelayCuts(compiler, sql, cluster.Settings, 4), 0u);
            ASSERT_NO_FATAL_FAILURE(cluster.ExpectRowsOfLocalRun(compiler, sql, 4, cluster.Settings));
        }
    }
}

// CTEs read twice whose producer lanes, publish task and consumer lanes the
// split spreads over both nodes: every reference reads each spooled row once,
// as in a local run.
TEST(DistributedScheduler, QueryActorRunsCtesAcrossNodes) {
    using namespace NQdb::NScheduler;
    TQueryCluster cluster;
    // Small shuffle batches give a join's lanes several batches each, so a
    // spool segment holds batches of several producer lanes.
    cluster.Settings.HashShuffle.TargetOutputBatchRows = 16;
    cluster.Settings.HashShuffle.MaxOutputBatchRows = 16;
    ASSERT_NO_FATAL_FAILURE(cluster.Start());

    // At width 4 both kinds of CTE cut run: segments to the publish task and
    // copies of the spool to the other node's consumer lanes.
    auto settings = cluster.Settings;
    settings.Scheduler.WorkerCount = 4;
    TSplitQuery query(CteSql, settings, WithoutRuntimeFilters);
    auto& lowered = query.Lowered;
    ApplySplit(lowered, query.Partition(2));
    size_t copies = 0;
    size_t segmentCuts = 0;
    for (const auto& record : lowered.NodeSpecs) {
        if (const auto* source = record ? std::get_if<TCteSourceNode>(&record->Body) : nullptr) {
            ++(source->Seal ? copies : segmentCuts);
        }
    }
    EXPECT_GT(copies, 0u);
    EXPECT_GT(segmentCuts, 0u);

    TDecimalsCompiler compiler;
    for (const std::string sql : {
             std::string(CteSql),
             std::string("WITH r AS (SELECT id % 50 AS k, COUNT(*) AS c FROM t GROUP BY id % 50) "
                 "SELECT COUNT(*) AS n, SUM(a.c) AS s FROM r a JOIN r b ON a.k = b.k"),
             std::string("WITH r AS (SELECT id % 7 AS k, SUM(id) AS s FROM t GROUP BY id % 7) "
                 "SELECT k, s FROM r WHERE s = (SELECT MAX(s) FROM r)"),
             std::string("WITH r AS (SELECT id, d9 FROM t WHERE id % 3 <> 0) "
                 "SELECT a.id, b.d9 FROM r a JOIN r b ON a.id = b.id + 1 ORDER BY a.id"),
             std::string("WITH r AS (SELECT a.id, b.d9 FROM t a JOIN t b ON a.id = b.id WHERE a.id % 3 <> 0) "
                 "SELECT COUNT(*) AS n, SUM(id) AS s FROM (SELECT id FROM r UNION ALL SELECT id FROM r WHERE id > 100) u"),
         }) {
        for (const std::optional<size_t> width : {std::optional<size_t>(), std::optional<size_t>(4)}) {
            SCOPED_TRACE(sql + " width " + std::to_string(width.value_or(2)));
            ASSERT_NO_FATAL_FAILURE(cluster.ExpectRowsOfLocalRun(compiler, sql, width, cluster.Settings));
        }
    }
}

// The HOP lanes travel in the graph spec and run on the node of their input lane.
TEST(DistributedScheduler, QueryActorRunsHopAcrossNodes) {
    TQueryCluster cluster;
    ASSERT_NO_FATAL_FAILURE(cluster.Start());
    TDecimalsCompiler compiler;
    for (const std::string sql : {
             "SELECT id % 3 AS k, COUNT(*) AS n, SUM(d15) AS total, MIN(s) AS lo FROM HOP(t, id, 16, 40) GROUP BY id % 3",
             "SELECT id, s FROM HOP(t, id, 16, 40, 4) WHERE id % 5 = 0",
         }) {
        for (const std::optional<size_t> width : {std::optional<size_t>(), std::optional<size_t>(4)}) {
            SCOPED_TRACE(sql + " width " + std::to_string(width.value_or(2)));
            std::vector<std::string> log;
            const auto answer = cluster.Run(compiler, sql, width, log);
            ASSERT_TRUE(answer);
            ASSERT_TRUE(answer->Response) << answer->Response.error().ToString();
            EXPECT_TRUE(std::ranges::contains(log, std::string("Query: started 2 fragments")));
            EXPECT_EQ(SortedRows(*answer->Response), SortedRows(RunLocally(sql, cluster.Settings)));
        }
    }
}

// Two partitions of 300000 rows whose times go back by up to 20 ms; with a lateness of 5 ms the rows of
// the second batch of 2^18 below the watermark of the first are late. Each partition drops the rows of
// a key it kept within 10 s. Both counts cross from the lane of each node to the query actor, and
// reach the CLI's in a local run.
TEST(DistributedScheduler, QueryActorCountsTheLateAndDuplicateRowsOfEveryLane) {
    const auto table = TSyntheticTable::Load("[synthetic]\nseed = 5\npartitions = 2\nrows = 300000\nrate = 1000\n"
        "start = 2026-01-01T00:00:00Z\njitter = 20000\nlateness = 5000\ntime = ts\n"
        "columns = part partition, k i64 0 99999\ndedup_key = k\ndedup_ttl = 10000000\n", "late").value();
    std::vector<TDroppedRows> dropped;
    TDroppedRows total;
    for (const int partition : {0, 1}) {
        const auto source = table->MakeSource(std::vector<int>{partition}, std::nullopt, {}, nullptr);
        source->TrackEventTime("ts", std::numeric_limits<uint64_t>::max());
        TRowSet rows;
        while (source->Next(rows)) {
            Release(&rows);
        }
        dropped.push_back(source->DroppedRows());
        ASSERT_GT(dropped.back().Late, 0u);
        ASSERT_GT(dropped.back().Duplicate, 0u);
        total += dropped.back();
    }

    TQueryCluster cluster;
    cluster.TableResolver = [table](const std::string&) {
        return table;
    };
    ASSERT_NO_FATAL_FAILURE(cluster.Start());
    TExternalModuleCatalog catalog;
    const TCompilerFactory compilers = [&] {
        return std::make_unique<NCompiler::TQueryCompiler>(TestModuleBase(), catalog,
            [table](NQumir::NAst::TTypeFactory& types, std::string_view) -> std::expected<TOperatorPtr, NQumir::TError> {
                return NQumir::MakeIntrusive<TSourceOperator>(types, table, table->Path());
            });
    };
    const std::string sql = "SELECT part, count(*) AS n FROM "
        "HOP(late, ts, INTERVAL '1000' SECOND, INTERVAL '1000' SECOND) GROUP BY window_start, part";
    std::vector<std::string> rows;
    for (const int partition : {0, 1}) {
        const auto& lane = dropped[static_cast<size_t>(partition)];
        rows.push_back(std::format("{},{}", partition, 300000 - lane.Late - lane.Duplicate));
    }
    std::vector<std::string> log;
    const auto answer = cluster.RunAtOnce(compilers, {sql}, std::nullopt, log).front();
    ASSERT_TRUE(answer);
    ASSERT_TRUE(answer->Response) << answer->Response.error().ToString();
    EXPECT_TRUE(std::ranges::contains(log, std::string("Query: started 2 fragments")));
    EXPECT_EQ(SortedRows(*answer->Response), rows);
    ASSERT_TRUE(answer->Timing);
    EXPECT_EQ(answer->Timing->Dropped.Late, total.Late);
    EXPECT_EQ(answer->Timing->Dropped.LateWindow, 0u);
    EXPECT_EQ(answer->Timing->Dropped.Duplicate, total.Duplicate);

    // The CLI runs it in its process.
    TDroppedRows local;
    EXPECT_EQ(SortedRows(RunLocally(*compilers(), sql, cluster.Settings, &local)), rows);
    EXPECT_EQ(local.Late, total.Late);
    EXPECT_EQ(local.LateWindow, 0u);
    EXPECT_EQ(local.Duplicate, total.Duplicate);
}

namespace {

// The events of a text/event-stream body (WHATWG HTML, "Server-sent events"): the name of each and
// its data lines joined with LF. A line ends at CR, LF or CRLF.
std::vector<std::pair<std::string, std::string>> ParseEvents(std::string_view body)
{
    std::vector<std::pair<std::string, std::string>> events;
    std::string name;
    std::optional<std::string> data;
    while (!body.empty()) {
        const auto end = std::min(body.find_first_of("\r\n"), body.size());
        const auto line = body.substr(0, end);
        body.remove_prefix(std::min(body.substr(end, 2) == "\r\n" ? end + 2 : end + 1, body.size()));
        if (line.empty()) {
            events.emplace_back(std::exchange(name, {}), std::exchange(data, std::nullopt).value_or(""));
        } else if (line.starts_with("event: ")) {
            name = line.substr(7);
        } else if (line.starts_with("data: ")) {
            data = (data ? *data + "\n" : std::string()) + std::string(line.substr(6));
        }
    }
    return events;
}

uint64_t JsonCount(const llvm::json::Object& object, llvm::StringRef key)
{
    const auto value = object.getInteger(key);
    EXPECT_TRUE(value && *value >= 0) << key.str();
    return value ? static_cast<uint64_t>(*value) : 0;
}

TDroppedRows JsonDropped(const llvm::json::Object& object)
{
    return {
        .Late = JsonCount(object, "late_rows"),
        .LateWindow = JsonCount(object, "late_window_rows"),
        .Duplicate = JsonCount(object, "duplicate_rows"),
    };
}

// The value of trailer `name` of a chunked body.
uint64_t TrailerCount(const std::string& trailers, const std::string& name)
{
    const auto start = trailers.find(name + ": ");
    EXPECT_NE(start, std::string::npos) << name;
    uint64_t count = 0;
    if (start != std::string::npos) {
        const auto* first = trailers.data() + start + name.size() + 2;
        std::from_chars(first, trailers.data() + trailers.size(), count);
    }
    return count;
}

} // namespace

// Two partitions of 10^6 rows of a stream, whose W rises with each batch of 2^18 rows; their times go
// back by up to 20 ms, past a lateness of 5 ms, and repeat keys within 10 s. Asked for text/event-stream,
// a windowed aggregate over them answers its plain answer as `rows` events, and `progress` events as the
// window bound at the result sink rises, each with its close delay, which the run of the query bounds:
// the counts grow to the totals that the plain answer sends as trailers and that the `end` event
// repeats. With no row through the WHERE no window opens, and the bound rises all the same.
TEST(DistributedScheduler, QueryActorSendsTheProgressOfAStream) {
    const auto table = TSyntheticTable::Load("[synthetic]\nseed = 5\npartitions = 2\nrows = 1000000\nrate = 1000\n"
        "start = 2026-01-01T00:00:00Z\njitter = 20000\nlateness = 5000\ntime = ts\n"
        "columns = part partition, k i64 0 99999\ndedup_key = k\ndedup_ttl = 10000000\n", "late").value();
    TQueryCluster cluster;
    cluster.TableResolver = [table](const std::string&) {
        return table;
    };
    ASSERT_NO_FATAL_FAILURE(cluster.Start());
    TExternalModuleCatalog catalog;
    const TCompilerFactory compilers = [&] {
        return std::make_unique<NCompiler::TQueryCompiler>(TestModuleBase(), catalog,
            [table](NQumir::NAst::TTypeFactory& types, std::string_view) -> std::expected<TOperatorPtr, NQumir::TError> {
                return NQumir::MakeIntrusive<TSourceOperator>(types, table, table->Path());
            });
    };
    const auto answer = [&](TStreamedRun& run) {
        run.Start(cluster, cluster.Cluster.Follower.Register(std::unique_ptr<IActor>(CreateGatewayActor(
            compilers, cluster.Settings, cluster.Cluster.Compile, ProbeLog(run.Log)))));
        run.Read(cluster);
        cluster.Cluster.PumpUntil([&] {
            return run.Handled;
        });
        EXPECT_TRUE(run.Handled);
        EXPECT_FALSE(run.Failure);
        EXPECT_TRUE(run.Output.starts_with("HTTP/1.1 200 OK\r\n")) << run.Output.substr(0, 1000);
        return DecodeChunked(run.Output);
    };
    const std::string hop = " FROM HOP(late, ts, INTERVAL '10' SECOND, INTERVAL '10' SECOND)";
    // The windows of the aggregate, from the answer of the first query.
    std::vector<std::string> windows;
    for (const std::string sql : {
             "SELECT window_start, count(*) AS n" + hop + " GROUP BY window_start",
             "SELECT window_start, count(*) AS n" + hop + " GROUP BY window_start HAVING count(*) > 18200",
             "SELECT window_start, count(*) AS n" + hop + " WHERE k < 0 GROUP BY window_start",
         }) {
        SCOPED_TRACE(sql);
        TStreamedRun plainRun(sql);
        const auto plain = answer(plainRun);
        ASSERT_TRUE(plain.Ended);
        TStreamedRun eventsRun(sql, "Accept: text/event-stream\r\n");
        const auto started = std::chrono::steady_clock::now();
        const auto body = answer(eventsRun);
        const auto run = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - started);
        ASSERT_TRUE(body.Ended);
        EXPECT_NE(eventsRun.Output.find("\r\nContent-Type: text/event-stream; charset=utf-8\r\n"), std::string::npos);

        const auto events = ParseEvents(body.Data);
        ASSERT_FALSE(events.empty());
        EXPECT_EQ(events.back().first, "end");
        std::string rows;
        uint64_t bound = 0;
        size_t progress = 0;
        TDroppedRows dropped;
        // The row type comes first.
        EXPECT_EQ(events.front().first, "schema");
        for (size_t i = 1; i + 1 < events.size(); ++i) {
            const auto& [name, data] = events[i];
            if (name == "rows") {
                rows += data;
                continue;
            }
            ASSERT_EQ(name, "progress");
            auto json = llvm::json::parse(data);
            ASSERT_TRUE(static_cast<bool>(json)) << llvm::toString(json.takeError());
            const auto* object = json->getAsObject();
            ASSERT_TRUE(object);
            // A progress event goes out only when the bound rose.
            const auto time = JsonCount(*object, "window_bound");
            EXPECT_GT(time, bound);
            bound = time;
            ++progress;
            const auto counts = JsonDropped(*object);
            EXPECT_GE(counts.Late, dropped.Late);
            EXPECT_GE(counts.LateWindow, dropped.LateWindow);
            EXPECT_GE(counts.Duplicate, dropped.Duplicate);
            dropped = counts;
            const auto delay = object->getNumber("close_delay_ms");
            ASSERT_TRUE(delay);
            EXPECT_LE(*delay, run.count());
        }
        EXPECT_GT(progress, 0u);
        EXPECT_EQ(rows.substr(0, rows.find('\n')), plain.Data.substr(0, plain.Data.find('\n')));
        EXPECT_EQ(SortedRows(rows), SortedRows(plain.Data));

        auto end = llvm::json::parse(events.back().second);
        ASSERT_TRUE(static_cast<bool>(end)) << llvm::toString(end.takeError());
        const auto* totals = end->getAsObject();
        ASSERT_TRUE(totals);
        const auto total = JsonDropped(*totals);
        EXPECT_EQ(JsonCount(*totals, "rows"), TrailerCount(plain.Trailers, "X-Qdb-Rows"));
        EXPECT_EQ(total.Late, TrailerCount(plain.Trailers, "X-Qdb-Late-Rows"));
        EXPECT_EQ(total.LateWindow, TrailerCount(plain.Trailers, "X-Qdb-Late-Window-Rows"));
        EXPECT_EQ(total.Duplicate, TrailerCount(plain.Trailers, "X-Qdb-Duplicate-Rows"));
        EXPECT_GT(total.Late, 0u);
        EXPECT_GT(total.Duplicate, 0u);
        EXPECT_LE(dropped.Late, total.Late);
        EXPECT_LE(dropped.Duplicate, total.Duplicate);

        const auto answered = SortedRows(plain.Data);
        if (windows.empty()) {
            for (const auto& row : answered) {
                windows.push_back(row.substr(0, row.find(',')));
            }
        }
        // The last bound passed a window of the answer.
        if (sql.find("WHERE") == std::string::npos) {
            const auto first = ParseTimestamp(windows.front());
            ASSERT_TRUE(first) << windows.front();
            EXPECT_LT(static_cast<uint64_t>(*first), bound);
        }
        if (sql.find("HAVING") != std::string::npos) {
            EXPECT_GT(answered.size(), 0u);
            EXPECT_LT(answered.size(), windows.size());
        }
    }
}

// A paced stream (speed = 10) plays its 20 virtual seconds in 2 s, a batch of the rows due each
// millisecond. Its server-sent events get a `progress` event as the window bound rises, while the
// stream runs, and each has a close delay above 0, the scan stamping the time it reached the bound;
// the windows hold every row.
TEST(DistributedScheduler, QueryActorSendsTheProgressOfAPacedStreamAsItPlays) {
    const auto table = TSyntheticTable::Load("[synthetic]\npartitions = 2\nrows = 20000\nrate = 1000\nspeed = 10\n"
        "start = 2026-01-01T00:00:00Z\ntime = ts\ncolumns = part partition\n", "paced").value();
    TQueryCluster cluster;
    cluster.TableResolver = [table](const std::string&) {
        return table;
    };
    ASSERT_NO_FATAL_FAILURE(cluster.Start());
    TExternalModuleCatalog catalog;
    const TCompilerFactory compilers = [&] {
        return std::make_unique<NCompiler::TQueryCompiler>(TestModuleBase(), catalog,
            [table](NQumir::NAst::TTypeFactory& types, std::string_view) -> std::expected<TOperatorPtr, NQumir::TError> {
                return NQumir::MakeIntrusive<TSourceOperator>(types, table, table->Path());
            });
    };
    TStreamedRun run("SELECT window_start, count(*) AS n "
        "FROM HOP(paced, ts, INTERVAL '1' SECOND, INTERVAL '1' SECOND) GROUP BY window_start",
        "Accept: text/event-stream\r\n");
    run.Start(cluster, cluster.Cluster.Follower.Register(std::unique_ptr<IActor>(CreateGatewayActor(
        compilers, cluster.Settings, cluster.Cluster.Compile, ProbeLog(run.Log)))));
    run.Read(cluster);
    cluster.Cluster.PumpUntil([&] {
        return run.Output.find("event: progress") != std::string::npos || run.Handled;
    });
    const auto firstClosed = NNet::TClock::now();
    cluster.Cluster.PumpUntil([&] {
        return run.Handled;
    });
    ASSERT_TRUE(run.Handled);
    ASSERT_FALSE(run.Failure);
    // The first bound passes at 1 s of the 20 virtual seconds: the stream plays on for about 1.9 s.
    EXPECT_GT(NNet::TClock::now() - firstClosed, std::chrono::seconds(1));
    const auto body = DecodeChunked(run.Output);
    ASSERT_TRUE(body.Ended);
    const auto events = ParseEvents(body.Data);
    ASSERT_FALSE(events.empty());
    EXPECT_EQ(events.back().first, "end");
    std::string rows;
    size_t progress = 0;
    uint64_t bound = 0;
    EXPECT_EQ(events.front().first, "schema");
    for (size_t i = 1; i + 1 < events.size(); ++i) {
        const auto& [name, data] = events[i];
        if (name == "rows") {
            rows += data;
            continue;
        }
        ASSERT_EQ(name, "progress");
        ++progress;
        auto json = llvm::json::parse(data);
        ASSERT_TRUE(static_cast<bool>(json)) << llvm::toString(json.takeError());
        const auto* object = json->getAsObject();
        ASSERT_TRUE(object);
        const auto time = JsonCount(*object, "window_bound");
        EXPECT_GT(time, bound);
        bound = time;
        const auto delay = object->getNumber("close_delay_ms");
        ASSERT_TRUE(delay);
        EXPECT_GT(*delay, 0.0);
    }
    EXPECT_GE(progress, 10u);
    std::vector<std::string> expected;
    for (int second = 0; second < 20; ++second) {
        expected.push_back(std::format("2026-01-01T00:00:{:02}.000000Z,2000", second));
    }
    EXPECT_EQ(SortedRows(rows), expected);
}

// A client that hangs up stops a paced stream at once, though its next rows are due only in 10 s:
// the scans wait on a wake their compute actors schedule, not on a worker.
TEST(DistributedScheduler, QueryActorStopsAPacedStreamAtOnceWhenItsClientHangsUp) {
    const auto table = TSyntheticTable::Load("[synthetic]\npartitions = 2\nrows = 100\nrate = 1\nspeed = 0.1\n"
        "time = ts\ncolumns = part partition\n", "paced").value();
    TQueryCluster cluster;
    cluster.TableResolver = [table](const std::string&) {
        return table;
    };
    ASSERT_NO_FATAL_FAILURE(cluster.Start());
    TExternalModuleCatalog catalog;
    const TCompilerFactory compilers = [&] {
        return std::make_unique<NCompiler::TQueryCompiler>(TestModuleBase(), catalog,
            [table](NQumir::NAst::TTypeFactory& types, std::string_view) -> std::expected<TOperatorPtr, NQumir::TError> {
                return NQumir::MakeIntrusive<TSourceOperator>(types, table, table->Path());
            });
    };
    TStreamedRun run("SELECT window_start, count(*) AS n "
        "FROM HOP(paced, ts, INTERVAL '1' SECOND, INTERVAL '1' SECOND) GROUP BY window_start",
        "Accept: text/event-stream\r\n");
    run.Start(cluster, cluster.Cluster.Follower.Register(std::unique_ptr<IActor>(CreateGatewayActor(
        compilers, cluster.Settings, cluster.Cluster.Compile, ProbeLog(run.Log)))));
    run.Read(cluster);
    cluster.Cluster.PumpUntil([&] {
        return std::ranges::contains(run.Log, std::string("Query: started 2 fragments"));
    });
    // The scans have read their first rows and wait for the next.
    cluster.Cluster.PumpFor(std::chrono::milliseconds(200));
    ASSERT_FALSE(run.Handled);
    ASSERT_TRUE(run.HangUp.Waiter);
    const auto hungUp = NNet::TClock::now();
    cluster.Cluster.Follower.RunOnHome([&run] {
        std::exchange(run.HangUp.Waiter, {}).resume();
    });
    cluster.Cluster.PumpUntil([&] {
        return run.Handled;
    });
    ASSERT_TRUE(run.Handled);
    ASSERT_FALSE(run.Failure);
    EXPECT_TRUE(std::ranges::contains(run.Log, std::string("Query: cancelled")));
    EXPECT_NE(run.Output.find("query cancelled"), std::string::npos) << run.Output;
    run.ExpectStopped(cluster);
    EXPECT_LT(NNet::TClock::now() - hungUp, std::chrono::seconds(2));
}

// A query that fails after its first windows went out, as a row of a closed window does with
// late = fail, ends its server-sent events with an `error` event and no last chunk. Its 9999
// windows of the first batch take more than the result sink's window, so they reach the client
// before the aggregate reads the late row.
TEST(DistributedScheduler, EventStreamOfAQueryThatFailsLateEndsWithAnErrorEvent) {
    std::vector<int64_t> first(10000);
    std::iota(first.begin(), first.end(), 0);
    std::vector<int64_t> late = {5};
    std::vector<TColumn> columns = {
        TColumn{.Data = reinterpret_cast<char*>(first.data())},
        TColumn{.Data = reinterpret_cast<char*>(late.data())},
    };
    const auto stream = std::make_shared<TMockSource>(std::vector<std::string>{"ts"}, std::vector<TRowSet>{
        TRowSet{.ColumnCount = 1, .RowCount = 10000, .Columns = &columns[0], .RefCount = 1},
        TRowSet{.ColumnCount = 1, .RowCount = 1, .Columns = &columns[1], .RefCount = 1},
    });
    stream->Stream = true;
    stream->Lateness_ = {.Late = ELateRows::Fail};

    TQueryCluster cluster;
    cluster.Settings.Transport.ChunkBytes = 4 << 10;
    cluster.Settings.Transport.WindowChunks = 2;
    cluster.TableResolver = [stream](const std::string&) {
        return stream;
    };
    cluster.FollowerComputes = false;
    ASSERT_NO_FATAL_FAILURE(cluster.Start());
    TExternalModuleCatalog catalog;
    const TCompilerFactory compilers = [&] {
        return std::make_unique<NCompiler::TQueryCompiler>(TestModuleBase(), catalog,
            [stream](NQumir::NAst::TTypeFactory& types, std::string_view) -> std::expected<TOperatorPtr, NQumir::TError> {
                return NQumir::MakeIntrusive<TSourceOperator>(types, stream, stream->Path());
            });
    };
    TStreamedRun run("SELECT window_start, count(*) AS n FROM HOP(s, ts, 1, 1) GROUP BY window_start",
        "Accept: text/event-stream\r\n");
    run.Start(cluster, cluster.Cluster.Follower.Register(std::unique_ptr<IActor>(CreateGatewayActor(
        compilers, cluster.Settings, cluster.Cluster.Compile, ProbeLog(run.Log)))));
    run.Read(cluster);
    cluster.Cluster.PumpUntil([&] {
        return run.Handled;
    });
    ASSERT_TRUE(run.Handled);
    ASSERT_FALSE(run.Failure);
    EXPECT_TRUE(run.Output.starts_with("HTTP/1.1 200 OK\r\n")) << run.Output.substr(0, 1000);
    const auto body = DecodeChunked(run.Output);
    EXPECT_FALSE(body.Ended);
    EXPECT_FALSE(run.Response.IsComplete());
    const auto events = ParseEvents(body.Data);
    ASSERT_FALSE(events.empty());
    std::string rows;
    for (size_t i = 0; i + 1 < events.size(); ++i) {
        EXPECT_TRUE(events[i].first == "schema" || events[i].first == "rows" || events[i].first == "progress")
            << events[i].first;
        if (events[i].first == "rows") {
            rows += events[i].second;
        }
    }
    EXPECT_GT(rows.size(), size_t{2 * (4 << 10)});
    EXPECT_EQ(events.back().first, "error");
    EXPECT_NE(events.back().second.find("windowed aggregate: a row of a closed window"), std::string::npos)
        << events.back().second;
    run.ExpectStopped(cluster);
}

// Past stream:max_window_groups the windowed aggregate fails the query. The first batch opens 10000
// windows of a group each, as many as the cap allows, and its watermark closes all but the last; the
// second stalls at that window with new keys. The closed windows reach the client first, then the error
// ends the plain answer, without its last chunk, and the server-sent events as an `error` event. The
// aggregate runs on the leader, so the cap crosses with its graph to the node that runs it.
TEST(DistributedScheduler, WindowGroupsPastTheCapEndTheAnswerWithTheError) {
    std::vector<int64_t> firstTimes(10000);
    std::iota(firstTimes.begin(), firstTimes.end(), 0);
    std::vector<int64_t> firstKeys(firstTimes.size(), 0);
    std::vector<int64_t> stalledTimes(10001, 9999);
    std::vector<int64_t> newKeys(stalledTimes.size());
    std::iota(newKeys.begin(), newKeys.end(), 1);
    std::vector<TColumn> first = {
        TColumn{.Data = reinterpret_cast<char*>(firstTimes.data())},
        TColumn{.Data = reinterpret_cast<char*>(firstKeys.data())},
    };
    std::vector<TColumn> stalled = {
        TColumn{.Data = reinterpret_cast<char*>(stalledTimes.data())},
        TColumn{.Data = reinterpret_cast<char*>(newKeys.data())},
    };
    for (const std::string headers : {"", "Accept: text/event-stream\r\n"}) {
        SCOPED_TRACE(headers);
        const auto stream = std::make_shared<TMockSource>(std::vector<std::string>{"ts", "k"}, std::vector<TRowSet>{
            TRowSet{.ColumnCount = 2, .RowCount = 10000, .Columns = first.data(), .RefCount = 1},
            TRowSet{.ColumnCount = 2, .RowCount = 10001, .Columns = stalled.data(), .RefCount = 1},
        });
        stream->Stream = true;
        TQueryCluster cluster;
        cluster.Settings.Transport.ChunkBytes = 4 << 10;
        cluster.Settings.Transport.WindowChunks = 2;
        cluster.Settings.Stream.MaxWindowGroups = 10000;
        cluster.TableResolver = [stream](const std::string&) {
            return stream;
        };
        cluster.FollowerComputes = false;
        ASSERT_NO_FATAL_FAILURE(cluster.Start());
        TExternalModuleCatalog catalog;
        const TCompilerFactory compilers = [&] {
            return std::make_unique<NCompiler::TQueryCompiler>(TestModuleBase(), catalog,
                [stream](NQumir::NAst::TTypeFactory& types, std::string_view)
                    -> std::expected<TOperatorPtr, NQumir::TError>
                {
                    return NQumir::MakeIntrusive<TSourceOperator>(types, stream, stream->Path());
                });
        };
        TStreamedRun run("SELECT window_start, k, count(*) AS n FROM HOP(s, ts, 1, 1) GROUP BY window_start, k",
            headers);
        run.Start(cluster, cluster.Cluster.Follower.Register(std::unique_ptr<IActor>(CreateGatewayActor(
            compilers, cluster.Settings, cluster.Cluster.Compile, ProbeLog(run.Log)))));
        run.Read(cluster);
        cluster.Cluster.PumpUntil([&] {
            return run.Handled;
        });
        ASSERT_TRUE(run.Handled);
        ASSERT_FALSE(run.Failure);
        EXPECT_TRUE(run.Output.starts_with("HTTP/1.1 200 OK\r\n")) << run.Output.substr(0, 1000);
        const auto body = DecodeChunked(run.Output);
        EXPECT_FALSE(body.Ended);
        EXPECT_FALSE(run.Response.IsComplete());
        const std::string error = "open groups exceed stream:max_window_groups (10000) at window bound W'=9999; "
            "event time stalls, the windows are too wide, or one batch spans too many windows";
        if (headers.empty()) {
            // The rows of the closed windows, more than the result sink's window, then the error.
            const auto at = body.Data.find(error);
            ASSERT_NE(at, std::string::npos) << body.Data.substr(0, 300);
            EXPECT_GT(at, size_t{2 * (4 << 10)});
        } else {
            const auto events = ParseEvents(body.Data);
            ASSERT_FALSE(events.empty());
            EXPECT_EQ(events.front().first, "schema");
            EXPECT_EQ(events.back().first, "error");
            EXPECT_NE(events.back().second.find(error), std::string::npos) << events.back().second;
        }
        run.ExpectStopped(cluster);
    }
}

// The event-stream answer starts with a `schema` event: the result row type in qumir core syntax, one
// data line that the plain qumir parser reads back, also for an empty result. The plain answer, the
// HTTP/1.0 one and EXPLAIN have none.
TEST(DistributedHttp, SchemaEventCarriesTheResultRowType) {
    TQueryCluster cluster;
    ASSERT_NO_FATAL_FAILURE(cluster.Start());
    TDecimalsCompiler compiler;
    const auto answer = [&](const std::string& sql, const std::string& headers, const char* status = "200 OK") {
        TStreamedRun run(sql, headers);
        run.Start(cluster, compiler);
        run.Read(cluster);
        cluster.Cluster.PumpUntil([&] {
            return run.Handled;
        });
        EXPECT_TRUE(run.Handled);
        EXPECT_FALSE(run.Failure);
        EXPECT_TRUE(run.Output.starts_with(std::string("HTTP/1.1 ") + status + "\r\n")) << run.Output.substr(0, 1000);
        return run.Output;
    };
    // The text reads back with the plain qumir parser and prints the same.
    const auto reprint = [](const std::string& text) {
        std::istringstream input(text);
        NQumir::NAst::NCore::TTokenStream tokens(input);
        NQumir::NAst::TTypeFactory types;
        auto parsed = NQumir::NAst::NCore::ParseType(tokens, types);
        EXPECT_TRUE(parsed.has_value()) << text;
        EXPECT_TRUE(tokens.Next().IsEof()) << text;
        return parsed ? NQumir::NAst::NCore::PrintType(*parsed) : std::string();
    };
    const auto events = [&](const std::string& output) {
        return ParseEvents(DecodeChunked(output).Data);
    };
    const std::string sse = "Accept: text/event-stream\r\n";

    const std::string wide = "SELECT id, d9, d38, s, CAST('2026-01-01T00:00:00Z' AS TIMESTAMP) AS ts, "
        "CAST(id AS BIGINT) AS n FROM t LIMIT 3";
    const auto output = answer(wide, sse);
    const auto parts = events(output);
    ASSERT_GE(parts.size(), 3u);
    EXPECT_EQ(parts[0].first, "schema");
    EXPECT_EQ(parts[0].second, R"(<struct (id i32) (d9 <named Nullable [<named DECIMAL [9 2]>]>) )"
        R"((d38 <named Nullable [<named DECIMAL [38 6]>]>) (s string) (ts <named TIMESTAMP [i64]>) (n i64)>)");
    EXPECT_EQ(reprint(parts[0].second), parts[0].second);
    EXPECT_EQ(parts[1].first, "rows");
    EXPECT_EQ(parts.back().first, "end");
    EXPECT_EQ(output.find("X-Qdb-Schema"), std::string::npos);

    // No row, and the type all the same; names that need |...|, a tab among them. The data is one line
    // with no raw control byte, so a header or an event line cannot be broken by a name.
    const auto empty = events(answer("SELECT id AS \"a\"\"b,c\\d\t\", sum(d9) AS total FROM t WHERE id < 0 GROUP BY id",
        sse));
    ASSERT_EQ(empty.size(), 2u);
    EXPECT_EQ(empty[0].first, "schema");
    EXPECT_EQ(empty[0].second, R"(<struct (|a"b,c\\d\t| i32) (total <named Nullable [<named DECIMAL [38 2]>]>)>)");
    EXPECT_EQ(reprint(empty[0].second), empty[0].second);
    EXPECT_TRUE(std::ranges::none_of(empty[0].second, [](unsigned char c) {
        return c < 0x20 || c == 0x7f;
    }));
    EXPECT_EQ(empty[1].first, "end");

    // The plain answer is as it was: no schema anywhere.
    const auto plain = answer(wide, "");
    EXPECT_EQ(plain.find("X-Qdb-Schema"), std::string::npos);
    EXPECT_EQ(plain.find("<struct"), std::string::npos);

    for (const auto& event : events(answer("EXPLAIN SELECT id FROM t", sse))) {
        EXPECT_NE(event.first, "schema");
    }

    // A column without a name has no text: the query fails at once instead of hanging.
    for (const std::string& headers : {std::string(), sse}) {
        const auto nameless = answer("SELECT id AS \"\" FROM t", headers, "400 Bad Request");
        EXPECT_NE(nameless.find("the result schema cannot be printed: cannot print an empty identifier\n"),
            std::string::npos) << nameless;
        EXPECT_EQ(nameless.find("@ Line"), std::string::npos);
    }
}

// A stream whose watermark is the last time of its batch, unchecked (TMockSource): its second batch
// brings rows of windows that its first closed, as a partition back from idle does. With late = drop
// the windowed aggregate drops their copies into closed windows and counts them as late window rows,
// apart from the late rows of the scan; a copy into a window still open is in the answer. The count
// crosses from the leader, which runs the aggregate, to the query actor on the follower, and reaches
// the CLI's in a local run.
TEST(DistributedScheduler, QueryActorCountsTheLateWindowRowsOfAWindowedAggregate) {
    std::vector<int64_t> first = {21, 24, 32, 53};
    std::vector<int64_t> second = {35, 37, 55};
    std::vector<TColumn> columns = {
        TColumn{.Data = reinterpret_cast<char*>(first.data())},
        TColumn{.Data = reinterpret_cast<char*>(second.data())},
    };
    // A new stream for each run, read from its start.
    std::shared_ptr<TMockSource> stream;
    const auto open = [&] {
        stream = std::make_shared<TMockSource>(std::vector<std::string>{"ts"}, std::vector<TRowSet>{
            TRowSet{.ColumnCount = 1, .RowCount = 4, .Columns = &columns[0], .RefCount = 1},
            TRowSet{.ColumnCount = 1, .RowCount = 3, .Columns = &columns[1], .RefCount = 1},
        });
        stream->Stream = true;
        stream->Lateness_ = {.Late = ELateRows::Drop};
    };

    TQueryCluster cluster;
    cluster.TableResolver = [&stream](const std::string&) {
        return stream;
    };
    cluster.FollowerComputes = false;
    ASSERT_NO_FATAL_FAILURE(cluster.Start());
    TExternalModuleCatalog catalog;
    const TCompilerFactory compilers = [&] {
        return std::make_unique<NCompiler::TQueryCompiler>(TestModuleBase(), catalog,
            [&stream](NQumir::NAst::TTypeFactory& types, std::string_view) -> std::expected<TOperatorPtr, NQumir::TError> {
                return NQumir::MakeIntrusive<TSourceOperator>(types, stream, stream->Path());
            });
    };
    // W 53 closes the windows that start before W', the start of the first window that holds 53.
    struct TCase {
        std::string Hop;
        std::vector<std::string> Rows;
        uint64_t WindowRows = 0;
    };
    for (const auto& [hop, rows, windowRows] : std::vector<TCase>{
             // W' 50: 35 and 37 are in window 30 alone.
             {"10, 10", {"20,2", "30,1", "50,2"}, 2},
             // W' 40: 35 and 37 are in windows 20 and 30.
             {"10, 20", {"10,2", "20,3", "30,1", "40,2", "50,2"}, 4},
             // W' 35: 35 and 37 are in windows 20, 25 and 30, closed, and in window 35, open, whose count
             // has them.
             {"5, 20", {"10,2", "15,3", "20,3", "25,1", "30,1", "35,3", "40,2", "45,2", "5,2", "50,2", "55,1"}, 6},
         }) {
        const std::string sql = "SELECT window_start, count(*) AS n FROM HOP(s, ts, " + hop + ") GROUP BY window_start";
        SCOPED_TRACE(sql);
        open();
        std::vector<std::string> log;
        const auto answer = cluster.RunAtOnce(compilers, {sql}, std::nullopt, log).front();
        ASSERT_TRUE(answer);
        ASSERT_TRUE(answer->Response) << answer->Response.error().ToString();
        EXPECT_TRUE(std::ranges::contains(log, std::string("Query: started 1 fragments")));
        EXPECT_EQ(SortedRows(*answer->Response), rows);
        ASSERT_TRUE(answer->Timing);
        EXPECT_EQ(answer->Timing->Dropped.Late, 0u);
        EXPECT_EQ(answer->Timing->Dropped.LateWindow, windowRows);

        // The CLI runs it in its process.
        open();
        TDroppedRows local;
        EXPECT_EQ(SortedRows(RunLocally(*compilers(), sql, cluster.Settings, &local)), rows);
        EXPECT_EQ(local.Late, 0u);
        EXPECT_EQ(local.LateWindow, windowRows);
    }
}

int main(int argc, char** argv) {
    ::testing::InitGoogleTest(&argc, argv);
    std::vector<std::string> overrides;
    for (int i = 1; i < argc; ++i) {
        // The only engine setting the tests read; any other would be silently ignored.
        const std::string_view arg = argv[i];
        if (!arg.starts_with("--actors:threads=")) {
            std::cerr << "Unknown argument: " << argv[i] << "\n";
            return 1;
        }
        overrides.emplace_back(argv[i] + 2);
    }
    NQdb::NUtils::TConfig config(NQdb::EngineConfigSchema());
    if (auto loaded = NQdb::LoadEngineConfig(config, {}, std::nullopt, overrides); !loaded) {
        std::cerr << loaded.error() << "\n";
        return 1;
    }
    NQdb::TEngineSettings settings;
    NQdb::ApplyEngineConfig(config, settings);
    ActorThreads = settings.ActorThreads;
    NQumir::NCodeGen::TLLVMInitializer initializer;
    return RUN_ALL_TESTS();
}
