#pragma once

#include <qdbd/messages.h>

namespace NNet {
namespace NActors {

template<>
size_t SerializedSize(const NQdb::NRemote::TDataChunk& message);

template<>
void SerializeTo(const NQdb::NRemote::TDataChunk& message, std::span<char> out);

// The decoded row sets point into the blob, which they share; release each with NQdb::Release.
template<>
void DeserializeFrom(NQdb::NRemote::TDataChunk& message, TBlob& blob);

} // namespace NActors
} // namespace NNet

namespace NQdb {
namespace NRemote {

// A message with Fields: coroio finds its serializer in the message's namespace and prefers it
// to its own templates, which have no constraint.
template <class T>
concept CFieldsMessage = requires(const T& message, TBinaryWriter& writer) { message.Fields(writer); };

template <CFieldsMessage T>
size_t SerializedSize(const T& message)
{
    return BinarySize(message);
}

template <CFieldsMessage T>
void SerializeTo(const T& message, std::span<char> out)
{
    WriteBinary(message, out);
}

template <CFieldsMessage T>
void DeserializeFrom(T& message, NNet::NActors::TBlob& blob)
{
    message = ReadBinary<T>({static_cast<const char*>(blob.Data.get()), blob.Size}, "distributed message");
}

// The bytes of a row set's part of a chunk, as the serializer counts them:
// selected rows only. The row set must match the layouts; the serializer, not
// this, checks it.
size_t RowSetWireSize(const TRowSet& rowSet, std::span<const TValueLayout> layouts);

} // namespace NRemote
} // namespace NQdb
