// Copyright Tempo Simulation, LLC. All Rights Reserved

#include "TempoLidarRequests.h"

#include "Misc/AutomationTest.h"

// Pure unit tests for which scan may answer a lidar's request. No RHI; run via
// Scripts/Test.sh Tempo.Sensors.LidarRequests.

#if WITH_DEV_AUTOMATION_TESTS

namespace
{
	constexpr EAutomationTestFlags TempoLidarRequestsTestFlags =
		EAutomationTestFlags::EditorContext | EAutomationTestFlags::ClientContext | EAutomationTestFlags::EngineFilter;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FTempoLidarRequestsLateScanTest,
	"Tempo.Sensors.LidarRequests.LateScanLeavesNewerRequest", TempoLidarRequestsTestFlags)
bool FTempoLidarRequestsLateScanTest::RunTest(const FString& Parameters)
{
	// A request a tick, each for that tick's scan, and scan 1 is read back only after request 2 is made.
	TArray<FLidarScanRequest> Pending;
	Pending.AddDefaulted_GetRef().MinSequenceId = 1;
	Pending.AddDefaulted_GetRef().MinSequenceId = 2;

	const TArray<FLidarScanRequest> First = TempoLidarRequests::TakeRequestsAnsweredBy(Pending, 1, true, false);
	TestEqual(TEXT("scan 1 answers one request"), First.Num(), 1);
	TestEqual(TEXT("scan 1 answers its own request"), First.Num() == 1 ? First[0].MinSequenceId : -1, 1);

	const TArray<FLidarScanRequest> Second = TempoLidarRequests::TakeRequestsAnsweredBy(Pending, 2, true, false);
	TestEqual(TEXT("scan 2 answers the other"), Second.Num() == 1 ? Second[0].MinSequenceId : -1, 2);
	TestEqual(TEXT("nothing is left pending"), Pending.Num(), 0);
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FTempoLidarRequestsContentTest,
	"Tempo.Sensors.LidarRequests.ScanWithoutWhatIsWantedLeavesRequest", TempoLidarRequestsTestFlags)
bool FTempoLidarRequestsContentTest::RunTest(const FString& Parameters)
{
	auto MakePending = []()
	{
		TArray<FLidarScanRequest> Pending;
		// Wants everything, then all but labels, then ranges alone.
		Pending.AddDefaulted();
		Pending.AddDefaulted_GetRef().bExcludeLabels = true;
		FLidarScanRequest& RangesOnly = Pending.AddDefaulted_GetRef();
		RangesOnly.bExcludeLabels = true;
		RangesOnly.bExcludeReflectivities = true;
		return Pending;
	};

	TArray<FLidarScanRequest> Pending = MakePending();
	TestEqual(TEXT("a scan with labels answers all"), TempoLidarRequests::TakeRequestsAnsweredBy(Pending, 0, true, false).Num(), 3);
	Pending = MakePending();
	TestEqual(TEXT("a scan without labels answers those that exclude them"), TempoLidarRequests::TakeRequestsAnsweredBy(Pending, 0, false, false).Num(), 2);
	TestEqual(TEXT("the one that wants labels waits"), Pending.Num(), 1);
	Pending = MakePending();
	TestEqual(TEXT("a depth-only scan answers ranges alone"), TempoLidarRequests::TakeRequestsAnsweredBy(Pending, 0, false, true).Num(), 1);
	TestEqual(TEXT("the others wait"), Pending.Num(), 2);
	return true;
}

#endif
