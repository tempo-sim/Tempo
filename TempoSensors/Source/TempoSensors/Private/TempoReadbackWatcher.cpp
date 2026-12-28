// Copyright Tempo Simulation, LLC. All Rights Reserved

#include "TempoReadbackWatcher.h"

#include "TempoFenceSleepEstimate.h"
#include "TempoSceneCaptureComponent2D.h"

#include "DynamicRHI.h"
#include "HAL/Event.h"
#include "HAL/IConsoleManager.h"
#include "HAL/PlatformProcess.h"
#include "HAL/PlatformTime.h"
#include "HAL/RunnableThread.h"
#include "HAL/ThreadManager.h"
#include "RHICommandList.h"
#include "RHIResources.h"

namespace
{
	FTempoReadbackWatcher* GReadbackWatcher = nullptr;
	std::atomic<uint32> GReadbackWatcherThreadId = 0;

	TAutoConsoleVariable<bool> CVarReadbackWatcherSleep(
		TEXT("Tempo.ReadbackWatcherSleep"), true,
		TEXT("Where the RHI's fence wait spins (no RHI interrupt thread), whether the readback watcher ")
		TEXT("sleeps through most of a sensor's expected readback time before waiting on its fence."),
		ECVF_Default);

	// With its interrupt thread, the RHI's fence wait blocks on an event. Without, it runs the
	// RHI's completed-work loop on the calling thread, which spins until the work is submitted.
	// Whether the RHI runs one is private to it, but Vulkan and D3D12 both name it this.
	bool HasRHIInterruptThread()
	{
		bool bFound = false;
		FThreadManager::Get().ForEachThread([&bFound](uint32, FRunnableThread* Thread)
		{
			bFound |= Thread && Thread->GetThreadName() == TEXT("RHIInterruptThread");
		});
		return bFound;
	}
}

bool FTempoReadbackWatcher::IsActive()
{
	const ERHIInterfaceType RHIType = RHIGetInterfaceType();
	return RHIType == ERHIInterfaceType::Vulkan || RHIType == ERHIInterfaceType::D3D12;
}

bool FTempoReadbackWatcher::IsInWatcherThread()
{
	const uint32 ThreadId = GReadbackWatcherThreadId.load(std::memory_order_relaxed);
	return ThreadId != 0 && ThreadId == FPlatformTLS::GetCurrentThreadId();
}

void FTempoReadbackWatcher::Watch(const TSharedRef<FTextureRead>& Read)
{
	check(IsInRenderingThread());

	if (!GReadbackWatcher)
	{
		GReadbackWatcher = new FTempoReadbackWatcher();
	}
	GReadbackWatcher->Incoming.Enqueue(FWatched{ TWeakPtr<FTextureRead>(Read), FPlatformTime::Seconds() });
	GReadbackWatcher->WakeEvent->Trigger();
}

void FTempoReadbackWatcher::Shutdown()
{
	if (GReadbackWatcher)
	{
		delete GReadbackWatcher;
		GReadbackWatcher = nullptr;
	}
}

FTempoReadbackWatcher::FTempoReadbackWatcher()
	: WakeEvent(FPlatformProcess::GetSynchEventFromPool(false))
{
	Thread = FRunnableThread::Create(this, TEXT("TempoReadbackWatcher"), 0, TPri_AboveNormal);
}

FTempoReadbackWatcher::~FTempoReadbackWatcher()
{
	if (Thread)
	{
		// Stops the thread, then joins it. A wait in progress ends with the GPU work it waits for.
		Thread->Kill(true);
		delete Thread;
	}
	FPlatformProcess::ReturnSynchEventToPool(WakeEvent);
}

void FTempoReadbackWatcher::Stop()
{
	bStop = true;
	WakeEvent->Trigger();
}

uint32 FTempoReadbackWatcher::Run()
{
	GReadbackWatcherThreadId = FPlatformTLS::GetCurrentThreadId();

	// Without the RHI's interrupt thread, FRHIGPUFence::Wait runs the RHI's completed-work loop on
	// this thread, which spins until the fence's work is submitted. So there the thread first sleeps
	// through most of the time the sensor's fence has been taking to signal. Nothing processes
	// completed work during the sleep, so a signal inside it is only seen when the sleep ends; the
	// estimate is cut when that happens (see FTempoFenceSleepEstimate). The RHI is up by now: the
	// thread is started by the first Watch().
	const bool bWaitSpins = !HasRHIInterruptThread();
	constexpr double MaxSleepSlice = 0.002;
	// A wait shorter than this found the fence already signalled: Wait then makes one pass over the
	// RHI's completed work and returns.
	constexpr double NoWaitThreshold = FTempoFenceSleepEstimate::SpinMargin / 2;
	// Bounds the map in a scenario that keeps spawning uniquely named sensors.
	constexpr int32 MaxEstimates = 256;
	TMap<FString, FTempoFenceSleepEstimate> Estimates;

	TArray<FWatched> Pending;
	while (!bStop)
	{
		FWatched Watched;
		while (Incoming.Dequeue(Watched))
		{
			Pending.Add(MoveTemp(Watched));
		}
		if (Pending.IsEmpty())
		{
			WakeEvent->Wait();
			continue;
		}

		// Oldest first: the copies are submitted in order, so their fences signal in order.
		const FWatched Next = Pending[0];
		const TSharedPtr<FTextureRead> Read = Next.Read.Pin();
		Pending.RemoveAt(0);
		// Dropped by its queue.
		if (!Read)
		{
			continue;
		}
		// A fence that signalled before the first Poll() gives no measurement: its time includes however
		// long the read queued behind the one before it.
		if (Read->State == FTextureRead::State::EAwaitingRender && !Read->RenderFence->Poll())
		{
			if (Estimates.Num() > MaxEstimates)
			{
				Estimates.Reset();
			}
			FTempoFenceSleepEstimate& Estimate = Estimates.FindOrAdd(Read->OwnerName + TEXT("/") + Read->SensorName);
			bool bSleptToWake = false;
			if (bWaitSpins && CVarReadbackWatcherSleep.GetValueOnAnyThread())
			{
				const double WakeAt = Next.WatchedAt + Estimate.SleepUntil();
				for (double Now = FPlatformTime::Seconds(); Now < WakeAt && !bStop; Now = FPlatformTime::Seconds())
				{
					FPlatformProcess::SleepNoStats(static_cast<float>(FMath::Min(WakeAt - Now, MaxSleepSlice)));
					// Only true here if the RHI thread processed the fence's work in a submit.
					bSleptToWake = !Read->RenderFence->Poll();
					if (!bSleptToWake)
					{
						break;
					}
				}
			}
			const double WaitStart = FPlatformTime::Seconds();
			{
				// The Vulkan and D3D12 waits do not touch the command list; the accessor that asserts
				// the render thread is not used here.
				TRACE_CPUPROFILER_EVENT_SCOPE(TempoSensorsReadbackWatcherWait);
				Read->RenderFence->Wait(FRHICommandListExecutor::GetImmediateCommandList(), FRHIGPUMask::All());
			}
			const double WaitEnd = FPlatformTime::Seconds();
			if (bSleptToWake && WaitEnd - WaitStart < NoWaitThreshold)
			{
				Estimate.Overslept();
			}
			else
			{
				Estimate.Measured(WaitEnd - Next.WatchedAt);
			}
		}
		// One of the render thread's polls may have read it first. The decode is still launched from here:
		// a lidar's render thread poll launches none, so the read would wait for the game thread's next
		// send. Launching is a no-op for a read whose decode has been launched already.
		Read->Read();
		Read->BlockUntilReadComplete();
		if (Read->OnReadCompleteOffRenderThread)
		{
			Read->OnReadCompleteOffRenderThread(Read.ToSharedRef());
		}
	}

	GReadbackWatcherThreadId = 0;
	return 0;
}
