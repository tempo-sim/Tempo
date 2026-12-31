// Copyright Tempo Simulation, LLC. All Rights Reserved

#include "TempoServer.h"
#include "TempoServerEndpoint.h"
#include "TempoSharedMemory.h"

#include "TempoSensors/Lidar.pb.h"

#include "HAL/IConsoleManager.h"
#include "Misc/AutomationTest.h"
#include "Misc/ScopeExit.h"

// The server half of the shared-memory transport (TempoSharedMemory.h), read back here the way a client
// reads it. No RHI; run via Scripts/Test.sh Tempo.Sensors.SharedMemory.

#if WITH_DEV_AUTOMATION_TESTS && (PLATFORM_LINUX || PLATFORM_MAC || PLATFORM_WINDOWS)

#if PLATFORM_WINDOWS
#include "Windows/AllowWindowsPlatformTypes.h"
#include "Windows/WindowsHWrapper.h"
#include "Windows/HideWindowsPlatformTypes.h"
#else
#include <fcntl.h>
#include <sys/file.h>
#include <sys/mman.h>
#include <unistd.h>
#endif

namespace
{
	constexpr EAutomationTestFlags TempoSharedMemoryTestFlags =
		EAutomationTestFlags::EditorContext | EAutomationTestFlags::ClientContext | EAutomationTestFlags::EngineFilter;

	template <typename T>
	T Read(const uint8* Base, uint64 Offset)
	{
		T Value;
		FMemory::Memcpy(&Value, Base + Offset, sizeof(T));
		return Value;
	}

	struct FRef
	{
		uint32 Slot = 0;
		uint64 Sequence = 0;
		uint64 Offset = 0;
		uint64 Length = 0;
		uint64 SegmentSize = 0;
		FString Name;
	};

	bool ParseRef(const std::string& Field, FRef& Ref)
	{
		if (Field.size() != FTempoSharedMemoryStream::RefSize || Field.compare(0, 8, "TEMPOREF") != 0)
		{
			return false;
		}
		const uint8* Data = reinterpret_cast<const uint8*>(Field.data());
		Ref.Slot = Read<uint32>(Data, 12);
		Ref.Sequence = Read<uint64>(Data, 16);
		Ref.Offset = Read<uint64>(Data, 24);
		Ref.Length = Read<uint64>(Data, 32);
		Ref.SegmentSize = Read<uint64>(Data, 40);
		Ref.Name = FString(UTF8_TO_TCHAR(reinterpret_cast<const char*>(Data + 48)));
		return true;
	}

	// Maps the segment of this name as a client does, keeping only the mapping. Null if no segment has it.
	uint8* MapSegment(const std::string& Name, uint64 SegmentSize)
	{
#if PLATFORM_WINDOWS
		void* const Mapping = ::OpenFileMappingA(FILE_MAP_ALL_ACCESS, 0, Name.c_str());
		if (!Mapping)
		{
			return nullptr;
		}
		void* Mapped = ::MapViewOfFile(Mapping, FILE_MAP_ALL_ACCESS, 0, 0, static_cast<SIZE_T>(SegmentSize));
		::CloseHandle(Mapping);
		return static_cast<uint8*>(Mapped);
#else
		const int Fd = shm_open(Name.c_str(), O_RDWR, 0);
		if (Fd < 0)
		{
			return nullptr;
		}
		void* Mapped = mmap(nullptr, SegmentSize, PROT_READ | PROT_WRITE, MAP_SHARED, Fd, 0);
		close(Fd);
		return Mapped == MAP_FAILED ? nullptr : static_cast<uint8*>(Mapped);
#endif
	}

	void UnmapSegment(uint8* Base, uint64 SegmentSize)
	{
#if PLATFORM_WINDOWS
		::UnmapViewOfFile(Base);
#else
		munmap(Base, SegmentSize);
#endif
	}

	// Whether a client could still open a segment by this name.
	bool SegmentNameExists(const FString& Name)
	{
#if PLATFORM_WINDOWS
		void* const Mapping = ::OpenFileMappingA(FILE_MAP_READ, 0, TCHAR_TO_UTF8(*Name));
		if (!Mapping)
		{
			return false;
		}
		::CloseHandle(Mapping);
		return true;
#else
		const int Fd = shm_open(TCHAR_TO_UTF8(*Name), O_RDWR, 0);
		if (Fd < 0)
		{
			return false;
		}
		close(Fd);
		return true;
#endif
	}

	// A client's mapping of one segment.
	struct FClientMapping
	{
		uint8* Base = nullptr;
		uint64 Size = 0;

		FClientMapping(const std::string& Name, uint64 SegmentSize)
		{
			Base = MapSegment(Name, SegmentSize);
			if (Base)
			{
				Size = SegmentSize;
				FPlatformAtomics::AtomicStore(reinterpret_cast<volatile int32*>(Base + 24), 1);
			}
		}

		~FClientMapping()
		{
			if (Base)
			{
				UnmapSegment(Base, Size);
			}
		}

		std::string Payload(const FRef& Ref) const
		{
			return std::string(reinterpret_cast<const char*>(Base + Ref.Offset), Ref.Length);
		}

		int32 SlotState(uint32 Slot) const
		{
			return FPlatformAtomics::AtomicRead(reinterpret_cast<volatile const int32*>(Base + 128 + Slot * 16));
		}

		uint64 SlotSequence(uint32 Slot) const
		{
			return Read<uint64>(Base, 128 + Slot * 16 + 8);
		}

		void Free(uint32 Slot) const
		{
			FPlatformAtomics::AtomicStore(reinterpret_cast<volatile int32*>(Base + 128 + Slot * 16), 0);
		}

		// The segment this one's header names to replace it, mapped and marked attached. Null if it names none.
		TUniquePtr<FClientMapping> AttachNext(FString& Name) const
		{
			if (Read<uint32>(Base, 40) != 1)
			{
				return nullptr;
			}
			const std::string NextName(reinterpret_cast<const char*>(Base + 56));
			Name = FString(UTF8_TO_TCHAR(NextName.c_str()));
			return MakeUnique<FClientMapping>(NextName, Read<uint64>(Base, 48));
		}

		// Says, as a client does, that the segment this one's header names could not be mapped.
		void RefuseNext() const
		{
			FPlatformAtomics::AtomicStore(reinterpret_cast<volatile int32*>(Base + 40), 2);
		}
	};

	// The client's half of the handshake: the first message goes inline, and the client maps the segment
	// the stream announced with it.
	TUniquePtr<FClientMapping> Handshake(FAutomationTestBase& Test, FTempoSharedMemoryStream& Stream, const google::protobuf_tempo::Message& First)
	{
		TUniquePtr<google::protobuf_tempo::Message> Envelope(First.New());
		Test.TestFalse(TEXT("the first message goes inline"), Stream.Encode(First, *Envelope));
		std::string Name;
		uint64 Size = 0;
		if (!Test.TestTrue(TEXT("the first message makes a segment to announce"), Stream.GetFirstSegment(Name, Size)))
		{
			return nullptr;
		}
		Test.TestFalse(TEXT("and still goes inline before the client attaches"), Stream.Encode(First, *Envelope));
		TUniquePtr<FClientMapping> Mapping = MakeUnique<FClientMapping>(Name, Size);
		Test.TestNotNull(TEXT("the client maps the announced segment"), Mapping->Base);
		return Mapping;
	}

	TempoSensors::LidarScanSegment MakeScan(int32 Returns, uint8 Fill)
	{
		TempoSensors::LidarScanSegment Scan;
		Scan.mutable_header()->set_sequence_id(42);
		Scan.mutable_header()->set_sensor("Lidar");
		Scan.set_vertical_beams(Returns / 64);
		Scan.set_horizontal_beams(64);
		Scan.mutable_azimuth_range_rad()->set_min(-1.f);
		Scan.set_return_mode(TempoSensors::LRM_DUAL);
		Scan.set_distances_m(std::string(Returns * 4, static_cast<char>(Fill)));
		Scan.set_intensities(std::string(Returns * 4, static_cast<char>(Fill + 1)));
		Scan.set_reflectivities(std::string(16, static_cast<char>(Fill + 2))); // Small: stays inline.
		return Scan;
	}
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FTempoSharedMemoryRoundTripTest, "Tempo.Sensors.SharedMemory.RoundTrip", TempoSharedMemoryTestFlags)
bool FTempoSharedMemoryRoundTripTest::RunTest(const FString& Parameters)
{
	TUniquePtr<FTempoSharedMemoryStream> Stream = FTempoSharedMemoryStream::Create(TempoSensors::LidarScanSegment::descriptor());
	if (!TestNotNull(TEXT("a lidar stream has a shared-memory channel"), Stream.Get()))
	{
		return false;
	}
	const TempoSensors::LidarScanSegment Scan = MakeScan(64 * 1024, 7);
	const TUniquePtr<FClientMapping> Attached = Handshake(*this, *Stream, Scan);
	TempoSensors::LidarScanSegment Envelope;
	if (!TestTrue(TEXT("once attached, the scan is encoded"), Stream->Encode(Scan, Envelope)))
	{
		return false;
	}

	FRef Distances, Intensities;
	TestTrue(TEXT("distances are a reference"), ParseRef(Envelope.distances_m(), Distances));
	TestTrue(TEXT("intensities are a reference"), ParseRef(Envelope.intensities(), Intensities));
	TestEqual(TEXT("both share a slot"), Distances.Slot, Intensities.Slot);
	TestEqual(TEXT("a small field stays inline"), Envelope.reflectivities(), Scan.reflectivities());

	// The client's mapping from the handshake: once it attached, the server unlinked the name.
	if (!Attached || !Attached->Base)
	{
		return false;
	}
	const FClientMapping& Mapping = *Attached;
	TestEqual(TEXT("the slot is written"), Mapping.SlotState(Distances.Slot), 1);
	TestEqual(TEXT("the slot holds this message"), Mapping.SlotSequence(Distances.Slot), Distances.Sequence);

	TempoSensors::LidarScanSegment Restored = Envelope;
	Restored.set_distances_m(Mapping.Payload(Distances));
	Restored.set_intensities(Mapping.Payload(Intensities));
	TestTrue(TEXT("the restored message is the original"), Restored.SerializeAsString() == Scan.SerializeAsString());
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FTempoSharedMemoryRingFullTest, "Tempo.Sensors.SharedMemory.RingFullGoesInline", TempoSharedMemoryTestFlags)
bool FTempoSharedMemoryRingFullTest::RunTest(const FString& Parameters)
{
	IConsoleVariable* Slots = IConsoleManager::Get().FindConsoleVariable(TEXT("Tempo.SharedMemory.Slots"));
	const int32 PreviousSlots = Slots->GetInt();
	Slots->Set(2, ECVF_SetByCode);
	ON_SCOPE_EXIT { Slots->Set(PreviousSlots, ECVF_SetByCode); };

	TUniquePtr<FTempoSharedMemoryStream> Stream = FTempoSharedMemoryStream::Create(TempoSensors::LidarScanSegment::descriptor());
	const TempoSensors::LidarScanSegment Scan = MakeScan(64 * 1024, 1);
	const TUniquePtr<FClientMapping> Attached = Handshake(*this, *Stream, Scan);
	TempoSensors::LidarScanSegment First, Second, Third;
	TestTrue(TEXT("the first message takes a slot"), Stream->Encode(Scan, First));
	TestTrue(TEXT("the second takes the other"), Stream->Encode(Scan, Second));
	TestFalse(TEXT("with no slot free, the third goes inline"), Stream->Encode(Scan, Third));

	FRef Ref;
	if (!Attached || !Attached->Base || !TestTrue(TEXT("the first is a reference"), ParseRef(First.distances_m(), Ref)))
	{
		return false;
	}
	Attached->Free(Ref.Slot);
	TestTrue(TEXT("once the client frees one, the next takes it"), Stream->Encode(Scan, Third));
	FRef ThirdRef;
	ParseRef(Third.distances_m(), ThirdRef);
	TestEqual(TEXT("in the slot freed"), ThirdRef.Slot, Ref.Slot);
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FTempoSharedMemoryResizeTest, "Tempo.Sensors.SharedMemory.LargerMessageMovesSegment", TempoSharedMemoryTestFlags)
bool FTempoSharedMemoryResizeTest::RunTest(const FString& Parameters)
{
	TUniquePtr<FTempoSharedMemoryStream> Stream = FTempoSharedMemoryStream::Create(TempoSensors::LidarScanSegment::descriptor());
	const TempoSensors::LidarScanSegment SmallScan = MakeScan(64 * 1024, 1);
	const TUniquePtr<FClientMapping> Attached = Handshake(*this, *Stream, SmallScan);
	std::string FirstName;
	uint64 FirstSize;
	TestFalse(TEXT("once the client attaches, the segment is no longer announced"), Stream->GetFirstSegment(FirstName, FirstSize));

	if (!Attached || !Attached->Base)
	{
		return false;
	}

	TempoSensors::LidarScanSegment Small, Large, Between;
	TestTrue(TEXT("a small scan is encoded"), Stream->Encode(SmallScan, Small));
	const TempoSensors::LidarScanSegment LargeScan = MakeScan(256 * 1024, 2);
	TestFalse(TEXT("a larger one goes inline until the client has the new segment"), Stream->Encode(LargeScan, Large));
	TestTrue(TEXT("while one that fits still uses the old"), Stream->Encode(SmallScan, Between));

	FString LargeName;
	const TUniquePtr<FClientMapping> LargeMapping = Attached->AttachNext(LargeName);
	if (!TestNotNull(TEXT("the old segment names the new one"), LargeMapping.Get()) || !TestNotNull(TEXT("which can be mapped"), LargeMapping->Base))
	{
		return false;
	}
	TestTrue(TEXT("once attached, the larger one is encoded"), Stream->Encode(LargeScan, Large));

	FRef SmallRef, BetweenRef, LargeRef;
	ParseRef(Small.distances_m(), SmallRef);
	ParseRef(Between.distances_m(), BetweenRef);
	ParseRef(Large.distances_m(), LargeRef);
	TestEqual(TEXT("the small ones are in the old segment"), BetweenRef.Name, SmallRef.Name);
	TestEqual(TEXT("the larger one is in the new"), LargeRef.Name, LargeName);
	TestTrue(TEXT("which holds its payload"), LargeMapping->Payload(LargeRef) == LargeScan.distances_m());
	TestTrue(TEXT("the client can still read what was sent before the move"), Attached->Payload(BetweenRef) == SmallScan.distances_m());
	TestFalse(TEXT("the old segment's name is gone"), SegmentNameExists(SmallRef.Name));
	TestFalse(TEXT("and the new one's"), SegmentNameExists(LargeRef.Name));
	Stream->Close();
	TempoSensors::LidarScanSegment AfterClose;
	TestFalse(TEXT("a closed stream goes inline"), Stream->Encode(LargeScan, AfterClose));
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FTempoSharedMemoryResizeFailureTest, "Tempo.Sensors.SharedMemory.FailedResizeIsNotRetried", TempoSharedMemoryTestFlags)
bool FTempoSharedMemoryResizeFailureTest::RunTest(const FString& Parameters)
{
	ON_SCOPE_EXIT { FTempoSharedMemoryStream::NumSegmentsToFail = 0; };

	TUniquePtr<FTempoSharedMemoryStream> Stream = FTempoSharedMemoryStream::Create(TempoSensors::LidarScanSegment::descriptor());
	const TempoSensors::LidarScanSegment SmallScan = MakeScan(64 * 1024, 1);
	const TempoSensors::LidarScanSegment MediumScan = MakeScan(128 * 1024, 2);
	const TempoSensors::LidarScanSegment LargeScan = MakeScan(256 * 1024, 3);
	const TUniquePtr<FClientMapping> Attached = Handshake(*this, *Stream, SmallScan);

	TempoSensors::LidarScanSegment Envelope;
	FTempoSharedMemoryStream::NumSegmentsToFail = 1;
	TestFalse(TEXT("a larger scan goes inline when its segment can't be made"), Stream->Encode(LargeScan, Envelope));
	TestEqual(TEXT("making the segment was tried"), FTempoSharedMemoryStream::NumSegmentsToFail.load(), 0);
	// A segment could be made now, so going inline means it was not tried.
	TestFalse(TEXT("the next one goes inline without trying again"), Stream->Encode(LargeScan, Envelope));

	if (!Attached || !Attached->Base)
	{
		return false;
	}

	TestTrue(TEXT("a scan that fits the current segment still uses it"), Stream->Encode(SmallScan, Envelope));
	TestFalse(TEXT("a segment smaller than the one that failed is still tried"), Stream->Encode(MediumScan, Envelope));
	FString Name;
	const TUniquePtr<FClientMapping> Medium = Attached->AttachNext(Name);
	TestNotNull(TEXT("and announced"), Medium.Get());
	TestTrue(TEXT("and used"), Stream->Encode(MediumScan, Envelope));
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FTempoSharedMemoryResizeRefusedTest, "Tempo.Sensors.SharedMemory.ResizeTheClientCannotMap", TempoSharedMemoryTestFlags)
bool FTempoSharedMemoryResizeRefusedTest::RunTest(const FString& Parameters)
{
	TUniquePtr<FTempoSharedMemoryStream> Stream = FTempoSharedMemoryStream::Create(TempoSensors::LidarScanSegment::descriptor());
	const TempoSensors::LidarScanSegment SmallScan = MakeScan(64 * 1024, 1);
	const TempoSensors::LidarScanSegment LargeScan = MakeScan(256 * 1024, 2);
	const TUniquePtr<FClientMapping> Attached = Handshake(*this, *Stream, SmallScan);
	if (!Attached || !Attached->Base)
	{
		return false;
	}

	TempoSensors::LidarScanSegment Envelope;
	TestFalse(TEXT("a larger scan goes inline"), Stream->Encode(LargeScan, Envelope));
	const FString Refused(UTF8_TO_TCHAR(reinterpret_cast<const char*>(Attached->Base + 56)));
	TestTrue(TEXT("a segment is there for it"), SegmentNameExists(Refused));
	Attached->RefuseNext();
	AddExpectedError(TEXT("could not map a larger shared-memory segment"));
	TestFalse(TEXT("and still does once the client could not map it"), Stream->Encode(LargeScan, Envelope));
	TestFalse(TEXT("and that segment is gone"), SegmentNameExists(Refused));
	TestEqual(TEXT("and no other is made"), Read<uint32>(Attached->Base, 40), 2u);
	TestTrue(TEXT("a scan that fits the first segment still uses it"), Stream->Encode(SmallScan, Envelope));
	return true;
}

#if !PLATFORM_WINDOWS
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FTempoSharedMemoryLeftoversTest, "Tempo.Sensors.SharedMemory.KilledSimsSegmentsAreRemoved", TempoSharedMemoryTestFlags)
bool FTempoSharedMemoryLeftoversTest::RunTest(const FString& Parameters)
{
	// This process's own segment, not yet attached to. Making it also makes the directory the files below go in.
	const TUniquePtr<FTempoSharedMemoryStream> Stream = FTempoSharedMemoryStream::Create(TempoSensors::LidarScanSegment::descriptor());
	TempoSensors::LidarScanSegment Envelope;
	Stream->Encode(MakeScan(64 * 1024, 1), Envelope);
	std::string OwnName;
	uint64 OwnSize = 0;
	Stream->GetFirstSegment(OwnName, OwnSize);

	// What a sim leaves: a file of the names it had not unlinked, 32 bytes each, locked for as long as it runs.
	const std::string Directory(TCHAR_TO_UTF8(*TempoServerEndpoint::GetDefaultSocketDirectory()));
	const std::string Id = std::to_string(getpid());
	const auto MakeSim = [&](const std::string& File, std::initializer_list<std::string> Names) -> int
	{
		const int Fd = open(File.c_str(), O_CREAT | O_EXCL | O_RDWR | O_CLOEXEC, S_IRUSR | S_IWUSR);
		flock(Fd, LOCK_EX | LOCK_NB);
		for (const std::string& Name : Names)
		{
			close(shm_open(Name.c_str(), O_CREAT | O_RDWR, S_IRUSR | S_IWUSR));
			char Record[32] = {};
			FMemory::Memcpy(Record, Name.data(), Name.size());
			TestEqual(TEXT("a name is recorded"), static_cast<int32>(write(Fd, Record, sizeof(Record))), 32);
		}
		return Fd;
	};
	const auto Exists = [](const std::string& Name) { return SegmentNameExists(FString(UTF8_TO_TCHAR(Name.c_str()))); };

	const std::string LiveName = "/tempo.live." + Id, DeadName = "/tempo.dead." + Id, OtherName = "/other." + Id;
	const std::string LiveFile = Directory + "/shm-live-" + Id, DeadFile = Directory + "/shm-dead-" + Id;
	const int LiveFd = MakeSim(LiveFile, {LiveName});
	const int DeadFd = MakeSim(DeadFile, {DeadName, OtherName});
	ON_SCOPE_EXIT
	{
		close(LiveFd);
		unlink(LiveFile.c_str());
		unlink(DeadFile.c_str());
		shm_unlink(LiveName.c_str());
		shm_unlink(DeadName.c_str());
		shm_unlink(OtherName.c_str());
	};
	FTempoSharedMemoryStream::RemoveLeftoverSegments();
	TestTrue(TEXT("a segment is kept while its sim runs"), Exists(DeadName));

	close(DeadFd); // As the system does when it dies.
	FTempoSharedMemoryStream::RemoveLeftoverSegments();
	TestFalse(TEXT("a dead sim's segment is removed"), Exists(DeadName));
	TestTrue(TEXT("and its file"), access(DeadFile.c_str(), F_OK) != 0);
	TestTrue(TEXT("but nothing that isn't Tempo's"), Exists(OtherName));
	TestTrue(TEXT("a running sim's segment is kept"), Exists(LiveName));
	TestTrue(TEXT("and this one's"), Exists(OwnName));
	return true;
}
#endif

#endif
