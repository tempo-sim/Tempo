// Copyright Tempo Simulation, LLC. All Rights Reserved

#include "TempoServer.h"

#include "TempoCoreSettings.h"
#include "TempoCoreUtils.h"
#include "TempoServerEndpoint.h"
#include "TempoServiceProvider.h"
#include "TempoWorldSettings.h"
#include "TempoWriteStats.h"
#include "TempoCore.h"

#include "HAL/IConsoleManager.h"
#include "HAL/PlatformMisc.h"
#include "Misc/App.h"
#include "Misc/CommandLine.h"
#include "Misc/Parse.h"
#include "Misc/ScopeExit.h"

#include "grpcpp/impl/service_type.h"
// Here rather than in TempoServer.h: on Windows it brings in the Winsock headers, which nothing else
// that includes TempoServer.h needs. It also brings in grpc/event_engine/slice.h, which converts an int
// to bool (C4800, an error in Unreal's Windows builds).
#if PLATFORM_WINDOWS
#include "Windows/AllowWindowsPlatformTypes.h"
#pragma warning(push)
#pragma warning(disable: 4800)
#endif
#include <grpcpp/alarm.h>
#if PLATFORM_WINDOWS
#pragma warning(pop)
#include "Windows/HideWindowsPlatformTypes.h"
#endif
#if PLATFORM_WINDOWS
// gRPC transitively includes <windows.h>, which leaks wingdi.h's GetObject macro
// (GetObjectA/W). In TempoCore's unity TU, the next .cpp file's transitive include
// of WheeledVehiclePawn.h -> Chaos's ImplicitObjectScaled.h would otherwise see
// `Implicit.template GetObject<T>()` mangled to `GetObjectW` — not a member of
// FImplicitObject. Scrub the macro here so later parses are clean.
#undef GetObject
#endif

FTempoServer::FTempoServer()
{
	FTempoWriteStats::Initialize();

#if ENGINE_MAJOR_VERSION == 5 && ENGINE_MINOR_VERSION >= 8
	OnPostEngineInitHandle = FCoreDelegates::GetOnPostEngineInit().AddRaw(this, &FTempoServer::Initialize);
#else
	OnPostEngineInitHandle = FCoreDelegates::OnPostEngineInit.AddRaw(this, &FTempoServer::Initialize);
#endif
	OnPostWorldInitializationHandle = FWorldDelegates::OnPostWorldInitialization.AddLambda(
	[this](UWorld* World, const UWorld::InitializationValues)
	{
		if (UTempoCoreUtils::IsGameWorld(World))
		{
			GameWorld = World;
			// The server has nothing to do with movie scene sequences, but this event fires in exactly the right conditions:
			// After world time has been updated for the current frame, before Actor ticks have begun, and even when paused.
			OnMovieSceneSequenceTickHandle = World->AddMovieSceneSequenceTickHandler(
				FOnMovieSceneSequenceTick::FDelegate::CreateLambda([this](float){
					TickInternal();
				}));
		}
	});
	OnPreWorldFinishDestroyHandle = FWorldDelegates::OnPreWorldFinishDestroy.AddLambda(
		[this](UWorld* World)
	{
		if (UTempoCoreUtils::IsGameWorld(World))
		{
			// Tick one more time to give deactivated services a chance to flush their final messages
			TickInternal();
			World->OnWorldBeginPlay.Remove(OnWorldBeginPlayHandle);
			World->RemoveMovieSceneSequenceTickHandler(OnMovieSceneSequenceTickHandle);
			OnMovieSceneSequenceTickHandle.Reset();
			if (GameWorld.Get() == World)
			{
				GameWorld.Reset();
			}
		}
	});

#if WITH_EDITOR
	GetMutableDefault<UTempoCoreSettings>()->OnSettingChanged().AddLambda([this](UObject* Object, struct FPropertyChangedEvent& Event)
	{
		if (Event.Property->GetName() == UTempoCoreSettings::GetServerTransportMemberName() ||
			Event.Property->GetName() == UTempoCoreSettings::GetServerPortMemberName() ||
			Event.Property->GetName() == UTempoCoreSettings::GetServerSocketPathMemberName() ||
			Event.Property->GetName() == UTempoCoreSettings::GetServerCompressionLevelMemberName())
		{
			Reinitialize();
		}
	});
#endif
}

FTempoServer::~FTempoServer()
{
	FWorldDelegates::OnPostWorldInitialization.Remove(OnPostWorldInitializationHandle);
	FWorldDelegates::OnPreWorldFinishDestroy.Remove(OnPreWorldFinishDestroyHandle);

	Deinitialize();
}

FTempoServer& FTempoServer::Get()
{
	FTempoCoreModule* TempoCoreModule = FModuleManager::GetModulePtr<FTempoCoreModule>(TEXT("TempoCore"));
	check(TempoCoreModule);
	return *TempoCoreModule->Server.Get();
}

grpc_compression_level CompressionLevelTogRPC(EServerCompressionLevel TempoCompressionLevel)
{
	switch (TempoCompressionLevel)
	{
	case EServerCompressionLevel::None:
		{
			return GRPC_COMPRESS_LEVEL_NONE;
		}
	case EServerCompressionLevel::Low:
		{
			return GRPC_COMPRESS_LEVEL_LOW;
		}
	case EServerCompressionLevel::Med:
		{
			return GRPC_COMPRESS_LEVEL_MED;
		}
	case EServerCompressionLevel::High:
		{
			return GRPC_COMPRESS_LEVEL_HIGH;
		}
	default:
		{
			checkf(false, TEXT("Unhandled compression level"));
			return GRPC_COMPRESS_LEVEL_COUNT;
		}
	}
}

namespace
{
	TAutoConsoleVariable<float> CVarWriteStallTimeoutMs(
		TEXT("Tempo.WriteStallTimeoutMs"), 2000.0f,
		TEXT("How long the server waits for a request's write or finish to complete before it stops waiting on that ")
		TEXT("request. A write completes only once the client has room for it, so a client that never reads a stream ")
		TEXT("again would otherwise hold the game thread forever. A stalled request is waited on again once its write ")
		TEXT("completes."));

	// sysexits.h's EX_CONFIG - the sim cannot start with the endpoint it was given. Distinct from 1
	// so a harness can tell this apart from any other early exit.
	constexpr uint8 ServerStartFailureExitCode = 78;

	// The largest request the server accepts: the 1 GB the generated clients accept in a response, which the C++ and
	// Rust clients also send with.
	constexpr int32 MaxReceiveMessageSize = 1'000'000'000;

	// Whether a server that cannot claim its endpoint should take the sim down with it.
	//
	// Only a packaged, headless sim: there is no window to put a warning in and usually nobody
	// watching the log, so a sim that runs on without a server shows up only as every client
	// failing to connect - far from where the problem is. An editor session or a windowed game
	// keeps running instead, where the error is visible and the endpoint can be fixed in place.
	bool ShouldExitOnServerStartFailure()
	{
#if WITH_EDITOR
		return false;
#else
		// -nullrhi (and a dedicated server or commandlet) cannot render at all; -RenderOffScreen
		// renders, but into no window. Both are how the sim runs under test and in CI.
		static const bool bRenderOffScreen = FParse::Param(FCommandLine::Get(), TEXT("RenderOffScreen"));
		const bool bHeadless = !FApp::CanEverRender() || bRenderOffScreen;
		return bHeadless && GetDefault<UTempoCoreSettings>()->GetExitOnServerStartFailure();
#endif
	}

	void HandleServerStartFailure(const FString& Reason)
	{
		UE_LOG(LogTempoCore, Error, TEXT("Could not start Tempo gRPC server: %s"), *Reason);

		if (ShouldExitOnServerStartFailure())
		{
			UE_LOG(LogTempoCore, Error, TEXT("Exiting: no client could reach this headless sim without a server. ")
				TEXT("Pass -AllowServerStartFailure to run on without one."));

			// Not a Fatal log: a taken endpoint is a configuration problem, not a bug, and a crash
			// report would bury it. Requesting rather than forcing the exit lets the engine unwind
			// from the next tick. The status reaches the shell on Linux and Windows; Mac has no
			// implementation that carries it, so there the log above is what names the failure.
			FPlatformMisc::RequestExitWithStatus(false, ServerStartFailureExitCode, TEXT("FTempoServer::Initialize"));
		}
	}
}

void FTempoServer::Initialize()
{
	// A commandlet (a cook, the reflected API's schema walk) serves no client. A server there would only compete
	// for the endpoint with whatever else is running - an editor, or another project's sim - and a cook fails on
	// the error a taken endpoint logs. Left uninitialized, the server is what a failed start leaves: inert.
	if (IsRunningCommandlet())
	{
		return;
	}

	TArray<UObject*> ServiceProviderObjects;
	for (TObjectIterator<UObject> ObjectIt(RF_NoFlags); ObjectIt; ++ObjectIt)
	{
		UObject* Object = *ObjectIt;
		if (!IsValid(Object) || !Object->HasAnyFlags(RF_ClassDefaultObject))
		{
			continue;
		}

		if (Object->Implements<UTempoServiceProvider>())
		{
			// Don't call RegisterServices yet - store it for later so we can only call RegisterServices
			// on the most derived instances (without an O(n^2) iteration over all UObjects)
			ServiceProviderObjects.Add(Object);
		}
	}

	for (UObject* Object : ServiceProviderObjects)
	{
		bool bMostDerived = true;
		for (const UObject* Other : ServiceProviderObjects)
		{
			if (Other->GetClass() != Object->GetClass() && Other->IsA(Object->GetClass()))
			{
				bMostDerived = false;
				break;
			}
		}
		if (bMostDerived)
		{
			Cast<ITempoServiceProvider>(Object)->RegisterServices(*this);
		}
	}
	const UTempoCoreSettings* Settings = GetDefault<UTempoCoreSettings>();
	TempoServerEndpoint::FEndpoint Endpoint;
	FString EndpointError;
	if (!TempoServerEndpoint::ResolveEndpoint(Settings->GetServerTransport(), Settings->GetServerPort(),
		Settings->GetServerSocketPath(), Endpoint, EndpointError))
	{
		HandleServerStartFailure(EndpointError);
		return;
	}

	const bool bUnixSocket = !Endpoint.SocketPath.IsEmpty();
	if (bUnixSocket)
	{
		// Unlike a taken TCP port, a socket file in the way does not fail the bind - gRPC removes
		// it first. Refuse up front instead, so a second server cannot take the name out from
		// under a running one. See TempoServerEndpoint::IsSocketPathInUse.
		if (TempoServerEndpoint::IsSocketPathInUse(Endpoint.SocketPath))
		{
			HandleServerStartFailure(FString::Printf(
				TEXT("another server is already listening on %s"), *Endpoint.SocketPath));
			return;
		}
		if (!TempoServerEndpoint::EnsureSocketDirectory(Endpoint.SocketPath, EndpointError))
		{
			HandleServerStartFailure(EndpointError);
			return;
		}
	}

	grpc::ServerBuilder Builder;
	Builder.AddListeningPort(TCHAR_TO_UTF8(*Endpoint.Target), grpc::InsecureServerCredentials());
	if (!bUnixSocket)
	{
		// gRPC enables SO_REUSEPORT by default where supported, which would let a second instance silently share
		// the port (with the kernel load-balancing connections between them). Disable it so the bind fails instead.
		// SO_REUSEPORT has no meaning for a Unix domain socket, which the probe above covers instead.
		Builder.AddChannelArgument(GRPC_ARG_ALLOW_REUSEPORT, 0);
	}
	for (const auto& Service : Services)
	{
		Builder.RegisterService(Service.Value.Get());
	}

	Builder.SetDefaultCompressionLevel(CompressionLevelTogRPC(Settings->GetServerCompressionLevel()));
	// gRPC's default caps a received message at 4 MB, smaller than some requests carry.
	Builder.SetMaxReceiveMessageSize(MaxReceiveMessageSize);

	CompletionQueue.Reset(Builder.AddCompletionQueue().release());
	Server.Reset(Builder.BuildAndStart().release());

	if (!Server.Get())
	{
		HandleServerStartFailure(FString::Printf(
			TEXT("could not bind %s. Another process is most likely already listening there.%s"), *Endpoint.Target,
			bUnixSocket ? TEXT("") : TEXT(" Pass -ServerPort=<port> to use another port.")));
		return;
	}

	// Held so Deinitialize can remove the socket file, which gRPC leaves behind.
	BoundSocketPath = Endpoint.SocketPath;

	UE_LOG(LogTempoCore, Display, TEXT("Tempo gRPC server listening on %s"), *Endpoint.Target);

	// Handles the streaming requests' write and finish events. A manager it is handed an event for is alive: the
	// game thread releases a streaming request only on an event it handed over, or after this thread has ended.
	StreamCompletionQueue = MakeUnique<grpc::CompletionQueue>();
	StreamWakeAlarm = MakeUnique<grpc::Alarm>();
	StreamThread = MakeUnique<FThread>(TEXT("TempoServerStreams"), [this, Queue = StreamCompletionQueue.Get(), WakeQueue = CompletionQueue.Get(), WakeAlarm = StreamWakeAlarm.Get()]()
	{
		void* Tag;
		bool bOk;
		while (Queue->Next(&Tag, &bOk))
		{
			FRequestManager* RequestManager = static_cast<FRequestManager*>(Tag);
			// Read first: once the event is handed over, the game thread may release the manager.
			const int32 RequestTag = RequestManager->GetTag();
			if (RequestManager->HandleStreamEvent(bOk))
			{
				// Its client took the write, so it is waited on again (see MarkStalledWrites).
				FScopeLock Lock(&StalledTagsMutex);
				StalledTags.Remove(RequestTag);
				continue;
			}
			StreamEvents.Enqueue(TPair<int32, bool>(RequestTag, bOk));
			if (!bStreamWakePending.exchange(true))
			{
				// A zero timespan: it goes off at once, and AsyncNext returns its event.
				WakeAlarm->Set(WakeQueue, gpr_timespec{0, 0, GPR_TIMESPAN}, &StreamWakeTag);
			}
		}
	}, 0, TPri_AboveNormal);

	// Now that the server has started we can initialize the request managers.
	for (const auto& RequestManager : RequestManagers)
	{
		RequestManager.Value->Init(CompletionQueue.Get(), StreamCompletionQueue.Get());
	}

	bIsInitialized = true;
}

void FTempoServer::Deinitialize()
{
	if (!bIsInitialized)
	{
		return;
	}

	bIsInitialized = false;

	checkf(Server.Get(), TEXT("Server was unexpectedly null"));
	checkf(CompletionQueue.Get(), TEXT("CompletionQueue was unexpectedly null"));

	// Closed first, so no response delegate, on whatever thread, writes to a call once the server and queue
	// are shutting down, and none holds a manager the server is about to destroy.
	for (const auto& RequestManager : RequestManagers)
	{
		RequestManager.Value->Close();
	}

	static constexpr int32 MaxShutdownTimeNanoSeconds = 5e7; // 0.05s
	static constexpr gpr_timespec MaxShutdownWaitTime {0, MaxShutdownTimeNanoSeconds, GPR_TIMESPAN};
	Server->Shutdown(MaxShutdownWaitTime);
	StreamCompletionQueue->Shutdown();

	// Discards one of CompletionQueue's events, and returns whether it was the stream thread's wake.
	const auto DiscardEvent = [this](const int32* Tag, bool bOk)
	{
		if (Tag == &StreamWakeTag)
		{
			return true;
		}
		if (!bOk)
		{
			// gRPC gives us one event per tag with bOk=false to clean up.
			RequestManagers.Remove(*Tag);
		}
		return false;
	};

	// Drain CompletionQueue before waiting for the stream thread. Every streaming request still waiting for a
	// client keeps StreamCompletionQueue open, shut down or not, until its event is taken from CompletionQueue,
	// where the server's shutdown just put it. Until then the stream thread's Next does not return.
	//
	// The stream thread still runs, and must not set its alarm on a queue that is shut down. Marking the wake
	// pending keeps it from setting it again. If it was pending already, its event is in the queue or about to
	// be, so take that before shutting the queue down.
	int32* Tag;
	bool bOk;
	bool bStreamWakeDue = bStreamWakePending.exchange(true);
	while (bStreamWakeDue && CompletionQueue->Next(reinterpret_cast<void**>(&Tag), &bOk))
	{
		bStreamWakeDue = !DiscardEvent(Tag, bOk);
	}
	CompletionQueue->Shutdown();
	// Flush (and discard) all pending events (until we get the shutdown event).
	while (CompletionQueue->Next(reinterpret_cast<void**>(&Tag), &bOk))
	{
		DiscardEvent(Tag, bOk);
	}

	// Only now, with the stream thread done with them, may the streams' managers and the alarm go.
	StreamThread->Join();
	StreamThread.Reset();
	StreamCompletionQueue.Reset();
	StreamEvents.Empty();
	StreamWakeAlarm.Reset();
	bStreamWakePending = false;

	Services.Empty();
	RequestManagers.Empty();
	HeldRequestTags.Reset();
	DeferredEvents.Reset();
	{
		FScopeLock Lock(&StalledTagsMutex);
		StalledTags.Reset();
	}

	if (!BoundSocketPath.IsEmpty())
	{
		TempoServerEndpoint::RemoveSocketFile(BoundSocketPath);
		BoundSocketPath.Reset();
	}
}

void FTempoServer::Reinitialize()
{
	TMap<FName, FWeakObjectPtr> PreviouslyActiveServices;
	for (const auto& RequestManager : RequestManagers)
	{
		if (RequestManager.Value->GetActiveObject().IsValid())
		{
			PreviouslyActiveServices.Add(RequestManager.Value->GetServiceName(), RequestManager.Value->GetActiveObject());
		}
	}
	Deinitialize();
	// After a failed start there is nothing to deinitialize, but the services belong to the server that never
	// started, and gRPC aborts if they are registered with another. Drop them, so Initialize registers new ones.
	RequestManagers.Empty();
	Services.Empty();
	Initialize();
	for (const auto& PreviouslyActiveService : PreviouslyActiveServices)
	{
		if (PreviouslyActiveService.Value.IsValid())
		{
			UE_LOG(LogTempoCore, Display, TEXT("Reactivating service %s"), *PreviouslyActiveService.Key.ToString());
			ActivateService(PreviouslyActiveService.Key, PreviouslyActiveService.Value.Get());
		}
	}
}

void FTempoServer::Tick(float DeltaTime)
{
	// In game we tick via the world's MovieSceneSequenceTick, which happens near the beginning of the frame,
	// as opposed to TickableObject ticks, which tick near the end of the frame, to flush messages published
	// at the very end of the last frame as soon as possible.
	if (!OnMovieSceneSequenceTickHandle.IsValid())
	{
		TickInternal();
	}
}

void FTempoServer::TickInternal()
{
	TRACE_CPUPROFILER_EVENT_SCOPE(TempoServerTick);

	if (!bIsInitialized)
	{
		return;
	}

	if (!HeldRequestTags.IsEmpty() && !ShouldHoldGameFrameOnlyRequests())
	{
		const TArray<int32> HeldTags = MoveTemp(HeldRequestTags);
		for (const int32 HeldTag : HeldTags)
		{
			HandleEventForTag(HeldTag, true);
		}
	}

	HandleDeferredEvents();
	HandleStreamEvents();

	const UTempoCoreSettings* Settings = GetDefault<UTempoCoreSettings>();
	const ETimeMode TimeMode = Settings->GetTimeMode();
	const int32 MaxEventProcessingTimeMicroSeconds = Settings->GetMaxEventProcessingTime();
	const double MaxEventProcessingTimeSeconds = MaxEventProcessingTimeMicroSeconds / 1.e6;
	const int32 MaxEventWaitTimeNanoSeconds = Settings->GetMaxEventWaitTime();

	bool bProcessedPendingEvents = false;
	const double Start = FPlatformTime::Seconds();
	// When the queue first went idle with writes still unflushed: from there on, this tick is waiting on them.
	double WriteWaitStart = -1.0;
	while (!bProcessedPendingEvents)
	{
		TRACE_CPUPROFILER_EVENT_SCOPE(TempoServerLoop);

		// In FixedStep mode process all pending requests before proceeding. Otherwise limit time spent processing.
		if (TimeMode != ETimeMode::FixedStep && FPlatformTime::Seconds() - Start > MaxEventProcessingTimeSeconds)
		{
			break;
		}

		int32* Tag;
		bool bOk;
		const gpr_timespec MaxEventWaitTime {0, MaxEventWaitTimeNanoSeconds, GPR_TIMESPAN};
		const double NextStart = FPlatformTime::Seconds();
		const grpc::CompletionQueue::NextStatus Status = CompletionQueue->AsyncNext(reinterpret_cast<void**>(&Tag), &bOk, MaxEventWaitTime);
		HandleStreamEvents();
		switch (Status)
		{
		case grpc::CompletionQueue::GOT_EVENT:
			{
				// Handle the event and then wait for another.
				if (!HandleStreamWake(Tag))
				{
					HandleEventForTag(*Tag, bOk);
				}
				break;
			}
		case grpc::CompletionQueue::SHUTDOWN:
			{
				checkf(false, TEXT("gRPC Completion Queue got unexpected shutdown event."));
				// Intentional fallthrough.
			}
		case grpc::CompletionQueue::TIMEOUT:
			{
				// In FixedStep mode, keep draining until no manager has an in-flight write/finish
				// or queued responses. We re-evaluate every iteration so managers that transitioned
				// into RESPONDING mid-tick (or that still have queued responses behind an in-flight
				// write) are waited on too.
				if (TimeMode == ETimeMode::FixedStep)
				{
					bProcessedPendingEvents = !HasUnflushedWork();
					if (!bProcessedPendingEvents && WriteWaitStart < 0.0)
					{
						WriteWaitStart = NextStart;
					}
					if (!bProcessedPendingEvents && FPlatformTime::Seconds() - Start > GetWriteStallTimeoutSeconds())
					{
						MarkStalledWrites();
						bProcessedPendingEvents = true;
					}
				}
				else
				{
					bProcessedPendingEvents = true;
				}
				break;
			}
		}
	}

	if (WriteWaitStart >= 0.0 && FTempoWriteStats::IsEnabled())
	{
		FTempoWriteStats::RecordWait(FPlatformTime::Seconds() - WriteWaitStart);
	}
}

bool FTempoServer::ShouldHoldGameFrameOnlyRequests() const
{
	const UWorld* World = GameWorld.Get();
	const ATempoWorldSettings* WorldSettings = World ? Cast<ATempoWorldSettings>(World->GetWorldSettings()) : nullptr;
	return WorldSettings && WorldSettings->ShouldHoldGameFrameOnlyRequests();
}

bool FTempoServer::PumpEvents(TFunctionRef<bool()> ShouldStop, double TimeoutSeconds, double PollIntervalSeconds, TFunctionRef<void()> OnPoll)
{
	TRACE_CPUPROFILER_EVENT_SCOPE(TempoServerPumpEvents);

	if (!bIsInitialized)
	{
		return ShouldStop();
	}

	HandleDeferredEvents();
	HandleStreamEvents();

	const int64 PollIntervalNanoSeconds = FMath::Max<int64>(1, static_cast<int64>(PollIntervalSeconds * 1.e9));
	const gpr_timespec PollInterval {PollIntervalNanoSeconds / 1000000000, static_cast<int32>(PollIntervalNanoSeconds % 1000000000), GPR_TIMESPAN};
	const double DeadlineSeconds = FPlatformTime::Seconds() + TimeoutSeconds;
	double LastPollSeconds = FPlatformTime::Seconds();
	while (!ShouldStop())
	{
		int32* Tag;
		bool bOk;
		bool bPollDue = false;
		// AsyncNext returns as soon as an event arrives, a stream's handed over by the stream thread included
		// (StreamWakeAlarm), so the interval adds no latency to a request.
		const grpc::CompletionQueue::NextStatus Status = CompletionQueue->AsyncNext(reinterpret_cast<void**>(&Tag), &bOk, PollInterval);
		HandleStreamEvents();
		switch (Status)
		{
		case grpc::CompletionQueue::GOT_EVENT:
			{
				if (!HandleStreamWake(Tag))
				{
					HandleEventForTag(*Tag, bOk);
				}
				break;
			}
		case grpc::CompletionQueue::SHUTDOWN:
			{
				return false;
			}
		case grpc::CompletionQueue::TIMEOUT:
			{
				bPollDue = true;
				break;
			}
		}

		// On the clock as well as on an idle queue, so a busy one (a client polling, several streams
		// writing) can't starve the poll.
		const double NowSeconds = FPlatformTime::Seconds();
		if (bPollDue || NowSeconds - LastPollSeconds >= PollIntervalSeconds)
		{
			OnPoll();
			LastPollSeconds = FPlatformTime::Seconds();
		}

		// A deadline, not a quiet period: steady traffic (a client polling, a stream's writes) must
		// not keep the caller here, which in the editor would freeze it.
		if (NowSeconds > DeadlineSeconds)
		{
			return ShouldStop();
		}
	}
	return true;
}

bool FTempoServer::HasUnflushedWork() const
{
	FScopeLock Lock(&StalledTagsMutex);
	for (const auto& Elem : RequestManagers)
	{
		if (Elem.Value->HasUnflushedWork() && !StalledTags.Contains(Elem.Key))
		{
			return true;
		}
	}
	return false;
}

double FTempoServer::GetWriteStallTimeoutSeconds()
{
	return FMath::Max(0.0f, CVarWriteStallTimeoutMs.GetValueOnGameThread()) / 1000.0;
}

void FTempoServer::MarkStalledWrites()
{
	FScopeLock Lock(&StalledTagsMutex);
	for (const auto& Elem : RequestManagers)
	{
		if (Elem.Value->HasUnflushedWork() && !StalledTags.Contains(Elem.Key))
		{
			StalledTags.Add(Elem.Key);
			if (FTempoWriteStats::IsEnabled())
			{
				FTempoWriteStats::RecordStall();
			}
			UE_LOG(LogTempoCore, Warning, TEXT("A %s request's response was not accepted by its client within %.0f ms. ")
				TEXT("Not waiting on it again until it is (Tempo.WriteStallTimeoutMs). A client that stops reading a ")
				TEXT("stream should cancel it."),
				*Elem.Value->GetServiceName().ToString(), GetWriteStallTimeoutSeconds() * 1000.0);
		}
	}
}

void FTempoServer::FinishWrites()
{
	TRACE_CPUPROFILER_EVENT_SCOPE(TempoServerFinishWrites);

	if (!bIsInitialized)
	{
		return;
	}

	const int32 MaxEventWaitTimeNanoSeconds = GetDefault<UTempoCoreSettings>()->GetMaxEventWaitTime();
	const gpr_timespec MaxEventWaitTime {0, MaxEventWaitTimeNanoSeconds, GPR_TIMESPAN};
	const double WaitStart = FPlatformTime::Seconds();
	const double DeadlineSeconds = WaitStart + GetWriteStallTimeoutSeconds();
	ON_SCOPE_EXIT
	{
		if (FTempoWriteStats::IsEnabled() && FPlatformTime::Seconds() > WaitStart)
		{
			FTempoWriteStats::RecordWait(FPlatformTime::Seconds() - WaitStart);
		}
	};
	while (HasUnflushedWork())
	{
		// A write completes only once its client has room for it. One that never reads the stream again
		// (it dropped the stream without cancelling it) would hold the game thread here forever, with
		// the client's next Step among the events set aside: neither side could move.
		if (FPlatformTime::Seconds() > DeadlineSeconds)
		{
			MarkStalledWrites();
			return;
		}

		int32* Tag;
		bool bOk;
		const grpc::CompletionQueue::NextStatus Status = CompletionQueue->AsyncNext(reinterpret_cast<void**>(&Tag), &bOk, MaxEventWaitTime);
		HandleStreamEvents();
		switch (Status)
		{
		case grpc::CompletionQueue::GOT_EVENT:
			{
				if (HandleStreamWake(Tag))
				{
					break;
				}
				// A request with unflushed work has exactly one operation outstanding, a write or a finish,
				// so its event is that completion. Every other event is left for the next pump.
				const TSharedPtr<FRequestManager>* RequestManager = RequestManagers.Find(*Tag);
				if (RequestManager && (*RequestManager)->HasUnflushedWork())
				{
					HandleEventForTag(*Tag, bOk);
				}
				else
				{
					DeferredEvents.Emplace(*Tag, bOk);
				}
				break;
			}
		case grpc::CompletionQueue::SHUTDOWN:
			{
				return;
			}
		case grpc::CompletionQueue::TIMEOUT:
			{
				break;
			}
		}
	}
}

void FTempoServer::HandleDeferredEvents()
{
	if (DeferredEvents.IsEmpty())
	{
		return;
	}
	const TArray<TPair<int32, bool>> Events = MoveTemp(DeferredEvents);
	for (const TPair<int32, bool>& Event : Events)
	{
		HandleEventForTag(Event.Key, Event.Value);
	}
}

void FTempoServer::HandleStreamEvents()
{
	TPair<int32, bool> Event;
	while (StreamEvents.Dequeue(Event))
	{
		HandleEventForTag(Event.Key, Event.Value);
	}
}

bool FTempoServer::HandleStreamWake(const int32* Tag)
{
	if (Tag != &StreamWakeTag)
	{
		return false;
	}
	// Its event is out of the queue, so the stream thread may set the alarm again. An event the stream thread
	// handed over without setting it, because it was still pending, is handled below: this exchange reads
	// what the stream thread's wrote after handing that event over.
	bStreamWakePending.exchange(false);
	HandleStreamEvents();
	return true;
}

void FTempoServer::HandleEventForTag(int32 Tag, bool bOk)
{
	// Its write completed (or failed): it is waited on like any other request from here on.
	{
		FScopeLock Lock(&StalledTagsMutex);
		StalledTags.Remove(Tag);
	}

	// A reference of its own, not a pointer into RequestManagers: the REQUESTED case adds to the map before it
	// handles the request, and an add can reallocate the map's storage, which left the call after it reading
	// its manager from freed memory. It also keeps the manager alive through its handler, whatever that does
	// to the map. Like the map's, it is released on the game thread.
	const TSharedPtr<FRequestManager>* Found = RequestManagers.Find(Tag);
	if (!Found)
	{
		return;
	}
	const TSharedPtr<FRequestManager> RequestManager = *Found;

	if (!bOk)
	{
		RemoveRequestManager(Tag);
		return;
	}

	switch (RequestManager->GetState())
	{
	case FRequestManager::UNINITIALIZED: // Shouldn't happen.
		{
			checkf(false, TEXT("Got event for uninitialized request manager."))
			break;
		}
	case FRequestManager::REQUESTED: // A request has been received.
		{
			if (RequestManager->IsGameFrameOnly() && ShouldHoldGameFrameOnlyRequests())
			{
				HeldRequestTags.Add(Tag);
				break;
			}

			// Immediately prepare to receive another request.
			const int32 NewTag = TagAllocator++;
			RequestManagers.Emplace(NewTag, RequestManager->Duplicate(NewTag))->Init(CompletionQueue.Get(), StreamCompletionQueue.Get());

			RequestManager->HandleAndRespond();
			break;
		}
	case FRequestManager::HANDLING: // Shouldn't happen.
		{
			checkf(false, TEXT("Got event for request manager while it was handling another request."))
			break;
		}
	case FRequestManager::RESPONDING: // A response has been sent, and there are more to come.
		{
			RequestManager->HandleAndRespond();
			break;
		}
	case FRequestManager::FINISHING: // The rpc has finished.
		{
			RemoveRequestManager(Tag);
			break;
		}
	}
}

void FTempoServer::RemoveRequestManager(int32 Tag)
{
	if (const TSharedPtr<FRequestManager>* RequestManager = RequestManagers.Find(Tag))
	{
		(*RequestManager)->Close();
		RequestManagers.Remove(Tag);
	}
}

TStatId FTempoServer::GetStatId() const
{
	RETURN_QUICK_DECLARE_CYCLE_STAT(FTempoServer, STATGROUP_Tickables);
}
