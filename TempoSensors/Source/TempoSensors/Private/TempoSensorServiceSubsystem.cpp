// Copyright Tempo Simulation, LLC. All Rights Reserved

#include "TempoSensorServiceSubsystem.h"

#include "TempoSensorInterface.h"
#include "TempoSensors.h"
#include "TempoSensors/Sensors.grpc.pb.h"

#include "TempoCamera.h"
#include "TempoLidar.h"
#include "TempoReadbackWatcher.h"
#include "TempoSensors/Camera.pb.h"
#include "TempoSensors/Lidar.pb.h"

#include "TempoConversion.h"
#include "TempoCoreSettings.h"
#include "TempoSensorsSettings.h"
#include "TempoWorldSettings.h"
#include "TempoServer.h"

#include "Components/SceneCaptureComponent.h"
#include "Engine/GameViewportClient.h"
#include "Engine/LocalPlayer.h"
#include "GameFramework/PlayerController.h"
#include "Kismet/GameplayStatics.h"
#include "NiagaraGpuComputeDispatchInterface.h"
#include "SceneInterface.h"
#include "SceneRenderBuilderInterface.h"
#include "HAL/IConsoleManager.h"
#include "Engine/TextureRenderTarget2D.h"
#include "TempoMultiViewCapture.h"

using SensorService = TempoSensors::SensorService;
using SensorAsyncService = TempoSensors::SensorService::AsyncService;
using SensorDescriptor = TempoSensors::SensorDescriptor;
using AvailableSensorsResponse = TempoSensors::AvailableSensorsResponse;
using ColorImageRequest = TempoSensors::ColorImageRequest;
using DepthImageRequest = TempoSensors::DepthImageRequest;
using LabelImageRequest = TempoSensors::LabelImageRequest;
using LidarScanRequest = TempoSensors::LidarScanRequest;
using ColorImage = TempoSensors::ColorImage;
using DepthImage = TempoSensors::DepthImage;
using LabelImage = TempoSensors::LabelImage;
using LidarScanSegment = TempoSensors::LidarScanSegment;
using VideoRequest = TempoSensors::VideoRequest;
using VideoFrame = TempoSensors::VideoFrame;
using SetPipelinedRenderingEnabledRequest = TempoSensors::SetPipelinedRenderingEnabledRequest;
using SetMaxCamerasPerViewFamilyRequest = TempoSensors::SetMaxCamerasPerViewFamilyRequest;
using SetMaxTiledCamerasPerViewFamilyRequest = TempoSensors::SetMaxTiledCamerasPerViewFamilyRequest;
using SetMaxGroupedCameraSeparationRequest = TempoSensors::SetMaxGroupedCameraSeparationRequest;

void UTempoSensorServiceSubsystem::RegisterServices(FTempoServer& Server)
{
	Server.RegisterService<SensorService>(
		SimpleRequestHandler(&SensorAsyncService::RequestGetAvailableSensors, &UTempoSensorServiceSubsystem::GetAvailableSensors),
		StreamingRequestHandler(&SensorAsyncService::RequestStreamColorImages, &UTempoSensorServiceSubsystem::StreamColorImages),
		StreamingRequestHandler(&SensorAsyncService::RequestStreamDepthImages, &UTempoSensorServiceSubsystem::StreamDepthImages),
		StreamingRequestHandler(&SensorAsyncService::RequestStreamLabelImages, &UTempoSensorServiceSubsystem::StreamLabelImages),
		StreamingRequestHandler(&SensorAsyncService::RequestStreamBoundingBoxes, &UTempoSensorServiceSubsystem::StreamBoundingBoxes),
		StreamingRequestHandler(&SensorAsyncService::RequestStreamLidarScans, &UTempoSensorServiceSubsystem::StreamLidarScans),
		StreamingRequestHandler(&SensorAsyncService::RequestStreamVideo, &UTempoSensorServiceSubsystem::StreamVideo),
		SimpleRequestHandler(&SensorAsyncService::RequestSetPipelinedRenderingEnabled, &UTempoSensorServiceSubsystem::SetPipelinedRenderingEnabled),
		SimpleRequestHandler(&SensorAsyncService::RequestSetMaxCamerasPerViewFamily, &UTempoSensorServiceSubsystem::SetMaxCamerasPerViewFamily),
		SimpleRequestHandler(&SensorAsyncService::RequestSetMaxTiledCamerasPerViewFamily, &UTempoSensorServiceSubsystem::SetMaxTiledCamerasPerViewFamily),
		SimpleRequestHandler(&SensorAsyncService::RequestSetMaxGroupedCameraSeparation, &UTempoSensorServiceSubsystem::SetMaxGroupedCameraSeparation)
		);
}

void UTempoSensorServiceSubsystem::SetPipelinedRenderingEnabled(const SetPipelinedRenderingEnabledRequest& Request, const TResponseDelegate<TempoCore::Empty>& ResponseContinuation) const
{
	// Read fresh at every readback barrier, so this takes effect on the next frame with no
	// sensor teardown. Measurements already in flight keep whichever policy they were captured under.
	GetMutableDefault<UTempoSensorsSettings>()->SetPipelinedRendering(Request.enabled());

	ResponseContinuation.ExecuteIfBound(TempoCore::Empty(), grpc::Status_OK);
}

void UTempoSensorServiceSubsystem::SetMaxCamerasPerViewFamily(const SetMaxCamerasPerViewFamilyRequest& Request, const TResponseDelegate<TempoCore::Empty>& ResponseContinuation) const
{
	if (Request.max_cameras() < 0 || Request.max_cameras() > UTempoSensorsSettings::MaxCamerasPerViewFamilyLimit)
	{
		ResponseContinuation.ExecuteIfBound(TempoCore::Empty(), grpc::Status(grpc::StatusCode::INVALID_ARGUMENT,
			std::string(TCHAR_TO_UTF8(*FString::Printf(TEXT("max_cameras must be between 0 and %d"), UTempoSensorsSettings::MaxCamerasPerViewFamilyLimit)))));
		return;
	}

	// Read at every frame's captures, which regroup the cameras when it has changed.
	GetMutableDefault<UTempoSensorsSettings>()->SetMaxCamerasPerViewFamily(Request.max_cameras());

	ResponseContinuation.ExecuteIfBound(TempoCore::Empty(), grpc::Status_OK);
}

void UTempoSensorServiceSubsystem::SetMaxTiledCamerasPerViewFamily(const SetMaxTiledCamerasPerViewFamilyRequest& Request, const TResponseDelegate<TempoCore::Empty>& ResponseContinuation) const
{
	if (Request.max_cameras() < 0 || Request.max_cameras() > UTempoSensorsSettings::MaxCamerasPerViewFamilyLimit)
	{
		ResponseContinuation.ExecuteIfBound(TempoCore::Empty(), grpc::Status(grpc::StatusCode::INVALID_ARGUMENT,
			std::string(TCHAR_TO_UTF8(*FString::Printf(TEXT("max_cameras must be between 0 and %d"), UTempoSensorsSettings::MaxCamerasPerViewFamilyLimit)))));
		return;
	}

	// Read at every frame's captures, which regroup the cameras when it has changed.
	GetMutableDefault<UTempoSensorsSettings>()->SetMaxTiledCamerasPerViewFamily(Request.max_cameras());

	ResponseContinuation.ExecuteIfBound(TempoCore::Empty(), grpc::Status_OK);
}

void UTempoSensorServiceSubsystem::SetMaxGroupedCameraSeparation(const SetMaxGroupedCameraSeparationRequest& Request, const TResponseDelegate<TempoCore::Empty>& ResponseContinuation) const
{
	if (!FMath::IsFinite(Request.max_separation()) || Request.max_separation() < 0.0)
	{
		ResponseContinuation.ExecuteIfBound(TempoCore::Empty(), grpc::Status(grpc::StatusCode::INVALID_ARGUMENT, "max_separation must be finite and not negative"));
		return;
	}

	// Read at every frame's captures, which regroup the cameras when it has changed.
	GetMutableDefault<UTempoSensorsSettings>()->SetMaxGroupedCameraSeparation(QuantityConverter<M2CM>::Convert(Request.max_separation()));

	ResponseContinuation.ExecuteIfBound(TempoCore::Empty(), grpc::Status_OK);
}

void UTempoSensorServiceSubsystem::Initialize(FSubsystemCollectionBase& Collection)
{
	Super::Initialize(Collection);

	// Before the delegates below, which search for sensors, the render thread's included.
	SensorClasses.Reset();
	for (TObjectIterator<UClass> ClassIt; ClassIt; ++ClassIt)
	{
		const UClass* Class = *ClassIt;
		if (Class->HasAnyClassFlags(CLASS_Native) && Class->IsChildOf<UActorComponent>() && Class->ImplementsInterface(UTempoSensorInterface::StaticClass())
			&& !Class->GetSuperClass()->ImplementsInterface(UTempoSensorInterface::StaticClass()))
		{
			SensorClasses.Add(Class);
		}
	}

	FTempoServer::Get().ActivateService<SensorService>(this);

	// OnWorldTickStart is fired before Tick has actually begun, while the world time is still the tick
	// of the last frame. We use this last opportunity, having waited as long as possible, to collect
	// and send all the sensor measurements from the previous frame.
	FWorldDelegates::OnWorldTickStart.AddUObject(this, &UTempoSensorServiceSubsystem::OnWorldTickStart);
	FWorldDelegates::OnWorldTickEnd.AddUObject(this, &UTempoSensorServiceSubsystem::OnWorldTickEnd);

	// Not AddUObject: off the game thread, a UObject delegate pins its object before calling it, which
	// waits for a running garbage collection to end (see PollReadbacks_RenderThread). The list isn't
	// thread-safe and is broadcast on the render thread, so it is changed there too.
	FSimpleDelegate EndFrameRTDelegate = FSimpleDelegate::CreateStatic(
		&UTempoSensorServiceSubsystem::PollReadbacks_RenderThread, TWeakObjectPtr<const UTempoSensorServiceSubsystem>(this));
	EndFrameRTHandle = EndFrameRTDelegate.GetHandle();
	ENQUEUE_RENDER_COMMAND(TempoBindReadbackPoll)(
		[Delegate = MoveTemp(EndFrameRTDelegate)](FRHICommandListImmediate&)
		{
			FCoreDelegates::OnEndFrameRT.Add(Delegate);
		});

	BetweenFramesPollHandle = ATempoWorldSettings::OnBetweenFramesPoll.AddUObject(this, &UTempoSensorServiceSubsystem::OnBetweenFramesPoll);
}

void UTempoSensorServiceSubsystem::Deinitialize()
{
	Super::Deinitialize();

	ATempoWorldSettings::OnBetweenFramesPoll.Remove(BetweenFramesPollHandle);
	ENQUEUE_RENDER_COMMAND(TempoUnbindReadbackPoll)(
		[Handle = EndFrameRTHandle](FRHICommandListImmediate&)
		{
			FCoreDelegates::OnEndFrameRT.Remove(Handle);
		});

	WaitForDecodesInFlight();
	FTempoServer::Get().DeactivateService<SensorService>();
}

void UTempoSensorServiceSubsystem::PollReadbacks_RenderThread(TWeakObjectPtr<const UTempoSensorServiceSubsystem> WeakThis)
{
	// Never wait for a garbage collection here. One that starts while an earlier one's purge is pending,
	// as a level load's can, finishes that purge with the collector's lock held, and the purge waits for
	// the render thread to release the objects' resources: each thread would wait for the other. A poll
	// skipped for a collection is made up by the next one. Holding the lock keeps a collection from
	// starting during the poll.
	const FGCScopeTryGuard GCGuard;
	if (!GCGuard.LockSucceeded())
	{
		return;
	}
	if (const UTempoSensorServiceSubsystem* This = WeakThis.Get())
	{
		This->OnRenderFrameCompleted();
	}
}

void UTempoSensorServiceSubsystem::OnRenderFrameCompleted() const
{
	TRACE_CPUPROFILER_EVENT_SCOPE(TempoSensorsOnRenderFrameCompleted);

	ForEachActiveSensor([](ITempoSensorInterface* Sensor)
	{
		Sensor->OnRenderCompleted();
	});
}

void UTempoSensorServiceSubsystem::OnWorldTickEnd(UWorld* World, ELevelTick TickType, float DeltaSeconds)
{
	if (World != GetWorld() || (World->WorldType != EWorldType::Game && World->WorldType != EWorldType::PIE))
	{
		return;
	}

	SubmitCaptures(World);

	OnCapturesSubmitted.Broadcast();
}

void UTempoSensorServiceSubsystem::FlushMeasurements()
{
	TRACE_CPUPROFILER_EVENT_SCOPE(TempoSensorsFlushMeasurements);
	ForEachActiveSensor([](const ITempoSensorInterface* Sensor)
	{
		Sensor->BlockUntilMeasurementsReady();
	});
	WaitForDecodesInFlight();
	SendCompletedMeasurements();
}

void UTempoSensorServiceSubsystem::SubmitCaptures(UWorld* World)
{
	// Flush all pending component transform updates to the render thread before rendering any sensor.
	// This is the last point in UWorld::Tick where all actor ticks (including TG_LastDemotable and
	// networking) have completed, so transforms are fully settled and velocity vectors will be correct.
	World->SendAllEndOfFrameUpdates();

	bool bWorldRenderingDisabled = false;
	if (const APlayerController* PlayerController = UGameplayStatics::GetPlayerController(World, 0))
	{
		if (const ULocalPlayer* ClientPlayer = PlayerController->GetLocalPlayer())
		{
			if (const UGameViewportClient* ViewportClient = ClientPlayer->ViewportClient)
			{
				bWorldRenderingDisabled = ViewportClient->bDisableWorldRendering;
			}
		}
	}

	// Niagara runs GPU particle simulation ticks only in a render that isn't a scene capture, and only
	// after that render's opaque pass. With the main viewport off nothing renders but our captures, so
	// the ticks queue until Niagara runs them on its own every fx.Niagara.Batcher.TickFlush.MaxQueuedFrames
	// frames (3 by default), and GPU particles hold still in the captures in between. With it on, the
	// engine renders our captures ahead of the main view, whose render runs this frame's ticks, so every
	// capture draws GPU particles where the previous frame's simulation left them: a frame behind
	// everything else (soil in a swinging bucket drawn where the bucket was). Run them before this
	// frame's captures either way. This frame's ticks are already queued: Niagara submits them in
	// OnWorldPostActorTick.
	bool bAnyCapturePending = false;
	ForEachActiveSensor([&bAnyCapturePending](ITempoSensorInterface* Sensor)
	{
		bAnyCapturePending |= Sensor->HasPendingCapture();
	});
	if (bAnyCapturePending)
	{
		if (FNiagaraGpuComputeDispatchInterface* NiagaraDispatch = FNiagaraGpuComputeDispatchInterface::Get(World))
		{
			TRACE_CPUPROFILER_EVENT_SCOPE(TempoSensorsFlushNiagaraGpuTicks);
			NiagaraDispatch->FlushPendingTicks_GameThread();
		}
	}

	// The sensors that render no lighting first (a lidar without color), then the others, each group in
	// its usual order. Such a capture is short on the render thread and the GPU, and a client takes its
	// sweep as soon as it is read back; recorded behind the cameras, it was read back only after every
	// camera's frame. It touches none of the lighting state the cameras' captures share, so what each
	// capture renders, and the order of the cameras among themselves, is unchanged.
	TArray<ITempoSensorInterface*> Sensors;
	TArray<ITempoSensorInterface*> LitSensors;
	ForEachActiveSensor([&Sensors, &LitSensors](ITempoSensorInterface* Sensor)
	{
		(Sensor->RendersLighting() ? LitSensors : Sensors).Add(Sensor);
	});
	Sensors.Append(LitSensors);

	// Poll the readbacks ahead of this frame's captures and behind each one. A fence that signals while
	// the render thread works through the captures is then read back between them. Otherwise a client
	// stepping between frames waits for a between-frames poll, whose command joins the render FIFO
	// behind every capture of this frame, as long as the whole frame takes to encode.
	EnqueueReadbackPoll(Sensors);
	const UTempoSensorsSettings* SensorsSettings = GetDefault<UTempoSensorsSettings>();
	const int32 MaxViewsPerFamily = SensorsSettings->GetMaxCamerasPerViewFamily();
	const int32 MaxTiledCamerasPerFamily = SensorsSettings->GetMaxTiledCamerasPerViewFamily();
	if ((MaxViewsPerFamily >= 2 || MaxTiledCamerasPerFamily >= 2) && World->Scene)
	{
		RenderCapturesGrouped(World->Scene, Sensors, MaxViewsPerFamily, MaxTiledCamerasPerFamily, SensorsSettings->GetMaxGroupedCameraSeparation());
	}
	else
	{
		if (!Groups.IsEmpty() || !LumenSceneOwners.IsEmpty())
		{
			// Grouping was switched off: its atlases go, and every camera traces its own Lumen scene.
			ResetCameraGroups();
		}
		for (ITempoSensorInterface* Sensor : Sensors)
		{
			if (!Sensor->HasPendingCapture())
			{
				continue;
			}
			Sensor->ExecutePendingCapture();
			EnqueueReadbackPoll(Sensors);
		}
	}

	// When the main viewport renders, the engine drains SceneCapturesToUpdateMap itself as part of
	// the main render path, and it does so with a valid MainViewFamily that our components can
	// sync jitter/Lumen state against. Only drain here when world rendering is disabled — otherwise
	// we'd preempt the engine and lose that sync.
	if (!bWorldRenderingDisabled)
	{
		return;
	}

	if (FSceneInterface* Scene = World->Scene)
	{
		USceneCaptureComponent::UpdateDeferredCaptures(Scene);
	}
}

namespace
{
	// Slots in a family's atlas are this far apart in both directions (beyond the view size plus a
	// guard band). Several engine shaders seed blue noise, which repeats every 128 pixels, with the
	// absolute position in the scene textures; with strides that are multiples of 128 every view of
	// a family gets the same blue noise as when rendered alone.
	constexpr int32 GroupSlotAlignment = 128;
	constexpr int32 GroupSlotGuard = 64;
	constexpr int32 GroupAtlasColumns = 2;

	// Multi-tile cameras' tile atlases are blocks of their family's atlas, placed in their order left
	// to right in rows no wider than MaxRowWidth (a wider block gets a row of its own), at offsets
	// aligned like the slots. Returns the extent of the blocks.
	FIntPoint PackBlocks(TConstArrayView<FIntPoint> Sizes, int32 MaxRowWidth, TArray<FIntPoint>* OutOffsets = nullptr)
	{
		FIntPoint Extent = FIntPoint::ZeroValue;
		FIntPoint Cursor = FIntPoint::ZeroValue;
		int32 RowHeight = 0;
		for (const FIntPoint& Size : Sizes)
		{
			if (Cursor.X > 0 && Cursor.X + Size.X > MaxRowWidth)
			{
				Cursor = FIntPoint(0, Cursor.Y + RowHeight);
				RowHeight = 0;
			}
			if (OutOffsets)
			{
				OutOffsets->Add(Cursor);
			}
			Extent = Extent.ComponentMax(Cursor + Size);
			Cursor.X += Align(Size.X + GroupSlotGuard, GroupSlotAlignment);
			RowHeight = FMath::Max(RowHeight, Align(Size.Y + GroupSlotGuard, GroupSlotAlignment));
		}
		return Extent;
	}

	// Packs the blocks with the row width that gives the smallest extent, which is the extent of the
	// family's scene textures: every pixel of it, covered by a block or not, costs GPU memory in each
	// of them. A row can only end after a block, so the widths worth trying are those of the runs of
	// consecutive blocks. The same blocks always pack the same way.
	FIntPoint PackBlocksTightly(TConstArrayView<FIntPoint> Sizes, TArray<FIntPoint>& OutOffsets)
	{
		const int32 MaxDimension = static_cast<int32>(GetMax2DTextureDimension());
		int32 BestRowWidth = TNumericLimits<int32>::Max();
		int64 BestArea = TNumericLimits<int64>::Max();
		bool bBestFits = false;
		for (int32 First = 0; First < Sizes.Num(); ++First)
		{
			int32 RunStart = 0;
			for (int32 Last = First; Last < Sizes.Num(); ++Last)
			{
				const int32 RowWidth = RunStart + Sizes[Last].X;
				RunStart += Align(Sizes[Last].X + GroupSlotGuard, GroupSlotAlignment);
				const FIntPoint Extent = PackBlocks(Sizes, RowWidth);
				const int64 Area = static_cast<int64>(Extent.X) * Extent.Y;
				const bool bFits = Extent.GetMax() <= MaxDimension;
				if ((bFits && !bBestFits) || (bFits == bBestFits && Area < BestArea))
				{
					BestRowWidth = RowWidth;
					BestArea = Area;
					bBestFits = bFits;
				}
			}
		}
		return PackBlocks(Sizes, BestRowWidth, &OutOffsets);
	}

	// Smallest family to form. With exactly two views Lumen keeps one view origin per view, and in
	// 5.8 hardware-ray-traced radiosity then traces the second view's surface cache tiles in that
	// view's ray tracing scene with the first view's translation, offsetting every radiosity ray by
	// the distance between the two cameras, which darkens the second camera's bounce lighting. Families
	// of more than two views take Lumen's single-origin path and are not affected, nor is a pair when
	// radiosity is not hardware ray traced.
	int32 GetMinViewsPerFamily()
	{
		const IConsoleVariable* HardwareRayTracing = IConsoleManager::Get().FindConsoleVariable(TEXT("r.Lumen.HardwareRayTracing"));
		const IConsoleVariable* HardwareRadiosity = IConsoleManager::Get().FindConsoleVariable(TEXT("r.LumenScene.Radiosity.HardwareRayTracing"));
		const bool bHardwareRadiosity = (!HardwareRayTracing || HardwareRayTracing->GetInt() != 0) && (!HardwareRadiosity || HardwareRadiosity->GetInt() != 0);
		return bHardwareRadiosity ? 3 : 2;
	}

	bool ShowFlagsMatch(const FEngineShowFlags& A, const FEngineShowFlags& B)
	{
		for (uint32 Index = 0; Index < FEngineShowFlags::SF_FirstCustom; ++Index)
		{
			if (A.GetSingleFlag(Index) != B.GetSingleFlag(Index))
			{
				return false;
			}
		}
		return A.CustomShowFlags == B.CustomShowFlags;
	}

	// What keeps Camera from rendering in Primary's family, or nullptr. Family-wide settings must
	// agree; per-view ones (pose, projection, post-process, view state, view owner, hidden lists, LOD
	// and view distance) may differ. A and B are the targets the two render into.
	const TCHAR* FindFamilySettingsMismatch(const UTextureRenderTarget2D* A, const UTextureRenderTarget2D* B, const UTempoCamera* Primary, const UTempoCamera* Camera,
		const FTempoCameraPreparedCapture& PrimaryPrepared, const FTempoCameraPreparedCapture& Prepared, double MaxSeparation)
	{
		if (!A || !B)
		{
			return TEXT("one of them has no render target");
		}
		if (A->GetFormat() != B->GetFormat() || A->TargetGamma != B->TargetGamma || A->IsSRGB() != B->IsSRGB())
		{
			return TEXT("their render targets differ in format or gamma");
		}
		if (!FMath::IsNearlyEqual(PrimaryPrepared.ResolutionFraction, Prepared.ResolutionFraction))
		{
			return TEXT("their resolution fractions differ");
		}
		if (!PrimaryPrepared.bColorNeeded || !Prepared.bColorNeeded)
		{
			return TEXT("one of them renders without color");
		}
		if (!ShowFlagsMatch(Primary->ShowFlags, Camera->ShowFlags))
		{
			return TEXT("their show flags differ");
		}
		if (Primary->CompositeMode != Camera->CompositeMode
			|| Primary->bCaptureEveryFrame != Camera->bCaptureEveryFrame
			|| Primary->bAlwaysPersistRenderingState != Camera->bAlwaysPersistRenderingState
			|| Primary->bUseRayTracingIfEnabled != Camera->bUseRayTracingIfEnabled)
		{
			return TEXT("their capture settings differ (composite mode, capture every frame, persistent rendering state or ray tracing)");
		}
		if (!Primary->SceneViewExtensions.IsEmpty() || !Camera->SceneViewExtensions.IsEmpty())
		{
			return TEXT("one of them has scene view extensions");
		}
		if (Primary->IsUnlit() || Camera->IsUnlit())
		{
			return TEXT("one of them is unlit");
		}
		if (FVector::Dist(Primary->GetComponentLocation(), Camera->GetComponentLocation()) > MaxSeparation)
		{
			return TEXT("they are farther apart than MaxGroupedCameraSeparation");
		}
		return nullptr;
	}

	// For single-view cameras, whose views are slots of one size.
	const TCHAR* FindFamilyMismatch(const UTempoCamera* Primary, const UTempoCamera* Camera, const FTempoCameraPreparedCapture& PrimaryPrepared, const FTempoCameraPreparedCapture& Prepared, double MaxSeparation)
	{
		const UTextureRenderTarget2D* A = Primary->GetFinalTextureTarget();
		const UTextureRenderTarget2D* B = Camera->GetFinalTextureTarget();
		if (A && B && (A->SizeX != B->SizeX || A->SizeY != B->SizeY))
		{
			return TEXT("their resolutions differ");
		}
		return FindFamilySettingsMismatch(A, B, Primary, Camera, PrimaryPrepared, Prepared, MaxSeparation);
	}

	// For multi-tile cameras' tile atlases (their sizes may differ: each is its own block).
	const TCHAR* FindTiledFamilyMismatch(const UTempoCamera* Primary, const UTempoCamera* Camera, const FTempoCameraPreparedCapture& PrimaryPrepared, const FTempoCameraPreparedCapture& Prepared, double MaxSeparation)
	{
		if (PrimaryPrepared.bSingleTileFastPath || Prepared.bSingleTileFastPath)
		{
			return TEXT("one of them is not rendering as a multi-tile camera");
		}
		return FindFamilySettingsMismatch(Primary->GetTilesTextureTarget(), Camera->GetTilesTextureTarget(), Primary, Camera, PrimaryPrepared, Prepared, MaxSeparation);
	}

	// A camera on an actor attached to another can share its name with one on the next such actor, so it
	// is named with its actor's.
	FString DescribeCamera(const UTempoCamera* Camera)
	{
		const AActor* Owner = Camera->GetOwner();
		return Owner && Owner->GetAttachParentActor() ? FString::Printf(TEXT("%s of %s"), *Camera->GetSensorName(), *Owner->GetName()) : Camera->GetSensorName();
	}

	FString DescribeCameras(TConstArrayView<UTempoCamera*> Cameras)
	{
		return FString::JoinBy(Cameras, TEXT(", "), &DescribeCamera);
	}

	// The outcomes LogGroupOutcome tells apart.
	enum class EGroupOutcome : uint8
	{
		Formed,
		TooFewCapturing,
		TooFewCompatible,
		Mismatch,
	};
}

UTextureRenderTarget2D* UTempoSensorServiceSubsystem::GetGroupAtlas(int32 GroupId, const UTextureRenderTarget2D* Like, const FIntPoint& Size)
{
	TObjectPtr<UTextureRenderTarget2D>& Atlas = GroupAtlases.FindOrAdd(GroupId);
	if (!Atlas || Atlas->SizeX != Size.X || Atlas->SizeY != Size.Y || Atlas->GetFormat() != Like->GetFormat() || Atlas->TargetGamma != Like->TargetGamma)
	{
		// Same format and gamma as the cameras' own targets: the tonemapper writes the same values
		// into it, and the copy back moves them unchanged.
		Atlas = NewObject<UTextureRenderTarget2D>(this);
		Atlas->TargetGamma = Like->TargetGamma;
		Atlas->bGPUSharedFlag = Like->bGPUSharedFlag;
		Atlas->RenderTargetFormat = Like->RenderTargetFormat;
		Atlas->ClearColor = Like->ClearColor;
		if (Like->OverrideFormat == PF_Unknown)
		{
			Atlas->InitAutoFormat(Size.X, Size.Y);
		}
		else
		{
			// A camera with depth on: four 16-bit channels, which no RenderTargetFormat gives.
			Atlas->InitCustomFormat(Size.X, Size.Y, Like->OverrideFormat, Like->bForceLinearGamma);
		}
		Atlas->UpdateResourceImmediate(true);
	}
	return Atlas;
}

void UTempoSensorServiceSubsystem::SetLumenSceneOwner(UTempoCamera* Camera, FSceneViewStateInterface* Owner)
{
	const FLumenRedirect* Current = LumenSceneOwners.Find(Camera);
	if (!Owner && !Current)
	{
		// Never redirected, and a new view state resolves to its own scene.
		return;
	}

	// View keys, not pointers: a view state recreated since the redirect was set (a tile deactivated
	// and activated again) has a new key, also when it was allocated at the old one's address, and
	// either the camera's or the owner's being new means setting the redirect again.
	FLumenRedirect Wanted;
	Wanted.OwnerKey = Owner ? Owner->GetViewKey() : 0;
	Camera->ForEachViewState([&Wanted](FSceneViewStateInterface* ViewState)
	{
		Wanted.ViewStateKeys.Add(ViewState->GetViewKey());
	});
	if (Current && Current->OwnerKey == Wanted.OwnerKey && Current->ViewStateKeys == Wanted.ViewStateKeys)
	{
		return;
	}

	Camera->ForEachViewState([Owner](FSceneViewStateInterface* ViewState)
	{
		TempoMultiViewCapture::SetLumenSceneOwner(ViewState, ViewState == Owner ? nullptr : Owner);
	});
	if (Owner)
	{
		LumenSceneOwners.Add(Camera, MoveTemp(Wanted));
	}
	else
	{
		LumenSceneOwners.Remove(Camera);
	}
}

void UTempoSensorServiceSubsystem::ResetLumenSceneOwners()
{
	for (const TPair<TWeakObjectPtr<UTempoCamera>, FLumenRedirect>& Pair : LumenSceneOwners)
	{
		if (UTempoCamera* Camera = Pair.Key.Get())
		{
			Camera->ForEachViewState([](FSceneViewStateInterface* ViewState)
			{
				TempoMultiViewCapture::SetLumenSceneOwner(ViewState, nullptr);
			});
		}
	}
	LumenSceneOwners.Reset();
}

FSceneViewStateInterface* UTempoSensorServiceSubsystem::GetGroupLumenOwner(int32 GroupId)
{
	FCameraGroup* Group = Groups.Find(GroupId);
	if (!Group)
	{
		return nullptr;
	}
	// The owner stays the owner for as long as it could render in the group's families, whether or
	// not it captures this frame: its Lumen scene is updated by whichever of the group's renders
	// comes, a family's or one camera's alone, since they all resolve to it.
	UTempoCamera* Owner = Group->LumenOwner.Get();
	const FGroupSlot* Slot = Owner ? GroupSlots.Find(Owner) : nullptr;
	FSceneViewStateInterface* OwnerState = nullptr;
	if (Slot && Slot->Group == GroupId && Owner->IsSingleTileFastPath() != Group->bTiled)
	{
		Owner->ForEachViewState([&OwnerState](FSceneViewStateInterface* ViewState)
		{
			OwnerState = OwnerState ? OwnerState : ViewState;
		});
	}
	if (!OwnerState)
	{
		Group->LumenOwner = nullptr;
	}
	return OwnerState;
}

void UTempoSensorServiceSubsystem::ResetCameraGroups()
{
	GroupSlots.Reset();
	Groups.Reset();
	GroupAtlases.Reset();
	LoggedUngroupedCameras.Reset();
	ResetLumenSceneOwners();
}

uint32 UTempoSensorServiceSubsystem::GetSlotMask(TConstArrayView<UTempoCamera*> Cameras) const
{
	uint32 Mask = 0;
	for (const UTempoCamera* Camera : Cameras)
	{
		if (const FGroupSlot* Slot = GroupSlots.Find(Camera))
		{
			Mask |= 1u << Slot->Slot;
		}
	}
	return Mask;
}

void UTempoSensorServiceSubsystem::LogGroupOutcome(int32 GroupId, uint8 Outcome, uint32 Detail, uint32 SlotMask, TFunctionRef<FString()> Describe)
{
	// Cameras that capture at different rates form a family in some frames and not in others, so
	// each outcome is logged once, not every time the group changes to it.
	FCameraGroup& Group = Groups[GroupId];
	bool bAlreadyLogged = false;
	Group.LoggedOutcomes.Add((static_cast<uint64>(Outcome) << 56) | (static_cast<uint64>(Detail & 0xFFFFFF) << 32) | SlotMask, &bAlreadyLogged);
	if (!bAlreadyLogged)
	{
		UE_LOG(LogTempoSensors, Display, TEXT("Camera grouping: %s cameras of %s (group %d): %s"),
			Group.bTiled ? TEXT("multi-tile") : TEXT("single-view"), *GetNameSafe(Group.Root.Get()), GroupId, *Describe());
	}
}

void UTempoSensorServiceSubsystem::ReleaseGroupSlot(UTempoCamera* Camera)
{
	FGroupSlot Slot;
	if (GroupSlots.RemoveAndCopyValue(Camera, Slot))
	{
		FCameraGroup& Group = Groups[Slot.Group];
		Group.UsedSlots &= ~(1u << Slot.Slot);
		if (Group.First == Camera)
		{
			// PruneCameraGroups gives the group another.
			Group.First = nullptr;
		}
	}
}

TArray<UTempoCamera*> UTempoSensorServiceSubsystem::GetGroupCameras(int32 GroupId) const
{
	TArray<TPair<int32, UTempoCamera*>> BySlot;
	for (const TPair<TWeakObjectPtr<UTempoCamera>, FGroupSlot>& Pair : GroupSlots)
	{
		if (UTempoCamera* Camera = Pair.Value.Group == GroupId ? Pair.Key.Get() : nullptr)
		{
			BySlot.Add({ Pair.Value.Slot, Camera });
		}
	}
	BySlot.Sort([](const TPair<int32, UTempoCamera*>& A, const TPair<int32, UTempoCamera*>& B) { return A.Key < B.Key; });
	TArray<UTempoCamera*> Cameras;
	for (const TPair<int32, UTempoCamera*>& Pair : BySlot)
	{
		Cameras.Add(Pair.Value);
	}
	return Cameras;
}

void UTempoSensorServiceSubsystem::PruneCameraGroups()
{
	// A destroyed camera gives its slot back, and a group none of whose cameras are left goes, with
	// its atlas.
	for (auto It = GroupSlots.CreateIterator(); It; ++It)
	{
		if (!It.Key().IsValid())
		{
			if (FCameraGroup* Group = Groups.Find(It.Value().Group))
			{
				Group->UsedSlots &= ~(1u << It.Value().Slot);
			}
			It.RemoveCurrent();
		}
	}
	for (auto It = Groups.CreateIterator(); It; ++It)
	{
		if (It.Value().UsedSlots == 0)
		{
			GroupAtlases.Remove(It.Key());
			It.RemoveCurrent();
		}
	}
	for (const TPair<TWeakObjectPtr<UTempoCamera>, FGroupSlot>& Pair : GroupSlots)
	{
		// The camera new ones are measured against, when the one that started the group is gone.
		FCameraGroup& Group = Groups[Pair.Value.Group];
		if (!Group.First.IsValid())
		{
			Group.First = Pair.Key;
		}
	}
	for (auto It = LumenSceneOwners.CreateIterator(); It; ++It)
	{
		if (!It.Key().IsValid())
		{
			It.RemoveCurrent();
		}
	}
}

const AActor* UTempoSensorServiceSubsystem::GetGroupRoot(const AActor* Owner)
{
	const AActor* Root = Owner;
	while (const AActor* Parent = Root ? Root->GetAttachParentActor() : nullptr)
	{
		Root = Parent;
	}
	return Root;
}

void UTempoSensorServiceSubsystem::RenderCapturesGrouped(FSceneInterface* Scene, TConstArrayView<ITempoSensorInterface*> Sensors, int32 MaxViews, int32 MaxTiledCameras, double MaxSeparation)
{
	TRACE_CPUPROFILER_EVENT_SCOPE(TempoSensorsRenderCapturesGrouped);
	if (MaxViews != LastMaxViews || MaxTiledCameras != LastMaxTiledCameras || MaxSeparation != LastMaxSeparation)
	{
		// Which cameras a group takes depends on the family size and on how far apart they may be.
		LastMaxViews = MaxViews;
		LastMaxTiledCameras = MaxTiledCameras;
		LastMaxSeparation = MaxSeparation;
		ResetCameraGroups();
		UE_LOG(LogTempoSensors, Display, TEXT("Camera grouping: on for the cameras of one actor, or of actors attached to one, within %.2f m of each other, up to %d single-view cameras per family (MaxCamerasPerViewFamily) and %d multi-tile cameras per family (MaxTiledCamerasPerViewFamily); under 2 is off"),
			MaxSeparation / 100.0, MaxViews, MaxTiledCameras);
	}
	// A camera that switched between the single-tile and the multi-tile path since it was grouped
	// gives up its slot, and joins a group of its new kind below. So does one whose owner was attached
	// to something else since, or detached.
	for (ITempoSensorInterface* Sensor : Sensors)
	{
		UTempoCamera* Camera = Cast<UTempoCamera>(Sensor);
		const FGroupSlot* Slot = Camera ? GroupSlots.Find(Camera) : nullptr;
		if (Slot && (Groups[Slot->Group].bTiled == Camera->IsSingleTileFastPath() || Groups[Slot->Group].Root.Get() != GetGroupRoot(Camera->GetOwner())))
		{
			ReleaseGroupSlot(Camera);
		}
	}
	PruneCameraGroups();

	// A camera keeps its group and slot from frame to frame, so its view keeps its place in the
	// scene textures (its temporal history depends on it). A camera joins the newest group of its
	// root actor (see GetGroupRoot) that has room, if that group's first camera is close enough, or
	// starts a new one.
	// Single-tile cameras and multi-tile cameras group separately: a single-tile camera is one view
	// rendered straight into its final target, a multi-tile camera all of its tiles rendered into its
	// HDR tile atlas.
	TArray<UTempoCamera*> Candidates;
	for (ITempoSensorInterface* Sensor : Sensors)
	{
		UTempoCamera* Camera = Cast<UTempoCamera>(Sensor);
		if (!Camera || !Sensor->HasPendingCapture() || !Camera->GetOwner())
		{
			continue;
		}
		const bool bTiled = !Camera->IsSingleTileFastPath();
		const int32 MaxSlots = bTiled ? MaxTiledCameras : MaxViews;
		if (MaxSlots < 2 || (bTiled && !Camera->GetTilesTextureTarget()))
		{
			bool bAlreadyLogged = false;
			LoggedUngroupedCameras.Add(Camera, &bAlreadyLogged);
			if (!bAlreadyLogged)
			{
				UE_LOG(LogTempoSensors, Display, TEXT("Camera grouping: %s of %s renders alone: it is a %s camera and %s"),
					*Camera->GetSensorName(), *GetNameSafe(Camera->GetOwner()), bTiled ? TEXT("multi-tile") : TEXT("single-view"),
					MaxSlots >= 2 ? TEXT("has no tile atlas yet") : bTiled ? TEXT("MaxTiledCamerasPerViewFamily is under 2") : TEXT("MaxCamerasPerViewFamily is under 2"));
			}
			continue;
		}
		LoggedUngroupedCameras.Remove(Camera);
		if (!GroupSlots.Contains(Camera))
		{
			int32 NewestId = INDEX_NONE;
			for (const TPair<int32, FCameraGroup>& Pair : Groups)
			{
				if (Pair.Key > NewestId && Pair.Value.bTiled == bTiled && Pair.Value.Root.Get() == GetGroupRoot(Camera->GetOwner()))
				{
					NewestId = Pair.Key;
				}
			}
			int32 GroupId = INDEX_NONE;
			FString WhyNotNewest;
			if (const FCameraGroup* Newest = Groups.Find(NewestId))
			{
				const UTempoCamera* First = Newest->First.Get();
				if (FMath::CountBits(Newest->UsedSlots) >= MaxSlots)
				{
					WhyNotNewest = FString::Printf(TEXT(" (group %d has its %d cameras)"), NewestId, MaxSlots);
				}
				else if (!First || FVector::Dist(First->GetComponentLocation(), Camera->GetComponentLocation()) > MaxSeparation)
				{
					WhyNotNewest = FString::Printf(TEXT(" (over %.2f m from %s of group %d)"), MaxSeparation / 100.0, *(First ? DescribeCamera(First) : FString(TEXT("the first camera"))), NewestId);
				}
				else
				{
					GroupId = NewestId;
				}
			}
			if (GroupId == INDEX_NONE)
			{
				GroupId = NextGroupId++;
				FCameraGroup& NewGroup = Groups.Add(GroupId);
				NewGroup.Root = GetGroupRoot(Camera->GetOwner());
				NewGroup.First = Camera;
				NewGroup.bTiled = bTiled;
			}
			// The lowest free slot: one a destroyed camera gave back before a new one.
			FCameraGroup& Group = Groups[GroupId];
			const int32 SlotIndex = FMath::CountTrailingZeros(~Group.UsedSlots);
			Group.UsedSlots |= 1u << SlotIndex;
			GroupSlots.Add(Camera, { GroupId, SlotIndex });
			UE_LOG(LogTempoSensors, Display, TEXT("Camera grouping: %s camera %s of %s %s group %d%s"),
				bTiled ? TEXT("multi-tile") : TEXT("single-view"), *Camera->GetSensorName(), *GetNameSafe(Camera->GetOwner()),
				GroupId == NewestId ? TEXT("joins") : TEXT("starts"), GroupId, *WhyNotNewest);
		}
		Candidates.Add(Camera);
	}

	// The cameras that render in a family this frame: at least GetMinViewsPerFamily of a single-tile
	// group, at least two of a multi-tile group (which RenderTiledFamily checks for enough views).
	const int32 MinViews = GetMinViewsPerFamily();
	TMap<int32, TArray<UTempoCamera*>> Families;
	for (UTempoCamera* Camera : Candidates)
	{
		Families.FindOrAdd(GroupSlots[Camera].Group).Add(Camera);
	}
	for (auto It = Families.CreateIterator(); It; ++It)
	{
		const bool bTiled = Groups[It.Key()].bTiled;
		const int32 MinCameras = bTiled ? 2 : MinViews;
		if (It.Value().Num() < MinCameras)
		{
			const TArray<UTempoCamera*>& Capturing = It.Value();
			LogGroupOutcome(It.Key(), static_cast<uint8>(EGroupOutcome::TooFewCapturing), MinCameras, GetSlotMask(Capturing), [&]()
			{
				return FString::Printf(TEXT("no family, each renders alone: %d of the group's %d cameras captured in a frame (%s) and a family takes %d%s"),
					Capturing.Num(), GetGroupCameras(It.Key()).Num(), *DescribeCameras(Capturing), MinCameras,
					!bTiled && MinCameras > 2 ? TEXT(", not 2, while Lumen radiosity is hardware ray traced") : TEXT(""));
			});
			It.RemoveCurrent();
		}
	}

	// Sensors render in their order, each family through a scene render builder of its own, as every
	// other capture does. A single-tile family renders where its first member comes. A multi-tile
	// family renders where its last member comes: it is the largest render of the frame, so the
	// cameras ordered between its members then reach the GPU ahead of it instead of queueing behind it.
	TSet<int32> Rendered;
	for (ITempoSensorInterface* Sensor : Sensors)
	{
		if (!Sensor->HasPendingCapture())
		{
			continue;
		}
		UTempoCamera* Camera = Cast<UTempoCamera>(Sensor);
		const FGroupSlot* Slot = Camera ? GroupSlots.Find(Camera) : nullptr;
		TArray<UTempoCamera*>* Family = Slot ? Families.Find(Slot->Group) : nullptr;
		// A camera with a slot is not in its group's family when it is not one of this frame's candidates.
		if (!Family || !Family->Contains(Camera))
		{
			if (Camera)
			{
				// One of a group too small to form a family this frame goes on tracing the group's Lumen
				// scene, so that scene does not change with how many of the group capture in a frame.
				// Any other camera traces its own, also one an earlier family render redirected.
				SetLumenSceneOwner(Camera, Slot ? GetGroupLumenOwner(Slot->Group) : nullptr);
			}
			Sensor->ExecutePendingCapture();
			EnqueueReadbackPoll(Sensors);
			continue;
		}
		if (Rendered.Contains(Slot->Group) || (Groups[Slot->Group].bTiled && Camera != Family->Last()))
		{
			continue;
		}
		Rendered.Add(Slot->Group);
		if (Groups[Slot->Group].bTiled)
		{
			RenderTiledFamily(Scene, Slot->Group, *Family, MaxSeparation);
		}
		else
		{
			RenderFamily(Scene, Slot->Group, *Family, MinViews, MaxSeparation);
		}
		EnqueueReadbackPoll(Sensors);
	}
}

void UTempoSensorServiceSubsystem::RenderFamily(FSceneInterface* Scene, int32 GroupId, TConstArrayView<UTempoCamera*> Cameras, int32 MinViews, double MaxSeparation)
{
	struct FMember
	{
		UTempoCamera* Camera = nullptr;
		TUniquePtr<FTempoCameraPreparedCapture> Prepared;
	};
	TArray<FMember> Members;
	for (UTempoCamera* Camera : Cameras)
	{
		if (!Camera->ConsumePendingCapture())
		{
			continue;
		}
		TUniquePtr<FTempoCameraPreparedCapture> Prepared = MakeUnique<FTempoCameraPreparedCapture>();
		if (!Camera->PrepareCapture(*Prepared) || !Prepared->bSingleTileFastPath || Prepared->ViewSetups.Num() != 1)
		{
			continue;
		}
		if (const TCHAR* Mismatch = Members.IsEmpty() ? nullptr : FindFamilyMismatch(Members[0].Camera, Camera, *Members[0].Prepared, *Prepared, MaxSeparation))
		{
			LogGroupOutcome(GroupId, static_cast<uint8>(EGroupOutcome::Mismatch), PointerHash(Mismatch), GetSlotMask({ Members[0].Camera, Camera }), [&]()
			{
				return FString::Printf(TEXT("%s renders alone, not in a family with %s: %s"), *DescribeCamera(Camera), *DescribeCamera(Members[0].Camera), Mismatch);
			});
			// Renders alone, as it would without grouping.
			SetLumenSceneOwner(Camera, nullptr);
			TempoMultiViewCapture::FCaptureSink Immediate;
			Camera->RenderPreparedCapture(*Prepared, Immediate);
			continue;
		}
		Members.Add({ Camera, MoveTemp(Prepared) });
	}
	if (Members.IsEmpty())
	{
		return;
	}

	// Every view of the group resolves to one camera's Lumen scene. A family's Lumen scene update
	// runs on the scene its first view resolves to, so it need not be a member's.
	FSceneViewStateInterface* LumenOwner = GetGroupLumenOwner(GroupId);

	// Members dropped above can leave fewer than a family takes (see GetMinViewsPerFamily); the rest
	// then render alone too.
	TArray<UTempoCamera*> MemberCameras;
	for (const FMember& Member : Members)
	{
		MemberCameras.Add(Member.Camera);
	}
	TUniquePtr<ISceneRenderBuilder> Builder = Members.Num() >= MinViews ? ISceneRenderBuilder::Create(Scene) : nullptr;
	if (!Builder.IsValid())
	{
		if (Members.Num() < MinViews)
		{
			LogGroupOutcome(GroupId, static_cast<uint8>(EGroupOutcome::TooFewCompatible), MinViews, GetSlotMask(MemberCameras), [&]()
			{
				return FString::Printf(TEXT("no family, each renders alone: only %d of the cameras that captured can share one (%s) and a family takes %d"),
					Members.Num(), *DescribeCameras(MemberCameras), MinViews);
			});
		}
		for (FMember& Member : Members)
		{
			SetLumenSceneOwner(Member.Camera, LumenOwner);
			TempoMultiViewCapture::FCaptureSink Immediate;
			Member.Camera->RenderPreparedCapture(*Member.Prepared, Immediate);
		}
		return;
	}
	TempoMultiViewCapture::FCaptureSink Sink(Builder.Get());

	FCameraGroup& Group = Groups[GroupId];
	if (!LumenOwner)
	{
		Group.LumenOwner = Members[0].Camera;
		LumenOwner = Members[0].Prepared->ViewSetups[0].ViewState;
	}

	// The atlas holds the slots the group has given out, not the most it could: its size is the
	// extent of the family's scene textures.
	const UTextureRenderTarget2D* PrimaryTarget = Members[0].Camera->GetFinalTextureTarget();
	const FIntPoint ViewSize(PrimaryTarget->SizeX, PrimaryTarget->SizeY);
	const FIntPoint Stride(
		Align(ViewSize.X + GroupSlotGuard, GroupSlotAlignment),
		Align(ViewSize.Y + GroupSlotGuard, GroupSlotAlignment));
	const int32 NumSlots = 32 - FMath::CountLeadingZeros(Group.UsedSlots);
	const int32 Columns = FMath::Min(GroupAtlasColumns, NumSlots);
	const int32 Rows = FMath::DivideAndRoundUp(NumSlots, GroupAtlasColumns);
	const FIntPoint AtlasSize((Columns - 1) * Stride.X + ViewSize.X, (Rows - 1) * Stride.Y + ViewSize.Y);
	UTextureRenderTarget2D* Atlas = GetGroupAtlas(GroupId, PrimaryTarget, AtlasSize);
	LogGroupOutcome(GroupId, static_cast<uint8>(EGroupOutcome::Formed), GetTypeHash(AtlasSize), GetSlotMask(MemberCameras), [&]()
	{
		return FString::Printf(TEXT("family of %d cameras (%s), rendered at %dx%d"), Members.Num(), *DescribeCameras(MemberCameras), AtlasSize.X, AtlasSize.Y);
	});

	TArray<TempoMultiViewCapture::FViewSetup> Views;
	TArray<TempoMultiViewCapture::FAtlasRectCopy> Copies;
	float MaxExtrapolationFactor = 1.0f;
	for (FMember& Member : Members)
	{
		const int32 SlotIndex = GroupSlots[Member.Camera].Slot;
		const FIntPoint Offset((SlotIndex % GroupAtlasColumns) * Stride.X, (SlotIndex / GroupAtlasColumns) * Stride.Y);
		TempoMultiViewCapture::FViewSetup View = Member.Prepared->ViewSetups[0];
		View.ViewRect += Offset;
		// Each camera keeps its own exposure, as when it renders alone.
		View.ExposureViewState = View.ViewState;
		View.OwnerComponent = Member.Camera;
		Views.Add(View);
		Copies.Add({ View.ViewRect, Member.Camera->GetFinalTextureTarget() });
		SetLumenSceneOwner(Member.Camera, LumenOwner);
		MaxExtrapolationFactor = FMath::Max(MaxExtrapolationFactor, Member.Prepared->MaxExtrapolationFactor);
		Member.Camera->SetCaptureExtensionsActive(*Member.Prepared, true, true);
	}
	{
		// The fog history weight is one setting for the family; members capture together, so their
		// factors only differ when one was just activated.
		TempoMultiViewCapture::FScopedVolumetricFogHistoryRescale ScopedFogHistory(MaxExtrapolationFactor, Builder.Get());
		TempoMultiViewCapture::AddTilesRenderer(*Builder, Scene, Members[0].Camera, Atlas, Views, ESceneCaptureSource::SCS_FinalColorLDR,
			Members[0].Prepared->ResolutionFraction, Copies);
	}
	for (FMember& Member : Members)
	{
		Member.Camera->SetCaptureExtensionsActive(*Member.Prepared, false, true);
		Member.Camera->FinishCapture(*Member.Prepared, Sink);
	}
	Builder->Execute();
}

void UTempoSensorServiceSubsystem::RenderTiledFamily(FSceneInterface* Scene, int32 GroupId, TConstArrayView<UTempoCamera*> Cameras, double MaxSeparation)
{
	struct FMember
	{
		UTempoCamera* Camera = nullptr;
		TUniquePtr<FTempoCameraPreparedCapture> Prepared;
	};
	TArray<FMember> Members;
	TArray<FMember> Alone;
	int32 NumViews = 0;
	for (UTempoCamera* Camera : Cameras)
	{
		if (!Camera->ConsumePendingCapture())
		{
			continue;
		}
		TUniquePtr<FTempoCameraPreparedCapture> Prepared = MakeUnique<FTempoCameraPreparedCapture>();
		if (!Camera->PrepareCapture(*Prepared))
		{
			continue;
		}
		const TCHAR* Mismatch = Prepared->bSingleTileFastPath ? TEXT("it is not rendering as a multi-tile camera")
			: Members.IsEmpty() ? nullptr : FindTiledFamilyMismatch(Members[0].Camera, Camera, *Members[0].Prepared, *Prepared, MaxSeparation);
		if (Mismatch)
		{
			LogGroupOutcome(GroupId, static_cast<uint8>(EGroupOutcome::Mismatch), PointerHash(Mismatch), GetSlotMask({ Camera }), [&]()
			{
				return FString::Printf(TEXT("%s renders alone, not in a family%s: %s"), *DescribeCamera(Camera),
					Members.IsEmpty() ? TEXT("") : *FString::Printf(TEXT(" with %s"), *DescribeCamera(Members[0].Camera)), Mismatch);
			});
			Alone.Add({ Camera, MoveTemp(Prepared) });
			continue;
		}
		NumViews += Prepared->ViewSetups.Num();
		Members.Add({ Camera, MoveTemp(Prepared) });
	}
	for (FMember& Member : Alone)
	{
		// Renders alone, as it would without grouping.
		SetLumenSceneOwner(Member.Camera, nullptr);
		TempoMultiViewCapture::FCaptureSink Immediate;
		Member.Camera->RenderPreparedCapture(*Member.Prepared, Immediate);
	}
	if (Members.IsEmpty())
	{
		return;
	}

	// Too few to form a family (see GetMinViewsPerFamily): each renders alone, still tracing the
	// group's Lumen scene, as one of a group too small to form a family in a frame does.
	TArray<UTempoCamera*> MemberCameras;
	for (const FMember& Member : Members)
	{
		MemberCameras.Add(Member.Camera);
	}
	const int32 MinViews = GetMinViewsPerFamily();
	TUniquePtr<ISceneRenderBuilder> Builder = Members.Num() >= 2 && NumViews >= MinViews ? ISceneRenderBuilder::Create(Scene) : nullptr;
	if (!Builder.IsValid())
	{
		if (Members.Num() < 2 || NumViews < MinViews)
		{
			LogGroupOutcome(GroupId, static_cast<uint8>(EGroupOutcome::TooFewCompatible), NumViews, GetSlotMask(MemberCameras), [&]()
			{
				return FString::Printf(TEXT("no family, each renders alone: only %d of the cameras that captured can share one (%s), with %d tiles between them, and a family takes 2 cameras and %d tiles"),
					Members.Num(), *DescribeCameras(MemberCameras), NumViews, MinViews);
			});
		}
		FSceneViewStateInterface* LumenOwner = GetGroupLumenOwner(GroupId);
		for (FMember& Member : Members)
		{
			SetLumenSceneOwner(Member.Camera, LumenOwner);
			TempoMultiViewCapture::FCaptureSink Immediate;
			Member.Camera->RenderPreparedCapture(*Member.Prepared, Immediate);
		}
		return;
	}

	// Lumen places a family's scene at its first view and updates it for that view alone (a family of
	// more than two views takes its single-origin path), and every view traces it. A camera whose view
	// is not first can differ from its own render where it sees surfaces lit from that scene, so the
	// first camera, whose Lumen scene the group's cameras trace, is the one nearest to all the others:
	// the camera of the group whose farthest fellow is closest (the earliest slot among equals).
	const TArray<UTempoCamera*> GroupCameras = GetGroupCameras(GroupId);
	UTempoCamera* Central = nullptr;
	{
		double BestFarthest = TNumericLimits<double>::Max();
		for (UTempoCamera* Camera : GroupCameras)
		{
			double Farthest = 0.0;
			for (const UTempoCamera* Other : GroupCameras)
			{
				Farthest = FMath::Max(Farthest, FVector::Dist(Camera->GetComponentLocation(), Other->GetComponentLocation()));
			}
			if (Farthest < BestFarthest)
			{
				BestFarthest = Farthest;
				Central = Camera;
			}
		}
	}
	if (const int32 CentralIndex = Members.IndexOfByPredicate([Central](const FMember& Member) { return Member.Camera == Central; }); CentralIndex > 0)
	{
		Members.Swap(0, CentralIndex);
	}
	FCameraGroup& Group = Groups[GroupId];
	if (Central)
	{
		Group.LumenOwner = Central;
	}
	FSceneViewStateInterface* LumenOwner = GetGroupLumenOwner(GroupId);
	if (!LumenOwner)
	{
		Group.LumenOwner = Members[0].Camera;
		LumenOwner = Members[0].Prepared->ViewSetups[0].ViewState;
	}

	// Each camera's tile atlas is one block of the family's atlas, placed by the group's cameras,
	// whether or not they capture this frame, so a camera's block stays where it is: the first camera's
	// at the origin, then the others in slot order.
	TMap<const UTempoCamera*, FIntPoint> Offsets;
	FIntPoint AtlasSize = FIntPoint::ZeroValue;
	{
		TArray<const UTempoCamera*> Order;
		TArray<FIntPoint> Sizes;
		const auto AddBlock = [&Order, &Sizes](const UTempoCamera* Camera)
		{
			if (const UTextureRenderTarget2D* Tiles = Camera ? Camera->GetTilesTextureTarget() : nullptr)
			{
				Order.Add(Camera);
				Sizes.Add(FIntPoint(Tiles->SizeX, Tiles->SizeY));
			}
		};
		AddBlock(Central);
		for (const UTempoCamera* Camera : GroupCameras)
		{
			if (Camera != Central)
			{
				AddBlock(Camera);
			}
		}
		TArray<FIntPoint> BlockOffsets;
		AtlasSize = PackBlocksTightly(Sizes, BlockOffsets);
		for (int32 Index = 0; Index < Order.Num(); ++Index)
		{
			Offsets.Add(Order[Index], BlockOffsets[Index]);
		}
	}
	UTextureRenderTarget2D* Atlas = GetGroupAtlas(GroupId, Members[0].Camera->GetTilesTextureTarget(), AtlasSize);
	LogGroupOutcome(GroupId, static_cast<uint8>(EGroupOutcome::Formed), GetTypeHash(AtlasSize), GetSlotMask(MemberCameras), [&]()
	{
		return FString::Printf(TEXT("family of %d cameras (%s), %d tiles, rendered at %dx%d, first camera %s"),
			Members.Num(), *DescribeCameras(MemberCameras), NumViews, AtlasSize.X, AtlasSize.Y, *DescribeCamera(Members[0].Camera));
	});

	TArray<TempoMultiViewCapture::FViewSetup> Views;
	TArray<TempoMultiViewCapture::FAtlasRectCopy> Copies;
	TArray<FEngineShowFlags> SavedShowFlags;
	float MaxExtrapolationFactor = 1.0f;
	for (FMember& Member : Members)
	{
		const FIntPoint Offset = Offsets.FindRef(Member.Camera);
		// A camera's tiles share its first tile's exposure, as when it renders alone.
		FSceneViewStateInterface* ExposureViewState = Member.Prepared->ViewSetups[0].ViewState;
		for (const TempoMultiViewCapture::FViewSetup& Setup : Member.Prepared->ViewSetups)
		{
			TempoMultiViewCapture::FViewSetup& View = Views.Add_GetRef(Setup);
			View.ViewRect += Offset;
			View.ExposureViewState = ExposureViewState;
			View.OwnerComponent = Member.Camera;
		}
		UTextureRenderTarget2D* Tiles = Member.Camera->GetTilesTextureTarget();
		Copies.Add({ FIntRect(Offset, Offset + FIntPoint(Tiles->SizeX, Tiles->SizeY)), Tiles });
		SetLumenSceneOwner(Member.Camera, LumenOwner);
		MaxExtrapolationFactor = FMath::Max(MaxExtrapolationFactor, Member.Prepared->MaxExtrapolationFactor);
		SavedShowFlags.Add(Member.Camera->ShowFlags);
		Member.Camera->ApplyTileShowFlags();
		Member.Camera->SetCaptureExtensionsActive(*Member.Prepared, true, true);
	}
	{
		TempoMultiViewCapture::FScopedVolumetricFogHistoryRescale ScopedFogHistory(MaxExtrapolationFactor, Builder.Get());
		TempoMultiViewCapture::AddTilesRenderer(*Builder, Scene, Members[0].Camera, Atlas, Views, ESceneCaptureSource::SCS_FinalColorHDR,
			Members[0].Prepared->ResolutionFraction, Copies);
	}
	for (int32 Index = 0; Index < Members.Num(); ++Index)
	{
		Members[Index].Camera->SetCaptureExtensionsActive(*Members[Index].Prepared, false, true);
		Members[Index].Camera->ShowFlags = SavedShowFlags[Index];
	}
	Builder->Execute();

	// Then each camera's stitch, exposure meter, proxy and read, in that order, as when it renders
	// alone. A multi-tile camera renders its proxy at once, not through a sink, so the stitch it
	// reads must already be queued behind the family's render.
	Members.Sort([&Cameras](const FMember& A, const FMember& B) { return Cameras.IndexOfByKey(A.Camera) < Cameras.IndexOfByKey(B.Camera); });
	for (FMember& Member : Members)
	{
		TempoMultiViewCapture::FCaptureSink Immediate;
		Member.Camera->AddStitch(Immediate);
		Member.Camera->FinishCapture(*Member.Prepared, Immediate);
	}
}

void UTempoSensorServiceSubsystem::OnWorldTickStart(UWorld* World, ELevelTick TickType, float DeltaSeconds)
{
	if (World == GetWorld() && (World->WorldType == EWorldType::Game || World->WorldType == EWorldType::PIE))
	{
		// In non-pipelined fixed step mode we block the game thread on any pending measurements.
		// This guarantees they will be sent out in the same frame when they were captured.
		// In pipelined mode we skip this block, allowing images to arrive 1-2 frames late.
		if (GetDefault<UTempoCoreSettings>()->GetTimeMode() == ETimeMode::FixedStep
			&& !GetDefault<UTempoSensorsSettings>()->GetPipelinedRendering())
		{
			TRACE_CPUPROFILER_EVENT_SCOPE(TempoSensorsWaitForMeasurements);
			ForEachActiveSensor([](const ITempoSensorInterface* Sensor)
			{
				Sensor->BlockUntilMeasurementsReady();
			});
		}

		// Finish the writes in flight first, once the between-frames decode tasks have issued theirs. A
		// stream asks for its next measurement only once its last response is written, and this frame's
		// server tick, which would finish them, runs after this send. A readback sent between frames whose write is still in flight, when the wait for the
		// client's next Step times out and this frame runs paused, would otherwise leave the next
		// readback with no request here, and it would be dropped. Only write completions are handled:
		// no new request runs inside the world tick, and a stream's re-invoked handler only registers
		// its next request (see FTempoServer::FinishWrites). It waits as long as the writes take, as the
		// server tick that follows would, up to Tempo.WriteStallTimeoutMs: a client that dropped a
		// stream without cancelling it never accepts its write, and the wait would hold its next Step.
		WaitForDecodesInFlight();
		if (GetDefault<UTempoCoreSettings>()->GetTimeMode() == ETimeMode::FixedStep)
		{
			FTempoServer& Server = FTempoServer::Get();
			if (Server.HasUnflushedWork())
			{
				TRACE_CPUPROFILER_EVENT_SCOPE(TempoSensorsFinishWritesBeforeSend);
				Server.FinishWrites();
			}
		}

		SendCompletedMeasurements();
	}
}

namespace
{
	// Sends every measurement whose readback has completed and waits for the decode tasks, so that
	// the frame's measurements are all on their way when it proceeds.
	void SendMeasurementsAndWait(TConstArrayView<ITempoSensorInterface*> Sensors)
	{
		TRACE_CPUPROFILER_EVENT_SCOPE(TempoSensorsSendMeasurements);
		TArray<TFuture<void>> SendMeasurementsTasks;
		for (ITempoSensorInterface* Sensor : Sensors)
		{
			if (TOptional<TFuture<void>> Future = Sensor->SendMeasurements())
			{
				SendMeasurementsTasks.Add(MoveTemp(Future.GetValue()));
			}
		}
		for (const TFuture<void>& SendMeasurementsTask : SendMeasurementsTasks)
		{
			SendMeasurementsTask.Wait();
		}
		// A sensor whose own decode (launched by the readback watcher or the render thread) was still in
		// flight launched nothing above and returned no future, so wait for that decode too. It is
		// counted in flight in the same critical section that records it for WaitForDecodes, so any
		// decode that held a send back is waited for here.
		for (ITempoSensorInterface* Sensor : Sensors)
		{
			Sensor->WaitForDecodes();
		}
	}
}

void UTempoSensorServiceSubsystem::SendCompletedMeasurements()
{
	TArray<ITempoSensorInterface*> Sensors;
	ForEachActiveSensor([&Sensors](ITempoSensorInterface* Sensor)
	{
		Sensors.Add(Sensor);
	});
	SendMeasurementsAndWait(Sensors);
}

void UTempoSensorServiceSubsystem::WaitForDecodesInFlight()
{
	for (const TPair<TWeakObjectPtr<UActorComponent>, TFuture<void>>& Decode : DecodesInFlight)
	{
		Decode.Value.Wait();
	}
	DecodesInFlight.Empty();
	ForEachActiveSensor([](ITempoSensorInterface* Sensor)
	{
		Sensor->WaitForDecodes();
	});
}

void UTempoSensorServiceSubsystem::OnBetweenFramesPoll(UWorld* World)
{
	if (World != GetWorld())
	{
		return;
	}

	TRACE_CPUPROFILER_EVENT_SCOPE(TempoSensorsBetweenFramesPoll);

	if (BetweenFramesSensorsFrame != GFrameCounter)
	{
		BetweenFramesSensorsFrame = GFrameCounter;
		BetweenFramesSensors.Reset();
		ForEachActiveSensor([this](ITempoSensorInterface* Sensor)
		{
			BetweenFramesSensors.Add(Cast<UActorComponent>(Sensor));
		});
	}

	TArray<ITempoSensorInterface*> Sensors;
	for (const TWeakObjectPtr<UActorComponent>& Component : BetweenFramesSensors)
	{
		if (ITempoSensorInterface* Sensor = Cast<ITempoSensorInterface>(Component.Get()))
		{
			Sensors.Add(Sensor);
		}
	}

	// Readbacks are otherwise polled only at the render thread's end of frame, and a client advancing
	// steps holds the next frame off for many of them. Poll from a render command instead; it is
	// non-blocking, exactly like the end-of-frame poll. Where the readback watcher runs, it reads a
	// fence as it signals and no poll is needed between frames.
	if (!FTempoReadbackWatcher::IsActive() && ReadbackPollsQueued->load() == 0)
	{
		EnqueueReadbackPoll(Sensors);
	}

	// Only sensors with a request waiting. A capture can be taken on a request that an earlier capture's
	// readback then answers, and a stream asks again only once that response is written, so its own
	// readback can complete with no request yet. Sent then, it would be dropped. Kept, it goes to the
	// stream's next request, or to the next game frame's send, so nothing is held past a game frame.
	Sensors.RemoveAll([](const ITempoSensorInterface* Sensor) { return !Sensor->HasPendingMeasurementRequests(); });

	// Launch the decode tasks and go on: they respond from worker threads (the stream's request
	// manager serializes that against the game thread's write completions), and the client's next
	// Step is served while they run instead of after them. One per sensor at a time keeps a stream's
	// responses in read order; a sensor whose previous decode is still running is sent next poll.
	DecodesInFlight.RemoveAll([](const TPair<TWeakObjectPtr<UActorComponent>, TFuture<void>>& Decode) { return Decode.Value.IsReady(); });
	for (ITempoSensorInterface* Sensor : Sensors)
	{
		UActorComponent* Component = Cast<UActorComponent>(Sensor);
		if (DecodesInFlight.ContainsByPredicate([Component](const TPair<TWeakObjectPtr<UActorComponent>, TFuture<void>>& Decode) { return Decode.Key == Component; }))
		{
			continue;
		}
		if (TOptional<TFuture<void>> Future = Sensor->SendMeasurements())
		{
			DecodesInFlight.Emplace(Component, MoveTemp(Future.GetValue()));
		}
	}
}

void UTempoSensorServiceSubsystem::EnqueueReadbackPoll(TConstArrayView<ITempoSensorInterface*> Sensors)
{
	TArray<ITempoSensorInterface*> AwaitingRender;
	for (ITempoSensorInterface* Sensor : Sensors)
	{
		if (Sensor->IsAwaitingRender())
		{
			AwaitingRender.Add(Sensor);
		}
	}
	if (AwaitingRender.IsEmpty())
	{
		return;
	}

	// A sensor is only destroyed after the render thread has drained the commands queued before its
	// destruction began, so the raw pointers outlive this command.
	ReadbackPollsQueued->fetch_add(1);
	ENQUEUE_RENDER_COMMAND(TempoReadbackPoll)(
		[AwaitingRender = MoveTemp(AwaitingRender), Queued = ReadbackPollsQueued](FRHICommandListImmediate& RHICmdList)
		{
			TRACE_CPUPROFILER_EVENT_SCOPE(TempoSensorsReadbackPoll);

			// A fence only reads as complete once the RHI has processed the GPU's completed work.
			// An RHI without an interrupt thread (Vulkan without timeline semaphores or with few
			// task threads) does that only when it submits, and between frames nothing submits.
			// A dispatch always ends in a submit, even with nothing recorded, which processes
			// whatever has completed, so the next poll sees it. It never waits on the GPU.
			RHICmdList.ImmediateFlush(EImmediateFlushType::DispatchToRHIThread);

			for (ITempoSensorInterface* Sensor : AwaitingRender)
			{
				Sensor->OnRenderCompleted();
			}
			Queued->fetch_sub(1);
		});
}

TempoSensors::MeasurementType ToProtoMeasurementType(EMeasurementType ImageType)
{
	switch (ImageType)
	{
	case EMeasurementType::COLOR_IMAGE:
		{
			return TempoSensors::MT_COLOR_IMAGE;
		}
	case EMeasurementType::DEPTH_IMAGE:
		{
			return TempoSensors::MT_DEPTH_IMAGE;
		}
	case EMeasurementType::LABEL_IMAGE:
		{
			return TempoSensors::MT_LABEL_IMAGE;
		}
	case EMeasurementType::LIDAR_SCAN:
		{
			return TempoSensors::MT_LIDAR_SCAN;
		}
	case EMeasurementType::BOUNDING_BOXES:
		{
			return TempoSensors::MT_BOUNDING_BOXES;
		}
	case EMeasurementType::VIDEO:
		{
			return TempoSensors::MT_VIDEO;
		}
	default:
		{
			checkf(false, TEXT("Unhandled measurement type"));
			return TempoSensors::MT_UNKNOWN;
		}
	}
}

void UTempoSensorServiceSubsystem::ForEachActiveSensor(const TFunction<void(ITempoSensorInterface*)>& Callback) const
{
	check(GetWorld());

	// Collected before any callback runs, since a callback may create objects.
	TArray<UObject*> Objects;
	for (const UClass* SensorClass : SensorClasses)
	{
		GetObjectsOfClass(SensorClass, Objects);
	}
	for (UObject* Object : Objects)
	{
		UActorComponent* Component = CastChecked<UActorComponent>(Object);
		if (Component->IsActive() && IsValid(Component) && Component->GetWorld() == GetWorld())
		{
			Callback(CastChecked<ITempoSensorInterface>(Component));
		}
	}
}

void UTempoSensorServiceSubsystem::GetAvailableSensors(const TempoCore::Empty& Request, const TResponseDelegate<TempoSensors::AvailableSensorsResponse>& ResponseContinuation) const
{
	AvailableSensorsResponse Response;

	ForEachActiveSensor([&Response](const ITempoSensorInterface* Sensor)
	{
		auto* AvailableSensor = Response.add_available_sensors();
		AvailableSensor->set_owner(TCHAR_TO_UTF8(*Sensor->GetOwnerName()));
		AvailableSensor->set_name(TCHAR_TO_UTF8(*Sensor->GetSensorName()));
		AvailableSensor->set_rate_hz(Sensor->GetRate());
		for (const EMeasurementType MeasurementType : Sensor->GetMeasurementTypes())
		{
			AvailableSensor->add_measurement_types(ToProtoMeasurementType(MeasurementType));
		}
	});

	ResponseContinuation.ExecuteIfBound(Response, grpc::Status_OK);
}

template <typename RequestType, typename ResponseType>
void UTempoSensorServiceSubsystem::RequestImages(const RequestType& Request, const TResponseDelegate<ResponseType>& ResponseContinuation) const
{
	check(GetWorld());

	TMap<FString, TArray<UTempoCamera*>> OwnersToComponents;
	for (TObjectIterator<UTempoCamera> ComponentIt; ComponentIt; ++ComponentIt)
	{
		if (IsValid(*ComponentIt) && ComponentIt->GetWorld() == GetWorld())
		{
			OwnersToComponents.FindOrAdd(ComponentIt->GetOwnerName()).Add(*ComponentIt);
		}
	}

	const FString RequestedOwnerName(UTF8_TO_TCHAR(Request.owner().c_str()));
	const FString RequestedSensorName(UTF8_TO_TCHAR(Request.sensor().c_str()));

	// If owner name is not specified and only one owner has this sensor name, assume the client wants that owner
	if (RequestedOwnerName.IsEmpty())
	{
		if (OwnersToComponents.IsEmpty())
		{
			ResponseContinuation.ExecuteIfBound(ResponseType(), grpc::Status(grpc::StatusCode::NOT_FOUND, "No sensors found"));
			return;
		}

		UTempoCamera* FoundComponent = nullptr;
		for (const auto& OwnerComponents : OwnersToComponents)
		{
			const TArray<UTempoCamera*>& Components = OwnerComponents.Value;
			for (UTempoCamera* Component : Components)
			{
				if (Component->GetSensorName().Equals(RequestedSensorName, ESearchCase::IgnoreCase))
				{
					if (FoundComponent)
					{
						ResponseContinuation.ExecuteIfBound(ResponseType(), grpc::Status(grpc::StatusCode::FAILED_PRECONDITION, "More than one owner with specified sensor name found, owner name required."));
						return;
					}
					FoundComponent = Component;
				}
			}
		}

		if (!FoundComponent)
		{
			ResponseContinuation.ExecuteIfBound(ResponseType(), grpc::Status(grpc::StatusCode::NOT_FOUND, "Did not find a sensor with the specified name"));
			return;
		}

		FoundComponent->RequestMeasurement(Request, ResponseContinuation);
		return;
	}

	for (const auto& OwnerComponents : OwnersToComponents)
	{
		const FString& OwnerName = OwnerComponents.Key;
		const TArray<UTempoCamera*>& Components = OwnerComponents.Value;
		if (OwnerName.Equals(RequestedOwnerName, ESearchCase::IgnoreCase))
		{
			for (UTempoCamera* Component : Components)
			{
				if (Component->GetSensorName().Equals(RequestedSensorName, ESearchCase::IgnoreCase))
				{
					Component->RequestMeasurement(Request, ResponseContinuation);
					return;
				}
			}
		}
	}

	ResponseContinuation.ExecuteIfBound(ResponseType(), grpc::Status(grpc::StatusCode::NOT_FOUND, "Did not find a sensor with the specified owner and name"));
	return;
}

void UTempoSensorServiceSubsystem::StreamColorImages(const TempoSensors::ColorImageRequest& Request, const TResponseDelegate<TempoSensors::ColorImage>& ResponseContinuation) const
{
	RequestImages<TempoSensors::ColorImageRequest, TempoSensors::ColorImage>(Request, ResponseContinuation);
}

void UTempoSensorServiceSubsystem::StreamDepthImages(const TempoSensors::DepthImageRequest& Request, const TResponseDelegate<TempoSensors::DepthImage>& ResponseContinuation) const
{
	RequestImages<TempoSensors::DepthImageRequest, TempoSensors::DepthImage>(Request, ResponseContinuation);
}

void UTempoSensorServiceSubsystem::StreamLabelImages(const TempoSensors::LabelImageRequest& Request, const TResponseDelegate<TempoSensors::LabelImage>& ResponseContinuation) const
{
	RequestImages<TempoSensors::LabelImageRequest, TempoSensors::LabelImage>(Request, ResponseContinuation);
}

void UTempoSensorServiceSubsystem::StreamBoundingBoxes(const TempoSensors::BoundingBoxesRequest& Request, const TResponseDelegate<TempoSensors::BoundingBoxes>& ResponseContinuation) const
{
	RequestImages<TempoSensors::BoundingBoxesRequest, TempoSensors::BoundingBoxes>(Request, ResponseContinuation);
}

void UTempoSensorServiceSubsystem::StreamVideo(const TempoSensors::VideoRequest& Request, const TResponseDelegate<TempoSensors::VideoFrame>& ResponseContinuation) const
{
	RequestImages<TempoSensors::VideoRequest, TempoSensors::VideoFrame>(Request, ResponseContinuation);
}

void UTempoSensorServiceSubsystem::StreamLidarScans(const TempoSensors::LidarScanRequest& Request, const TResponseDelegate<TempoSensors::LidarScanSegment>& ResponseContinuation) const
{
	check(GetWorld());

	TMap<FString, TArray<UTempoLidar*>> OwnersToComponents;
	for (TObjectIterator<UTempoLidar> ComponentIt; ComponentIt; ++ComponentIt)
	{
		if (IsValid(*ComponentIt) && ComponentIt->GetWorld() == GetWorld())
		{
			OwnersToComponents.FindOrAdd(ComponentIt->GetOwnerName()).Add(*ComponentIt);
		}
	}

	const FString RequestedOwnerName(UTF8_TO_TCHAR(Request.owner().c_str()));
	const FString RequestedSensorName(UTF8_TO_TCHAR(Request.sensor().c_str()));

	// If owner name is not specified and only one owner has this sensor name, assume the client wants that owner
	if (RequestedOwnerName.IsEmpty())
	{
		if (OwnersToComponents.IsEmpty())
		{
			ResponseContinuation.ExecuteIfBound(LidarScanSegment(), grpc::Status(grpc::StatusCode::NOT_FOUND, "No sensors found"));
			return;
		}

		UTempoLidar* FoundComponent = nullptr;
		for (const auto& OwnerComponents : OwnersToComponents)
		{
			const TArray<UTempoLidar*>& Components = OwnerComponents.Value;
			for (UTempoLidar* Component : Components)
			{
				if (Component->GetSensorName().Equals(RequestedSensorName, ESearchCase::IgnoreCase))
				{
					if (FoundComponent)
					{
						ResponseContinuation.ExecuteIfBound(LidarScanSegment(), grpc::Status(grpc::StatusCode::FAILED_PRECONDITION, "More than one owner with specified sensor name found, owner name required."));
						return;
					}
					FoundComponent = Component;
				}
			}
		}

		if (!FoundComponent)
		{
			ResponseContinuation.ExecuteIfBound(LidarScanSegment(), grpc::Status(grpc::StatusCode::NOT_FOUND, "Did not find a sensor with the specified name"));
			return;
		}

		FoundComponent->RequestMeasurement(Request, ResponseContinuation);
		return;
	}

	for (const auto& OwnerComponents : OwnersToComponents)
	{
		const FString& OwnerName = OwnerComponents.Key;
		const TArray<UTempoLidar*>& Components = OwnerComponents.Value;
		if (OwnerName.Equals(RequestedOwnerName, ESearchCase::IgnoreCase))
		{
			for (UTempoLidar* Component : Components)
			{
				if (Component->GetSensorName().Equals(RequestedSensorName, ESearchCase::IgnoreCase))
				{
					Component->RequestMeasurement(Request, ResponseContinuation);
					return;
				}
			}
		}
	}

	ResponseContinuation.ExecuteIfBound(LidarScanSegment(), grpc::Status(grpc::StatusCode::NOT_FOUND, "Did not find a sensor with the specified owner and name"));
}
