// Copyright Tempo Simulation, LLC. All Rights Reserved

#pragma once

#include "CoreMinimal.h"

#include <atomic>
#include <string>

namespace google::protobuf_tempo
{
	class Descriptor;
	class FieldDescriptor;
	class Message;
}

namespace grpc
{
	class ServerContext;
}

// The shared-memory side channel of one server stream, for a client on the same machine.
//
// A client asks for it with the request metadata `tempo-shm: 1`. The server answers in the initial metadata
// with the stream's first segment (see Announce), and sends every message inline until the client has mapped
// that segment and marked it attached; a client that cannot map it keeps receiving inline payloads, so
// nothing is lost. From then on, each top-level singular `bytes` field of at least
// Tempo.SharedMemory.MinBytes is copied into a slot of a ring in a shared-memory segment, and the message on
// the wire carries a fixed-size reference in that field instead. Every message still travels on the gRPC stream, in order and under gRPC's flow control; only
// the large payloads move. When no slot is free the message goes inline, as it would without shared
// memory, so a slow client never blocks the server.
//
// Layout, all little-endian. A segment:
//
//   header (128 bytes)
//     0  magic          u64  "TEMPOSHM"
//     8  version        u32  1
//     12 slot count     u32
//     16 slot size      u64
//     24 attached       u32  the client sets it to 1 once it has mapped the segment
//     28 (reserved)     u32
//     32 data offset    u64  where slot 0 starts
//     40 next state     u32  0 none, 1 the server has made the segment named below to replace this one, 2 the
//                            client could not map it
//     44 (reserved)     u32
//     48 next size      u64  the next segment's size
//     56 next name      32 bytes, NUL-padded
//   slot table, from 128: per slot, 16 bytes
//     0  state          u32  0 free, 1 written (the server sets 1, the client sets 0 once it has read it)
//     4  (reserved)     u32
//     8  sequence       u64  of the message the slot holds
//   slots, from the data offset: slot count x slot size bytes
//
// A reference, in place of a field's payload (RefSize bytes):
//
//     0  magic          u64  "TEMPOREF"
//     8  version        u32  1
//     12 slot           u32
//     16 sequence       u64  must match the slot's
//     24 offset         u64  of the payload, from the start of the segment
//     32 length         u64  of the payload
//     40 segment size   u64  the whole segment's
//     48 segment name   32 bytes, NUL-padded, as shm_open takes it (with a leading '/')
//
// All the references in one message point into the same slot, which the client frees once it has
// restored every field.
//
// A message too large for the ring's slots makes the server prepare a new, larger segment and name it in
// the current one's header, which the client reads after each message. Until the client has mapped it and
// marked it attached, messages that fit the current segment go on using it and larger ones go inline; from
// then on every message uses the new one. So a reference only ever names a segment the client has mapped.
// The client keeps the old one until the first reference to the new, since messages sent before the move
// may still be on their way. If the client can't map the new segment, or the server can't make it, messages
// that need one that large go inline for the rest of the stream.
//
// The server unlinks a segment's name with the first message after the client has attached, so nothing is left
// behind if either process dies after that. If the sim is killed before it, the next sim this user runs unlinks
// the name (FTempoSharedMemoryNames) when it makes its first segment.
class TEMPOCORE_API FTempoSharedMemoryStream
{
public:
	static constexpr int32 RefSize = 80;

	// Whether the client of this call asked for shared memory and can have it: it sent `tempo-shm: 1`, is
	// on this machine (a Unix domain socket or a loopback address), and Tempo.SharedMemory is on.
	static bool IsRequested(const grpc::ServerContext& Context);

	// The channel for a stream of Descriptor's messages, or null if they have no top-level bytes field or
	// this platform has no shared memory.
	static TUniquePtr<FTempoSharedMemoryStream> Create(const google::protobuf_tempo::Descriptor* Descriptor);

	~FTempoSharedMemoryStream();

	// Sets Envelope to Response with each large bytes field moved into a free slot and replaced by its
	// reference. Returns false, leaving Envelope unspecified, if Response should go inline: it has no
	// large field, no slot is free, or the client has no segment it fits in.
	bool Encode(const google::protobuf_tempo::Message& Response, google::protobuf_tempo::Message& Envelope);

	// Names the stream's first segment, which the first Encode made, in the call's initial metadata
	// (`tempo-shm-segment`, the name; `tempo-shm-size`, its size in bytes). Called once, after the first
	// Encode and before the first write; later calls do nothing.
	void Announce(grpc::ServerContext& Context);

	// The segment Announce names: the one the first Encode made, until the client has attached.
	bool GetFirstSegment(std::string& Name, uint64& Size) const;

	// Unlinks the segments that this user's killed sims left behind, and returns how many there were. The first
	// segment a process makes does this too. Always 0 on Windows, where none can be left.
	static int32 RemoveLeftoverSegments();

	// Releases every segment. Encode returns false from here on.
	void Close();

#if WITH_DEV_AUTOMATION_TESTS
	// Makes this many of the next segments fail to be made, as they do when the system is out of shared memory.
	static std::atomic<int32> NumSegmentsToFail;
#endif

private:
	struct FSegment;

	FTempoSharedMemoryStream(TArray<const google::protobuf_tempo::FieldDescriptor*>&& BytesFieldsIn,
		TMap<const google::protobuf_tempo::FieldDescriptor*, int32>&& CppTypesIn, const FString& MessageNameIn);

	// Makes a segment whose slots hold SlotSize bytes, or returns null if it can't or already failed to.
	TUniquePtr<FSegment> MakeSegment(uint64 SlotSize);
	// Acts on what the client has done since the last message: attached to a segment, or failed to.
	void UpdateSegments();

	// The response type's top-level singular bytes fields.
	const TArray<const google::protobuf_tempo::FieldDescriptor*> BytesFields;
	// Every top-level field's FieldDescriptor::CppType.
	const TMap<const google::protobuf_tempo::FieldDescriptor*, int32> CppTypes;

	// The full name of the response type, for the log.
	const FString MessageName;

	TUniquePtr<FSegment> Current;
	// The larger segment Current's header names, until the client has attached to it.
	TUniquePtr<FSegment> Next;
	bool bAnnounced = false;
	// Whether the client has mapped this stream's first segment. Until it has, every message goes inline.
	bool bClientAttached = false;
	uint64 NextSequence = 1;
	uint32 NextSlot = 0;
	// The smallest slot size a segment could not be made, or mapped by the client, for. Not tried again on
	// this stream: each attempt costs system calls and a warning, and there would be one per message.
	uint64 FailedSlotSize = MAX_uint64;
	bool bClosed = false;
};
