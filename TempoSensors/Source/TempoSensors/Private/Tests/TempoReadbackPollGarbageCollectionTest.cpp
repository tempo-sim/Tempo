// Copyright Tempo Simulation, LLC. All Rights Reserved

#include "TempoSensorServiceSubsystem.h"

#include "Async/Async.h"
#include "CoreMinimal.h"
#include "Engine/Engine.h"
#include "Engine/World.h"
#include "Misc/AutomationTest.h"
#include "Misc/CoreDelegates.h"
#include "RenderingThread.h"
#include "UObject/GarbageCollection.h"
#include "UObject/UObjectGlobals.h"

#if WITH_DEV_AUTOMATION_TESTS

namespace
{
	constexpr EAutomationTestFlags TempoReadbackPollTestFlags =
		EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter;

	// Sets FCoreDelegates::OnEndFrameRT where it is broadcast, and returns what it held.
	FSimpleMulticastDelegate ExchangeEndFrameRT(const FSimpleMulticastDelegate& New)
	{
		FSimpleMulticastDelegate Old;
		ENQUEUE_RENDER_COMMAND(TempoTestExchangeEndFrameRT)([&Old, &New](FRHICommandListImmediate&)
		{
			Old = FCoreDelegates::OnEndFrameRT;
			FCoreDelegates::OnEndFrameRT = New;
		});
		FlushRenderingCommands();
		return Old;
	}
}

// A level load can collect garbage while an earlier collection's purge is pending. That purge runs with the
// collector's lock held and waits for the render thread to release resources, so an end-of-frame handler
// that waits for the lock on the render thread hangs the sim (Unreal aborts it after 10 seconds).
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FTempoReadbackPollGarbageCollectionTest,
	"Tempo.Sensors.ReadbackPoll.DoesNotWaitForGarbageCollection", TempoReadbackPollTestFlags)
bool FTempoReadbackPollGarbageCollectionTest::RunTest(const FString& Parameters)
{
	// Only what the sensor service binds, so nothing else runs off the render thread below.
	const FSimpleMulticastDelegate Original = ExchangeEndFrameRT(FSimpleMulticastDelegate());

	UWorld* World = UWorld::CreateWorld(EWorldType::Game, /*bInformEngineOfWorld=*/false);
	GEngine->CreateNewWorldContext(EWorldType::Game).SetCurrentWorld(World);
	FlushRenderingCommands();

	TestNotNull(TEXT("sensor service"), World->GetSubsystem<UTempoSensorServiceSubsystem>());
	TestTrue(TEXT("the sensor service polls at the end of the frame"), FCoreDelegates::OnEndFrameRT.IsBound());

	bool bCollected = false;
	bool bCollectorHeldLock = false;
	bool bReturnedDuringCollection = false;
	TFuture<void> EndFrame;
	// Broadcast by the collector with its lock held.
	const FDelegateHandle StartedHandle = FCoreUObjectDelegates::GetGarbageCollectStartedDelegate().AddLambda([&]()
	{
		if (bCollected)
		{
			return;
		}
		bCollected = true;
		EndFrame = Async(EAsyncExecution::Thread, [&bCollectorHeldLock]()
		{
			{
				const FGCScopeTryGuard Guard;
				bCollectorHeldLock = !Guard.LockSucceeded();
			}
			FCoreDelegates::OnEndFrameRT.Broadcast();
		});
		// Bounded, so that a handler that does wait fails the test instead of hanging it.
		bReturnedDuringCollection = EndFrame.WaitFor(FTimespan::FromSeconds(5.0));
	});
	CollectGarbage(GARBAGE_COLLECTION_KEEPFLAGS, /*bPerformFullPurge=*/true);
	FCoreUObjectDelegates::GetGarbageCollectStartedDelegate().Remove(StartedHandle);
	if (EndFrame.IsValid())
	{
		EndFrame.Wait();
	}

	TestTrue(TEXT("garbage was collected"), bCollected);
	TestTrue(TEXT("the collector held its lock"), bCollectorHeldLock);
	TestTrue(TEXT("the end-of-frame handler returned during the collection"), bReturnedDuringCollection);

	GEngine->DestroyWorldContext(World);
	World->DestroyWorld(/*bInformEngineOfWorld=*/false);
	FlushRenderingCommands();
	TestFalse(TEXT("the handler is gone with its world"), FCoreDelegates::OnEndFrameRT.IsBound());

	ExchangeEndFrameRT(Original);
	return true;
}

#endif
