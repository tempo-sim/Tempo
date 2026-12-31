// Copyright Tempo Simulation, LLC. All Rights Reserved

#include "TempoSharedMemoryNames.h"

#if PLATFORM_LINUX || PLATFORM_MAC

#include "TempoCore.h"
#include "TempoServerEndpoint.h"

#include <cerrno>
#include <cstring>
#include <dirent.h>
#include <fcntl.h>
#include <mutex>
#include <string>
#include <sys/file.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>
#include <vector>

namespace TempoSharedMemoryNames
{
	// A file is a row of these, each a NUL-padded name or all zeros.
	constexpr size_t RecordSize = 32;
	constexpr const char* FilePrefix = "shm-";
	// Only names with the prefix TempoSharedMemory.cpp gives its segments are ever unlinked.
	constexpr const char* SegmentPrefix = "/tempo.";

	struct FState
	{
		std::mutex Mutex;
		bool bRemovedLeftovers = false;
		bool bWarned = false;
		int Fd = -1;
		std::string Path;
		// What each of the file's records holds. Empty where it is free.
		std::vector<std::string> Records;
	};

	// Never destroyed, since a stream may outlive this module's statics at exit.
	FState& GetState()
	{
		static FState* const State = new FState();
		return *State;
	}

	std::string GetDirectory()
	{
		return std::string(TCHAR_TO_UTF8(*TempoServerEndpoint::GetDefaultSocketDirectory()));
	}

	// Whether Path is a directory of this user's: /tmp is everyone's, so another user could have made it.
	bool IsOwnDirectory(const std::string& Path)
	{
		struct stat Info;
		return lstat(Path.c_str(), &Info) == 0 && S_ISDIR(Info.st_mode) && Info.st_uid == getuid();
	}

	// Whether the file open as Fd is a regular one of this user's that still has its name.
	bool IsOwnFile(int Fd)
	{
		struct stat Info;
		return fstat(Fd, &Info) == 0 && S_ISREG(Info.st_mode) && Info.st_uid == getuid() && Info.st_nlink > 0;
	}

	// Creates and locks this process's file. Leaves Fd at -1 if it can't.
	void OpenFile(FState& State)
	{
		const std::string Directory = GetDirectory();
		FString Error;
		if (!TempoServerEndpoint::EnsureSocketDirectory(FString(UTF8_TO_TCHAR((Directory + "/shm").c_str())), Error)
			|| !IsOwnDirectory(Directory))
		{
			return;
		}
		for (int Attempt = 0; Attempt < 16; ++Attempt)
		{
			const std::string Path = Directory + "/" + FilePrefix + std::to_string(getpid()) + "-" + std::to_string(Attempt);
			// Not inherited by a child process, which would hold the lock after this one died.
			const int Fd = open(Path.c_str(), O_CREAT | O_EXCL | O_RDWR | O_CLOEXEC | O_NOFOLLOW, S_IRUSR | S_IWUSR);
			if (Fd < 0)
			{
				if (errno == EEXIST)
				{
					continue;
				}
				return;
			}
			// Another sim looking for leftovers can lock the file, and remove it, before this does.
			if (flock(Fd, LOCK_EX | LOCK_NB) == 0 && IsOwnFile(Fd))
			{
				State.Fd = Fd;
				State.Path = Path;
				return;
			}
			close(Fd);
		}
	}

	bool WriteRecord(const FState& State, size_t Index, const std::string& Name)
	{
		char Record[RecordSize] = {};
		std::memcpy(Record, Name.data(), Name.size());
		return pwrite(State.Fd, Record, RecordSize, static_cast<off_t>(Index * RecordSize)) == static_cast<ssize_t>(RecordSize);
	}

	int32 RemoveLeftoverSegments()
	{
		const std::string Directory = GetDirectory();
		DIR* const Listing = IsOwnDirectory(Directory) ? opendir(Directory.c_str()) : nullptr;
		if (!Listing)
		{
			return 0;
		}
		int32 NumRemoved = 0;
		while (const dirent* const Entry = readdir(Listing))
		{
			if (std::strncmp(Entry->d_name, FilePrefix, std::strlen(FilePrefix)) != 0)
			{
				continue;
			}
			const std::string Path = Directory + "/" + Entry->d_name;
			const int Fd = open(Path.c_str(), O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK);
			if (Fd < 0)
			{
				continue;
			}
			// A live sim's is locked, this process's own included.
			if (IsOwnFile(Fd) && flock(Fd, LOCK_EX | LOCK_NB) == 0 && IsOwnFile(Fd))
			{
				char Record[RecordSize];
				while (read(Fd, Record, RecordSize) == static_cast<ssize_t>(RecordSize))
				{
					if (Record[RecordSize - 1] == '\0' && std::strncmp(Record, SegmentPrefix, std::strlen(SegmentPrefix)) == 0
						&& shm_unlink(Record) == 0)
					{
						++NumRemoved;
					}
				}
				unlink(Path.c_str());
			}
			close(Fd);
		}
		closedir(Listing);
		if (NumRemoved > 0)
		{
			UE_LOG(LogTempoCore, Log, TEXT("Removed %d shared-memory segment(s) left behind by a sim that was killed."), NumRemoved);
		}
		return NumRemoved;
	}
}

void FTempoSharedMemoryNames::Add(const ANSICHAR* Name)
{
	using namespace TempoSharedMemoryNames;
	FState& State = GetState();
	const std::lock_guard<std::mutex> Lock(State.Mutex);
	if (!State.bRemovedLeftovers)
	{
		State.bRemovedLeftovers = true;
		RemoveLeftoverSegments();
	}
	if (State.Fd < 0)
	{
		OpenFile(State);
	}
	const std::string Added(Name);
	size_t Index = 0;
	while (Index < State.Records.size() && !State.Records[Index].empty())
	{
		++Index;
	}
	if (State.Fd >= 0 && Added.size() < RecordSize && WriteRecord(State, Index, Added))
	{
		State.Records.resize(FMath::Max(State.Records.size(), Index + 1));
		State.Records[Index] = Added;
	}
	else if (!State.bWarned)
	{
		State.bWarned = true;
		UE_LOG(LogTempoCore, Log, TEXT("Could not record shared-memory names in %hs. If this sim is killed, a segment may be left behind."),
			GetDirectory().c_str());
	}
}

void FTempoSharedMemoryNames::Remove(const ANSICHAR* Name)
{
	using namespace TempoSharedMemoryNames;
	FState& State = GetState();
	const std::lock_guard<std::mutex> Lock(State.Mutex);
	bool bAnyLeft = false;
	for (size_t Index = 0; Index < State.Records.size(); ++Index)
	{
		if (State.Records[Index] == Name)
		{
			WriteRecord(State, Index, std::string());
			State.Records[Index].clear();
		}
		bAnyLeft = bAnyLeft || !State.Records[Index].empty();
	}
	// Names are short-lived, so a sim that exits normally leaves no file.
	if (!bAnyLeft && State.Fd >= 0)
	{
		unlink(State.Path.c_str());
		close(State.Fd);
		State.Fd = -1;
		State.Records.clear();
	}
}

int32 FTempoSharedMemoryNames::RemoveLeftovers()
{
	const std::lock_guard<std::mutex> Lock(TempoSharedMemoryNames::GetState().Mutex);
	return TempoSharedMemoryNames::RemoveLeftoverSegments();
}

#else

void FTempoSharedMemoryNames::Add(const ANSICHAR* Name) {}
void FTempoSharedMemoryNames::Remove(const ANSICHAR* Name) {}
int32 FTempoSharedMemoryNames::RemoveLeftovers() { return 0; }

#endif
