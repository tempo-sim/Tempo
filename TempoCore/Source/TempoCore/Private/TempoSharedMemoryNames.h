// Copyright Tempo Simulation, LLC. All Rights Reserved

#pragma once

#include "CoreMinimal.h"

// Records the POSIX shared-memory names this process has yet to unlink, so that the next sim can unlink them if
// this one is killed. macOS cannot list shared-memory names, so nothing else could find them. Windows needs none
// of this: a segment there goes with the last process that has it open.
//
// The names are in a file in the per-user directory Tempo's sockets use, which this process keeps locked
// (flock) for as long as it has names in it. The system drops the lock however the process ends, so a file that
// can be locked is a dead sim's. A process id would not say that: ids are reused, and one from another
// container's namespace means nothing here.
//
// Failing to record a name only costs the cleanup, so nothing here fails the caller. Thread-safe.
class FTempoSharedMemoryNames
{
public:
	// Records Name. Call before creating the segment, so that it is never without a record. The first call also
	// removes what dead sims left.
	static void Add(const ANSICHAR* Name);

	// Forgets Name. Call once it is unlinked, or was never created.
	static void Remove(const ANSICHAR* Name);

	// Unlinks the segments that dead sims of this user left behind. Returns how many there were.
	static int32 RemoveLeftovers();
};
