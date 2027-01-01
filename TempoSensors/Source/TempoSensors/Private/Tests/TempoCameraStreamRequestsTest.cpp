// Copyright Tempo Simulation, LLC. All Rights Reserved

#include "TempoCameraStreamRequests.h"

#include "TempoCamera.h"

#include "Misc/AutomationTest.h"

// Pure unit tests for which capture may answer a camera's image request. No RHI; run via
// Scripts/Test.sh Tempo.Sensors.CameraStreamRequests.

#if WITH_DEV_AUTOMATION_TESTS

namespace
{
	constexpr EAutomationTestFlags TempoStreamRequestsTestFlags =
		EAutomationTestFlags::EditorContext | EAutomationTestFlags::ClientContext | EAutomationTestFlags::EngineFilter;

	FDelegateHandle MakeStream()
	{
		return FDelegateHandle(FDelegateHandle::GenerateNewHandle);
	}

	FColorImageRequest MakeRequest(const FDelegateHandle& Stream, const TMap<FDelegateHandle, int32>& StreamLastSequenceIds, int32 NextSequenceId)
	{
		FColorImageRequest Request;
		Request.Stream = Stream;
		Request.MinSequenceId = TempoCameraStreamRequests::GetMinSequenceId(StreamLastSequenceIds, Stream, NextSequenceId);
		return Request;
	}
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FTempoCameraStreamRequestsFirstRequestTest,
	"Tempo.Sensors.CameraStreamRequests.FirstRequestWaitsForNextCapture", TempoStreamRequestsTestFlags)
bool FTempoCameraStreamRequestsFirstRequestTest::RunTest(const FString& Parameters)
{
	TMap<FDelegateHandle, int32> StreamLastSequenceIds;
	const FDelegateHandle Stream = MakeStream();

	// Captures 0 through 4 are taken; the request arrives before capture 5.
	TArray<FColorImageRequest> Pending;
	Pending.Add(MakeRequest(Stream, StreamLastSequenceIds, 5));

	// A read captured before the request arrived answers nobody, and leaves the request pending.
	TestEqual(TEXT("capture 4 answers nobody"), TempoCameraStreamRequests::TakeRequestsAnsweredBy(Pending, 4, StreamLastSequenceIds).Num(), 0);
	TestEqual(TEXT("the request is still pending"), Pending.Num(), 1);
	TestFalse(TEXT("the stream has not been answered"), StreamLastSequenceIds.Contains(Stream));

	TestEqual(TEXT("capture 5 answers it"), TempoCameraStreamRequests::TakeRequestsAnsweredBy(Pending, 5, StreamLastSequenceIds).Num(), 1);
	TestEqual(TEXT("nothing is left pending"), Pending.Num(), 0);
	TestEqual(TEXT("the stream was last answered with capture 5"), StreamLastSequenceIds.FindRef(Stream), 5);

	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FTempoCameraStreamRequestsLaterRequestTest,
	"Tempo.Sensors.CameraStreamRequests.LaterRequestTakesCaptureAlreadyTaken", TempoStreamRequestsTestFlags)
bool FTempoCameraStreamRequestsLaterRequestTest::RunTest(const FString& Parameters)
{
	TMap<FDelegateHandle, int32> StreamLastSequenceIds;
	const FDelegateHandle Stream = MakeStream();

	TArray<FColorImageRequest> Pending;
	Pending.Add(MakeRequest(Stream, StreamLastSequenceIds, 5));
	TempoCameraStreamRequests::TakeRequestsAnsweredBy(Pending, 5, StreamLastSequenceIds);

	// The stream asks again once captures 6 and 7 have been taken, as with pipelined rendering.
	Pending.Add(MakeRequest(Stream, StreamLastSequenceIds, 8));
	TestEqual(TEXT("its next request may take capture 6"), Pending[0].MinSequenceId, 6);

	// A stream never seen before, asking at the same moment, waits for capture 8.
	const FDelegateHandle NewStream = MakeStream();
	Pending.Add(MakeRequest(NewStream, StreamLastSequenceIds, 8));
	TestEqual(TEXT("a new stream's request waits for capture 8"), Pending[1].MinSequenceId, 8);

	// Never the capture it was last answered with, or an older one.
	TArray<FColorImageRequest> Stale = TempoCameraStreamRequests::TakeRequestsAnsweredBy(Pending, 5, StreamLastSequenceIds);
	TestEqual(TEXT("capture 5 answers nobody a second time"), Stale.Num(), 0);

	TArray<FColorImageRequest> Taken = TempoCameraStreamRequests::TakeRequestsAnsweredBy(Pending, 6, StreamLastSequenceIds);
	TestEqual(TEXT("capture 6 answers one request"), Taken.Num(), 1);
	TestTrue(TEXT("the first stream's"), Taken.Num() == 1 && Taken[0].Stream == Stream);
	TestEqual(TEXT("the new stream's request is still pending"), Pending.Num(), 1);
	TestTrue(TEXT("and it is the new stream's"), Pending.Num() == 1 && Pending[0].Stream == NewStream);

	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FTempoCameraStreamRequestsOrderTest,
	"Tempo.Sensors.CameraStreamRequests.TakenInOrder", TempoStreamRequestsTestFlags)
bool FTempoCameraStreamRequestsOrderTest::RunTest(const FString& Parameters)
{
	TMap<FDelegateHandle, int32> StreamLastSequenceIds;
	const FDelegateHandle StreamA = MakeStream();
	const FDelegateHandle StreamB = MakeStream();
	const FDelegateHandle StreamC = MakeStream();

	TArray<FColorImageRequest> Pending;
	Pending.Add(MakeRequest(StreamA, StreamLastSequenceIds, 3));
	Pending.Add(MakeRequest(StreamB, StreamLastSequenceIds, 5));
	Pending.Add(MakeRequest(StreamC, StreamLastSequenceIds, 4));

	const TArray<FColorImageRequest> Taken = TempoCameraStreamRequests::TakeRequestsAnsweredBy(Pending, 4, StreamLastSequenceIds);
	TestEqual(TEXT("capture 4 answers two requests"), Taken.Num(), 2);
	TestTrue(TEXT("in the order they arrived"), Taken.Num() == 2
		&& Taken[0].Stream == StreamA
		&& Taken[1].Stream == StreamC);
	TestTrue(TEXT("and leaves the one that asked for a newer capture"), Pending.Num() == 1
		&& Pending[0].Stream == StreamB);

	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FTempoCameraStreamRequestsOneOffTest,
	"Tempo.Sensors.CameraStreamRequests.OneOffRequestsAreNoStream", TempoStreamRequestsTestFlags)
bool FTempoCameraStreamRequestsOneOffTest::RunTest(const FString& Parameters)
{
	TMap<FDelegateHandle, int32> StreamLastSequenceIds;
	const FDelegateHandle NoStream;

	TArray<FColorImageRequest> Pending;
	Pending.Add(MakeRequest(NoStream, StreamLastSequenceIds, 5));
	TestEqual(TEXT("capture 5 answers it"), TempoCameraStreamRequests::TakeRequestsAnsweredBy(Pending, 5, StreamLastSequenceIds).Num(), 1);
	TestEqual(TEXT("nothing is remembered of it"), StreamLastSequenceIds.Num(), 0);

	// So another one-off request, whoever makes it, is not taken for the same requester's next.
	Pending.Add(MakeRequest(NoStream, StreamLastSequenceIds, 8));
	TestEqual(TEXT("a later one waits for the next capture"), Pending[0].MinSequenceId, 8);

	return true;
}

#endif // WITH_DEV_AUTOMATION_TESTS
