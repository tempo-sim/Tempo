// Copyright Tempo Simulation, LLC. All Rights Reserved

#include "TempoFenceSleepEstimate.h"

#include "Misc/AutomationTest.h"

// Pure unit test for the readback watcher's sleep estimate: how a measured fence time moves it, how
// far the watcher sleeps, and how quickly it stops sleeping past a sensor that has sped up. No RHI;
// run via Scripts/Test.sh Tempo.Sensors.ReadbackWatcher.

#if WITH_DEV_AUTOMATION_TESTS

namespace
{
	// ClientContext too: nothing here needs the editor, so a packaged Development game can run it
	// with -ExecCmds="Automation RunTests Tempo.Sensors.ReadbackWatcher".
	constexpr EAutomationTestFlags TempoSleepEstimateTestFlags =
		EAutomationTestFlags::EditorContext | EAutomationTestFlags::ClientContext | EAutomationTestFlags::EngineFilter;

	constexpr double SleepTolerance = 1e-9;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FTempoFenceSleepEstimateTest,
	"Tempo.Sensors.ReadbackWatcher.SleepEstimate", TempoSleepEstimateTestFlags)
bool FTempoFenceSleepEstimateTest::RunTest(const FString& Parameters)
{
	FTempoFenceSleepEstimate Estimate;
	TestEqual(TEXT("no estimate, no sleep"), Estimate.SleepUntil(), 0.0, SleepTolerance);

	Estimate.Measured(0.020);
	TestEqual(TEXT("first measurement is adopted"), Estimate.Seconds, 0.020, SleepTolerance);
	TestEqual(TEXT("sleeps to the margin before it"), Estimate.SleepUntil(), 0.020 - FTempoFenceSleepEstimate::SpinMargin, SleepTolerance);

	Estimate.Measured(0.030);
	TestEqual(TEXT("a longer time raises it slowly"), Estimate.Seconds, 0.0202, SleepTolerance);
	Estimate.Measured(0.012);
	TestEqual(TEXT("a shorter time lowers it at once"), Estimate.Seconds, 0.012, SleepTolerance);

	// The sensor speeds up to 5 ms. Each read sleeps past the signal until the estimate is below it.
	Estimate.Seconds = 0.020;
	int32 LateReads = 0;
	while (Estimate.SleepUntil() > 0.005)
	{
		Estimate.Overslept();
		++LateReads;
	}
	TestTrue(TEXT("recovers from a speed-up within three reads"), LateReads <= 3);

	Estimate.Seconds = 0.0003;
	TestEqual(TEXT("an estimate inside the margin gives no sleep"), Estimate.SleepUntil(), 0.0, SleepTolerance);

	return true;
}

#endif // WITH_DEV_AUTOMATION_TESTS
