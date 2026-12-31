// Copyright Tempo Simulation, LLC. All Rights Reserved

#include "TempoSceneCaptureComponent2D.h"

#include "TempoSensors.h"
#include "TempoSensorsSettings.h"

#include "TempoSensors/Common.pb.h"

#include "TempoCoreSettings.h"
#include "TempoCoreUtils.h"
#include "TempoWorldSettings.h"

#include <cmath>

#include "Engine/TextureRenderTarget2D.h"
#include "Kismet/GameplayStatics.h"
#include "TextureResource.h"
// ISceneRenderBuilder is only forward-declared by RendererInterface.h. ScenePrivate.h below defines
// it transitively, but that include is gated on RHI_RAYTRACING, so on platforms without ray tracing
// (e.g. Mac) the type would be incomplete at the AddRenderCommand call in UpdateSceneCaptureContents.
#include "SceneRenderBuilderInterface.h"

#if RHI_RAYTRACING
#if PLATFORM_WINDOWS
// An upstream include leaks the Win32 Interlocked* macros, which mangle
// FPlatformAtomics::InterlockedIncrement -> ::_InterlockedIncrement inside RenderCore headers
// (RenderTargetPool.h) that ScenePrivate.h transitively pulls in. Allow+Hide is a no-op pair
// that re-asserts and then clears those macros, so ScenePrivate.h parses against the real
// FPlatformAtomics API.
#include "Windows/AllowWindowsPlatformAtomics.h"
#include "Windows/HideWindowsPlatformAtomics.h"
#endif
// Included ahead of the `#define private public` below (ScenePrivate.h pulls it in transitively, so
// without this it would be parsed with access flipped for this TU). Needed for
// FRDGBuilder::WaitForAsyncExecuteTask — see EnsureRayTracingReadbackBuffersExpanded.
#include "RenderGraphBuilder.h"
// Hack to get access to private members of FRayTracingScene. See comment in UpdateSceneCaptureContents for more detail.
// The macro must be undef'd after the parse — leaving it active flips access on every
// `private:` section parsed later in the unity TU (e.g. the protobuf-generated Sensors.pb.h
// pulled in by TempoSensorServiceSubsystem.cpp), which changes MSVC name mangling and
// produces LNK2019 mismatches against the corresponding .pb.cc TUs.
#define private public
#include "RayTracing/RayTracingScene.h"
#include "ScenePrivate.h"
#undef private
#endif

void FTextureRead::CopyToStaging_RenderThread(FRHICommandListImmediate& RHICmdList, FTextureRenderTargetResource* Source)
{
	TRACE_CPUPROFILER_EVENT_SCOPE(TempoSensorsStagingCopy);
	check(IsInRenderingThread());

	FRHITexture* SourceTexture = Source->GetRenderTargetTexture();
	RHICmdList.Transition(FRHITransitionInfo(SourceTexture, ERHIAccess::Unknown, ERHIAccess::CopySrc));
	RHICmdList.CopyTexture(SourceTexture, StagingTexture, FRHICopyTextureInfo());

	RenderFence = RHICreateGPUFence(TEXT("TempoSensorsRenderFence"));
	RHICmdList.WriteGPUFence(RenderFence);

	if (FTempoReadbackWatcher::IsActive())
	{
		FTempoReadbackWatcher::Watch(AsShared());
	}
}

void FTextureRead::EnqueueStagingCopy(TSharedPtr<FTextureRead> Read, FTextureRenderTargetResource* Source)
{
	ENQUEUE_RENDER_COMMAND(TempoSensorsStagingCopy)(
		[Read = MoveTemp(Read), Source](FRHICommandListImmediate& RHICmdList)
		{
			Read->CopyToStaging_RenderThread(RHICmdList, Source);
		});
}

bool FTextureRead::StagingMatches(const FRHITexture* Staging, const FIntPoint& ImageSize, int32 PixelBytes)
{
	if (!Staging)
	{
		return false;
	}
	const int32 StagingPixelBytes = GPixelFormats[Staging->GetFormat()].BlockBytes;
	const FIntPoint StagingExtent = Staging->GetSizeXY();
	return StagingPixelBytes == PixelBytes && StagingExtent.X >= ImageSize.X && StagingExtent.Y >= ImageSize.Y;
}

void FTextureRead::CopyStagingSurface(FRHICommandListImmediate& RHICmdList, FRHITexture* Staging, FRHIGPUFence* Fence, uint8* Dst, const FIntPoint& ImageSize, int32 PixelBytes)
{
	check(IsInRenderingThread() || FTempoReadbackWatcher::IsInWatcherThread());

	// Note: SurfaceWidth may be larger than ImageSize.X due to GPU row alignment padding.
	// We must copy row-by-row to account for this pitch difference.
	void* OutBuffer;
	int32 SurfaceWidth, SurfaceHeight;
	{
		// Everything that waits on the GPU is inside this scope, and nothing else is. Mapping
		// with an unsignaled fence submits the pending GPU work and blocks until it completes,
		// on every RHI we ship (Metal submits and blocks until idle, Vulkan flushes the RHI
		// thread, D3D12 waits on the fence), so this does not depend on the fence having been
		// polled first, only on the copy having been dispatched: a polled fence means it has
		// run, and ReadAllAwaitingBlocking flushes once for its whole batch. Traced separately
		// from the copy below so a profile distinguishes time spent waiting for the GPU from
		// time spent moving bytes — they respond to completely different fixes. On the readback
		// watcher's thread the fence has signalled, so the map neither submits nor blocks.
		TRACE_CPUPROFILER_EVENT_SCOPE(TempoSensorsTextureReadMap);

		GDynamicRHI->RHIMapStagingSurface(Staging, Fence, OutBuffer, SurfaceWidth, SurfaceHeight, RHICmdList.GetGPUMask().ToIndex());
	}
	const int64 SrcPitch = static_cast<int64>(SurfaceWidth) * PixelBytes;
	const int64 DstPitch = static_cast<int64>(ImageSize.X) * PixelBytes;

	// Copy in parallel over bands of rows. This runs on the render thread inside OnEndFrameRT,
	// once per sensor per frame, so a single-threaded copy of a whole frame (~16 MB for a 1080p
	// camera with depth) sits directly on the render thread's critical path. Small reads (a
	// lidar slice is a few hundred KB) get fewer bands, down to one.
	const int32 NumRows = ImageSize.Y;
	const int32 NumBands = ComputeRowBands(GTextureReadCopyRowBands, NumRows, DstPitch, GTextureReadCopyMinBytesPerBand);
	const uint8* const SrcBase = static_cast<const uint8*>(OutBuffer);
	{
		TRACE_CPUPROFILER_EVENT_SCOPE(TempoSensorsTextureReadCopy);
		ParallelFor(NumBands, [=](int32 Band)
		{
			const int32 BeginRow = static_cast<int32>(static_cast<int64>(NumRows) * Band / NumBands);
			const int32 EndRow = static_cast<int32>(static_cast<int64>(NumRows) * (Band + 1) / NumBands);
			if (SrcPitch == DstPitch)
			{
				// No row padding, so the band's rows are contiguous in both buffers: one copy.
				FMemory::Memcpy(Dst + BeginRow * DstPitch, SrcBase + BeginRow * SrcPitch,
					(EndRow - BeginRow) * DstPitch);
			}
			else
			{
				for (int32 Row = BeginRow; Row < EndRow; ++Row)
				{
					FMemory::Memcpy(Dst + Row * DstPitch, SrcBase + Row * SrcPitch, DstPitch);
				}
			}
		});
	}
	if (IsInRenderingThread())
	{
		RHICmdList.UnmapStagingSurface(Staging);
	}
	else
	{
		// What the render-thread path does on the RHIs the watcher runs on.
		GDynamicRHI->RHIUnmapStagingSurface(Staging, RHICmdList.GetGPUMask().ToIndex());
	}
}

void FTextureRead::ExtractMeasurementHeader(float TransmissionTime, TempoSensors::MeasurementHeader* MeasurementHeaderOut) const
{
	MeasurementHeaderOut->set_sequence_id(SequenceId);
	MeasurementHeaderOut->set_capture_time_s(CaptureTime);
	MeasurementHeaderOut->set_transmission_time_s(TransmissionTime);
	MeasurementHeaderOut->set_owner(TCHAR_TO_UTF8(*OwnerName));
	MeasurementHeaderOut->set_sensor(TCHAR_TO_UTF8(*SensorName));
	const FVector SensorLocation = QuantityConverter<CM2M, L2R>::Convert(SensorTransform.GetLocation());
	const FRotator SensorRotation = QuantityConverter<Deg2Rad, L2R>::Convert(SensorTransform.Rotator());
	MeasurementHeaderOut->mutable_capture_transform()->mutable_location()->set_x(SensorLocation.X);
	MeasurementHeaderOut->mutable_capture_transform()->mutable_location()->set_y(SensorLocation.Y);
	MeasurementHeaderOut->mutable_capture_transform()->mutable_location()->set_z(SensorLocation.Z);
	MeasurementHeaderOut->mutable_capture_transform()->mutable_rotation()->set_p(SensorRotation.Pitch);
	MeasurementHeaderOut->mutable_capture_transform()->mutable_rotation()->set_r(SensorRotation.Roll);
	MeasurementHeaderOut->mutable_capture_transform()->mutable_rotation()->set_y(SensorRotation.Yaw);
	// Unitless, so unconverted.
	const FVector SensorScale = SensorTransform.GetScale3D();
	MeasurementHeaderOut->mutable_capture_transform()->mutable_scale()->set_x(SensorScale.X);
	MeasurementHeaderOut->mutable_capture_transform()->mutable_scale()->set_y(SensorScale.Y);
	MeasurementHeaderOut->mutable_capture_transform()->mutable_scale()->set_z(SensorScale.Z);
}

UTempoSceneCaptureComponent2D::UTempoSceneCaptureComponent2D()
{
	PrimaryComponentTick.bStartWithTickEnabled = false;
	ShowFlags.SetAntiAliasing(false);
	ShowFlags.SetMotionBlur(false);
	bCaptureEveryFrame = false;
	bCaptureOnMovement = false;
	bTickInEditor = false;
	bAlwaysPersistRenderingState = true;
}

void UTempoSceneCaptureComponent2D::OnRegister()
{
	Super::OnRegister();

#if WITH_EDITORONLY_DATA
	if (ProxyMeshComponent)
	{
		ProxyMeshComponent->SetVisibility(false);
	}
#endif
}

void UTempoSceneCaptureComponent2D::Activate(bool bReset)
{
	Super::Activate(bReset);

	if (UTempoCoreUtils::IsGameWorld(this))
	{
		InitRenderTarget();
		if (ShouldManageOwnTimer())
		{
			RestartCaptureTimer();
		}
	}
}

void UTempoSceneCaptureComponent2D::Deactivate()
{
	Super::Deactivate();

	if (UTempoCoreUtils::IsGameWorld(this))
	{
		GetWorld()->GetTimerManager().ClearTimer(TimerHandle);
		TextureReadQueue.Empty();
	}
}

// FRayTracingScene's StatsReadback / FeedbackReadback are fixed-size rings (MaxReadbackBuffers, 4
// by default). The main viewport doesn't overrun them, but running many scene captures per frame
// does — FinishTracingFeedback in particular writes unconditionally without checking
// `< MaxReadbackBuffers` (see the TODO in RayTracingScene.cpp), so an in-flight readback gets
// overwritten and EnqueueCopy / Lock later trips. Expand the rings to a configurable size.
//
// All FRayTracingScene state lives on the render thread; the expansion must happen there too. We
// enqueue a render command rather than mutating from the game thread. The change persists for the
// FScene's lifetime and the hack is idempotent — repeated calls early-return once the rings are
// already at the target size. It MUST run before any ray-tracing scene render this frame: the
// engine indexes the ring with the FScene's (now-expanded) MaxReadbackBuffers, so a render that
// slips in before the expansion runs against the default ring of 4 and overruns immediately. The
// camera's multi-view tile path renders via its own FSceneRenderer and never reaches
// UpdateSceneCaptureContents, so it calls this directly from RenderCapture before RenderTiles.
void UTempoSceneCaptureComponent2D::EnsureRayTracingReadbackBuffersExpanded(FSceneInterface* Scene)
{
#if RHI_RAYTRACING
	if (!Scene)
	{
		return;
	}

	const UTempoSensorsSettings* TempoSensorsSettings = GetDefault<UTempoSensorsSettings>();
	if (TempoSensorsSettings && TempoSensorsSettings->GetRayTracingSceneReadbackBuffersOverrunWorkaroundEnabled())
	{
		const uint32 NewMaxReadbackBuffers = TempoSensorsSettings->GetRayTracingSceneMaxReadbackBuffersOverride();
		FSceneInterface* SceneCapture = Scene;
		ENQUEUE_RENDER_COMMAND(TempoExpandRayTracingReadbackBuffers)(
			[SceneCapture, NewMaxReadbackBuffers](FRHICommandListImmediate&)
			{
				FRayTracingScene* RayTracingScene = &SceneCapture->GetRenderScene()->RayTracingScene;

				// SetNum below reallocates rings that the engine hands out interior references to:
				// FinishStats' readback pass captures `&StatsReadback[Index]` by reference
				// (RayTracingScene.cpp:879) and, under the default r.RDG.ParallelExecute=2, runs on a
				// task worker the render thread never joins (RenderGraphBuilder.cpp:598). Join those
				// tasks first so we can't move the ring out from under a pass that is mid-flight. Only
				// the first call per FScene reaches the SetNum, so this wait is paid once.
				FRDGBuilder::WaitForAsyncExecuteTask();

				if (RayTracingScene->MaxReadbackBuffers < NewMaxReadbackBuffers)
				{
					// MaxReadbackBuffers is declared `const uint32`; bypass via offsetof. The
					// original write was one byte, which only happened to work for small values on
					// little-endian — write the full uint32 here.
					const size_t MaxReadbackBuffersOffset = offsetof(FRayTracingScene, MaxReadbackBuffers);
					*reinterpret_cast<uint32*>(reinterpret_cast<char*>(RayTracingScene) + MaxReadbackBuffersOffset) = NewMaxReadbackBuffers;
				}
				const uint32 PrevStatsReadbackBuffersSize = RayTracingScene->StatsReadback.Num();
				if (PrevStatsReadbackBuffersSize < NewMaxReadbackBuffers)
				{
					RayTracingScene->StatsReadback.SetNum(NewMaxReadbackBuffers);
					for (uint32 Index = PrevStatsReadbackBuffersSize; Index < NewMaxReadbackBuffers; ++Index)
					{
						RayTracingScene->StatsReadback[Index].ReadbackBuffer = new FRHIGPUBufferReadback(TEXT("FRayTracingScene::StatsReadbackBuffer"));
						// Don't preset MaxNumViews here — FinishStats sets it at enqueue time
						// (RayTracingScene.cpp:884), and the GT-time value of ActiveViews.GetMaxIndex()
						// can be INDEX_NONE (-1) which becomes 0xFFFFFFFF and overflows the read-side
						// size calc if the entry is ever Lock'd before being written.
					}
				}

				const uint32 PrevFeedbackReadbackBuffersSize = RayTracingScene->FeedbackReadback.Num();
				if (PrevFeedbackReadbackBuffersSize < NewMaxReadbackBuffers)
				{
					RayTracingScene->FeedbackReadback.SetNum(NewMaxReadbackBuffers);
					for (uint32 Index = PrevFeedbackReadbackBuffersSize; Index < NewMaxReadbackBuffers; ++Index)
					{
						RayTracingScene->FeedbackReadback[Index].GeometryHandleReadbackBuffer = new FRHIGPUBufferReadback(TEXT("FRayTracingScene::FeedbackReadbackBuffer::GeometryHandles"));
						RayTracingScene->FeedbackReadback[Index].GeometryCountReadbackBuffer = new FRHIGPUBufferReadback(TEXT("FRayTracingScene::FeedbackReadbackBuffer::GeometryCount"));
					}
				}
			});
	}
#endif
}

// FRayTracingScene::EndFrame (RayTracingScene.cpp:1177 in 5.7) releases the readback rings whenever
// bUsedThisFrame is false — ReleaseReadbackBuffers / ReleaseFeedbackReadbackBuffers `delete` every
// FRHIGPUBufferReadback and empty the arrays (:1275, :1288), without regard for StatsReadbackNumPending.
//
// bUsedThisFrame is set only in FRayTracingScene::Update (:229) and cleared at the end of every
// EndFrame(), and EndFrame() runs once per scene-render group (SceneRendering.cpp:4957, inside
// CleanupViewFamilies_RenderThread) — so it means "did THIS render use ray tracing", not "this frame".
// A sensor that renders without ray tracing (the depth-only lidar: bUseRayTracingIfEnabled = false plus
// DynamicGlobalIlluminationMethod/ReflectionMethod forced to None per view) therefore tears down rings
// that another render on the same FScene — the main viewport, which builds the ray tracing scene every
// frame under r.RayTracing=True with Lumen hardware ray tracing — still has readback passes pending
// against. Those passes hold `&StatsReadback[Index]` by reference (RayTracingScene.cpp:879) and execute
// on a task worker the render thread never joins (RenderGraphBuilder.cpp:598, ERDGPassTaskMode::Async
// under the default r.RDG.ParallelExecute=2). The result is a use-after-free in
// FRHIGPUBufferReadback::EnqueueCopy: `this` is still mapped but Fence reads as null, so the first
// statement, Fence->Clear(), faults on a virtual call through nullptr. A live readback can never have a
// null Fence — the constructor always assigns one (RHIGPUReadback.h:25) — which is how the freed object
// is identifiable in the crash dump.
//
// Setting bUsedThisFrame makes EndFrame skip the release for the render we are about to issue. The
// engine clears the flag itself at the end of that EndFrame(), so nothing leaks into later frames; this
// is not a permanent pin. It must be enqueued BEFORE the render command that performs the capture so it
// lands ahead of that render's EndFrame().
//
// Trade-off: FRayTracingScene stops releasing its pooled per-view buffers and GeometriesToBuild on
// renders where ray tracing genuinely goes unused, i.e. we retain some render memory rather than free
// memory that is still in flight. Disable via bEnableRayTracingSceneReadbackBuffersReleaseWorkaround.
//
// This is distinct from the ring expansion above, which addresses ring OVERRUN (a slot being reused
// while its copy is in flight). Expanding the ring does not help here: the whole ring is deleted, so a
// ring of 128 just means 128 deletions instead of 4.
//
// Verified against 5.7 and 5.9. bUsedThisFrame is engine-private state; re-diff FRayTracingScene on any engine
// bump (a rename surfaces as a compile error here, not as silent breakage).
void UTempoSceneCaptureComponent2D::PinRayTracingSceneUsedThisFrame(FSceneInterface* Scene)
{
#if RHI_RAYTRACING
	if (!Scene)
	{
		return;
	}

	const UTempoSensorsSettings* TempoSensorsSettings = GetDefault<UTempoSensorsSettings>();
	if (!TempoSensorsSettings || !TempoSensorsSettings->GetRayTracingSceneReadbackBuffersReleaseWorkaroundEnabled())
	{
		return;
	}

	FSceneInterface* SceneCapture = Scene;
	ENQUEUE_RENDER_COMMAND(TempoPinRayTracingSceneUsedThisFrame)(
		[SceneCapture](FRHICommandListImmediate&)
		{
			if (FScene* RenderScene = SceneCapture->GetRenderScene())
			{
				RenderScene->RayTracingScene.bUsedThisFrame = true;
			}
		});
#endif
}

void UTempoSceneCaptureComponent2D::UpdateSceneCaptureContents(FSceneInterface* Scene, ISceneRenderBuilder& SceneRenderBuilder)
{
	StagingRing.WaitForInit();

	EnsureRayTracingReadbackBuffersExpanded(Scene);
	PinRayTracingSceneUsedThisFrame(Scene);

	if (!TextureTarget)
	{
		return;
	}

	if (TextureTarget->SizeX != SizeXY.X || TextureTarget->SizeY != SizeXY.Y)
	{
		InitRenderTarget();
		return;
	}

	const FTextureRenderTargetResource* RenderTarget = TextureTarget->GameThread_GetRenderTargetResource();
	if (!ensureMsgf(RenderTarget && RenderTarget->IsInitialized(), TEXT("RenderTarget was not initialized. Skipping capture.")))
	{
		return;
	}

	if (ShouldManageOwnReadback())
	{
		if (!ensureMsgf(StagingRing.IsValid(TextureTarget->GetFormat()), TEXT("StagingTextures were not valid or did not match the RenderTarget format. Skipping capture.")))
		{
			return;
		}

		const int32 MaxTextureQueueSize = GetMaxTextureQueueSize();
		while (MaxTextureQueueSize > 0 && TextureReadQueue.Num() >= MaxTextureQueueSize)
		{
			UE_LOG(LogTempoSensors, Warning, TEXT("Fell behind while reading frames from sensor %s. Evicting oldest frame."), *GetName());
			TextureReadQueue.EvictOldest();
		}
	}

	Super::UpdateSceneCaptureContents(Scene, SceneRenderBuilder);

	if (!ShouldManageOwnReadback())
	{
		return;
	}

	SequenceId++;

	TSharedPtr<FTextureRead> NewRead(MakeTextureRead());
	NewRead->StagingTexture = AcquireNextStagingTexture();

	// The staging copy is queued at capture time, behind this capture's render. Copying at read
	// time instead would pick up whatever the render target holds when the read eventually runs,
	// which with several captures in flight is a later frame than the one this read was created for.
	FTextureRenderTargetResource* RenderTargetResource = TextureTarget->GameThread_GetRenderTargetResource();
#if ENGINE_MAJOR_VERSION == 5 && ENGINE_MINOR_VERSION < 6
	// Super::UpdateSceneCaptureContents enqueued the render itself, so a plain render command lands
	// behind it.
	FTextureRead::EnqueueStagingCopy(NewRead, RenderTargetResource);
#else
	// Super::UpdateSceneCaptureContents only added a renderer to the builder; the render is enqueued
	// when the caller (CaptureScene) executes the builder. A render command enqueued directly here
	// would run before that render and copy the previous capture's pixels, so go through the
	// builder, which interleaves this behind the renderer it already holds.
	SceneRenderBuilder.AddRenderCommand([NewRead, RenderTargetResource](FRHICommandListImmediate& RHICmdList)
	{
		NewRead->CopyToStaging_RenderThread(RHICmdList, RenderTargetResource);
	});
#endif

	TextureReadQueue.Enqueue(MoveTemp(NewRead));
}

bool UTempoSceneCaptureComponent2D::IsAnyReadAwaitingRender() const
{
	return TextureReadQueue.IsAnyAwaitingRender();
}

void UTempoSceneCaptureComponent2D::ReadNextIfAvailable()
{
	if (!TextureReadQueue.IsAnyAwaitingRender())
	{
		return;
	}

	const bool bShouldBlock = GetDefault<UTempoCoreSettings>()->GetTimeMode() == ETimeMode::FixedStep
		&& !GetDefault<UTempoSensorsSettings>()->GetPipelinedRendering();

	TextureReadQueue.ReadAllAvailable(bShouldBlock);
}

void UTempoSceneCaptureComponent2D::BlockUntilNextReadComplete() const
{
	TextureReadQueue.BlockUntilNextReadComplete();
}

TSharedPtr<FTextureRead> UTempoSceneCaptureComponent2D::DequeueIfReadComplete()
{
	return TextureReadQueue.DequeueIfReadComplete();
}

TOptional<int32> UTempoSceneCaptureComponent2D::SequenceIDOfNextCompleteRead() const
{
	return TextureReadQueue.SequenceIdOfNextCompleteRead();
}

bool UTempoSceneCaptureComponent2D::NextReadComplete() const
{
	return TextureReadQueue.NextReadComplete();
}

void UTempoSceneCaptureComponent2D::CreateOrResizeDistortionMapTexture(UTexture2D*& OutTexture, const FIntPoint& TextureSizeXY)
{
	if (TextureSizeXY.X <= 0 || TextureSizeXY.Y <= 0)
	{
		return;
	}

	// 16-bit UNORM rather than fp16: the UVs span [0, 1], where fp16's step near 1.0 (1/2048) misplaces
	// samples by up to half a pixel at 1080p (a geometric error K cannot reduce), while UNORM's 1/65535 is
	// uniform across the range and still filterable on every RHI. RG holds the render UV and B the
	// pixel's coverage (1 where it has a render point, 0 where it has none); A is unused. See
	// FillDistortionMap for why coverage needs its own channel.
	OutTexture = UTexture2D::CreateTransient(TextureSizeXY.X, TextureSizeXY.Y, PF_R16G16B16A16_UNORM);
	OutTexture->CompressionSettings = TC_HDR;
	OutTexture->Filter = TF_Bilinear;
	OutTexture->AddressX = TA_Clamp;
	OutTexture->AddressY = TA_Clamp;
	OutTexture->SRGB = 0;
	// No UpdateResource() here — the caller (e.g. FillDistortionMap) writes BulkData and then
	// calls UpdateResource. Initializing the resource here would race: BeginInitResource queues
	// a render-thread InitRHI that reads via FBulkData::GetCopy, while the game thread is about
	// to Lock the same BulkData to write the distortion map. Concurrent Lock + GetCopy mutates
	// FBulkData internals and corrupts the heap, producing intermittent tbbmalloc crashes.
}

void UTempoSceneCaptureComponent2D::ApplyDistortionMapToMaterial(UMaterialInstanceDynamic* MaterialInstance, UTexture2D* DistortionMap)
{
	if (MaterialInstance && DistortionMap)
	{
		MaterialInstance->SetTextureParameterValue(FName("DistortionMap"), DistortionMap);
	}
}

void UTempoSceneCaptureComponent2D::FillDistortionMap(UTexture2D* DistortionMap, const FLensModel& Model, const FIntPoint& OutputSizeXY,
	const FDistortionRenderConfig& Config, const FVector2D& PrincipalPoint)
{
	if (!DistortionMap || OutputSizeXY.X <= 0 || OutputSizeXY.Y <= 0)
	{
		return;
	}

	FTexture2DMipMap& Mip = DistortionMap->GetPlatformData()->Mips[0];
	uint16* MipData = static_cast<uint16*>(Mip.BulkData.Lock(LOCK_READ_WRITE));

	if (!MipData)
	{
		Mip.BulkData.Unlock();
		return;
	}

	// Optical center for pixel-to-normalized conversion. PrincipalPoint is a normalized offset from
	// the image center, so (0,0) keeps the legacy width/2, height/2 center.
	const FVector2D OutputCenter = OpticalCenterPixels(OutputSizeXY, PrincipalPoint);
	const double OutputCx = OutputCenter.X;
	const double OutputCy = OutputCenter.Y;

	// UV linearly spans [TanLeft, TanRight] and [TanTop, TanBottom]. For symmetric frustums
	// (TanLeft = -TanRight) this reduces to the legacy formula Render*FRender / RenderSize + 0.5.
	const double InvTanWidth = 1.0 / (Config.TanRight - Config.TanLeft);
	const double InvTanHeight = 1.0 / (Config.TanBottom - Config.TanTop);

	// The PPM samples this map bilinearly at the render's resolution, UpsamplingFactor times the
	// output's, so it blends neighboring texels. Pixels with no render point (beyond a fisheye
	// model's domain, or behind the tile's camera) therefore can't be flagged with a reserved UV:
	// a blend with a real UV would land on wrong scene content. Instead coverage (B) carries the
	// flag, blending into an anti-aliased mask, and an uncovered texel takes the mean UV of its
	// covered neighbors so blends across the boundary stay at its edge.
	const int32 NumTexels = OutputSizeXY.X * OutputSizeXY.Y;
	TArray<FVector2D> UVs;
	UVs.SetNumUninitialized(NumTexels);
	TBitArray<> Covered(false, NumTexels);
	for (int V = 0; V < OutputSizeXY.Y; ++V)
	{
		const double OutputY = (V + 0.5 - OutputCy) / Config.FOutput;
		for (int U = 0; U < OutputSizeXY.X; ++U)
		{
			const double OutputX = (U + 0.5 - OutputCx) / Config.FOutput;
			const int32 Index = V * OutputSizeXY.X + U;
			FVector2D Render;
			if (Model.TryOutputToRender(OutputX, OutputY, Render) && Config.RenderPointToFrustum(Render, Render))
			{
				UVs[Index] = FVector2D((Render.X - Config.TanLeft) * InvTanWidth, (Render.Y - Config.TanTop) * InvTanHeight);
				Covered[Index] = true;
			}
		}
	}

	const auto ToUNorm = [](double Value)
	{
		return static_cast<uint16>(FMath::RoundToInt(FMath::Clamp(Value, 0.0, 1.0) * 65535.0));
	};
	for (int V = 0; V < OutputSizeXY.Y; ++V)
	{
		uint16* Row = &MipData[V * OutputSizeXY.X * 4];
		for (int U = 0; U < OutputSizeXY.X; ++U)
		{
			const int32 Index = V * OutputSizeXY.X + U;
			FVector2D UV = FVector2D::ZeroVector;
			if (Covered[Index])
			{
				UV = UVs[Index];
			}
			else
			{
				int32 NumNeighbors = 0;
				for (int DV = -1; DV <= 1; ++DV)
				{
					for (int DU = -1; DU <= 1; ++DU)
					{
						const int NU = U + DU;
						const int NV = V + DV;
						if (NU >= 0 && NU < OutputSizeXY.X && NV >= 0 && NV < OutputSizeXY.Y && Covered[NV * OutputSizeXY.X + NU])
						{
							UV += UVs[NV * OutputSizeXY.X + NU];
							++NumNeighbors;
						}
					}
				}
				if (NumNeighbors > 0)
				{
					UV /= NumNeighbors;
				}
			}
			Row[U * 4 + 0] = ToUNorm(UV.X);
			Row[U * 4 + 1] = ToUNorm(UV.Y);
			Row[U * 4 + 2] = Covered[Index] ? 65535 : 0;
			Row[U * 4 + 3] = 0;
		}
	}

	Mip.BulkData.Unlock();
	DistortionMap->UpdateResource();
}

void UTempoSceneCaptureComponent2D::InitRenderTarget()
{
	if (SizeXY.X == 0 || SizeXY.Y == 0)
	{
		return;
	}

	TextureTarget = NewObject<UTextureRenderTarget2D>(this);

	TextureTarget->TargetGamma = GetDefault<UTempoSensorsSettings>()->GetSceneCaptureGamma();
	TextureTarget->RenderTargetFormat = RenderTargetFormat;
	TextureTarget->bGPUSharedFlag = true;
	if (PixelFormatOverride == EPixelFormat::PF_Unknown)
	{
		TextureTarget->InitAutoFormat(SizeXY.X, SizeXY.Y);
	}
	else
	{
		TextureTarget->InitCustomFormat(SizeXY.X, SizeXY.Y, PixelFormatOverride, true);
	}

	if (!ShouldManageOwnReadback())
	{
		// Outer owner manages staging and readback; nothing else for us to do here.
		InitDistortionMap();
		return;
	}

	AllocateStagingTextures(TextureTarget->SizeX, TextureTarget->SizeY, TextureTarget->GetFormat());

	// Any pending texture reads might have the wrong pixel format.
	TextureReadQueue.Empty();

	InitDistortionMap();
}

int32 UTempoSceneCaptureComponent2D::GetNumStagingTextures() const
{
	// At least as many as the max texture queue size, so each in-flight read gets its own.
	const int32 MaxQueueSize = GetMaxTextureQueueSize();
	return FMath::Max(2, MaxQueueSize > 0 ? MaxQueueSize + 1 : 2);
}

void UTempoSceneCaptureComponent2D::AllocateStagingTextures(int32 SizeX, int32 SizeY, EPixelFormat PixelFormat)
{
	StagingRing.Allocate(GetName(), GetNumStagingTextures(), SizeX, SizeY, PixelFormat);
}

void FTempoStagingTextureRing::Allocate(const FString& NameBase, int32 NumTextures, int32 SizeX, int32 SizeY, EPixelFormat PixelFormat)
{
	check(IsInGameThread());

	// Wait for any previous staging texture init render command to complete before modifying
	// Textures, since the render command accesses the array via raw pointer.
	InitFence.Wait();

	{
		FScopeLock Lock(&Mutex);
		if (NumTextures != Textures.Num())
		{
			Textures.SetNum(NumTextures);
			NextIndex = 0;
		}
	}

	struct FInitStagingContext {
		FString NameBase;
		int32 SizeX;
		int32 SizeY;
		EPixelFormat PixelFormat;
		int32 NumTextures;
		TArray<FTextureRHIRef>* StagingTextures;
		FCriticalSection* StagingTexturesMutex;
	};

	FInitStagingContext Context = {
		NameBase,
		SizeX,
		SizeY,
		PixelFormat,
		NumTextures,
		&Textures,
		&Mutex
	};

	ENQUEUE_RENDER_COMMAND(InitTempoSceneCaptureStagingTextures)(
		[Context](FRHICommandListImmediate& RHICmdList)
		{
			constexpr ETextureCreateFlags TexCreateFlags = ETextureCreateFlags::Shared | ETextureCreateFlags::CPUReadback;

			for (int32 I = 0; I < Context.NumTextures; ++I)
			{
				// FRHITextureCreateDesc::DebugName is a non-owning const TCHAR*, so the
				// backing string must outlive the CreateTexture call below. Keep it in a
				// named local rather than a temporary that dies at the end of this statement.
				const FString DebugName = FString::Printf(TEXT("%s StagingTexture %d"), *Context.NameBase, I);
				const FRHITextureCreateDesc Desc =
					FRHITextureCreateDesc::Create2D(*DebugName)
					.SetExtent(Context.SizeX, Context.SizeY)
					.SetFormat(Context.PixelFormat)
					.SetFlags(TexCreateFlags);

				{
					FScopeLock StagingTexturesLock(Context.StagingTexturesMutex);
#if ENGINE_MAJOR_VERSION == 5 && ENGINE_MINOR_VERSION >= 8
					// RHICreateTexture with an implied immediate command list was deprecated in 5.8.
					(*Context.StagingTextures)[I] = RHICmdList.CreateTexture(Desc);
#else
					(*Context.StagingTextures)[I] = RHICreateTexture(Desc);
#endif
				}
			}
		});

	InitFence.BeginFence();
}

void FTempoStagingTextureRing::Release()
{
	check(IsInGameThread());
	InitFence.Wait();
	FScopeLock Lock(&Mutex);
	Textures.Empty();
	NextIndex = 0;
}

void FTempoStagingTextureRing::WaitForInit()
{
	check(IsInGameThread());
	InitFence.Wait();
}

FTextureRHIRef FTempoStagingTextureRing::AcquireNext()
{
	// Allocate recreates the staging textures on the render thread asynchronously and only
	// BeginFence()s. Block here until that completes so we never hand out a slot still holding a
	// previous-generation texture. Otherwise a capture built against the new ImageSize/PixelType (e.g.
	// after a SizeXY resize or the lidar's 8B->16B color-mode format change) could be paired with a
	// stale, smaller staging texture, and FTextureRead::Read's staging-surface memcpy would over-read
	// and crash in _platform_memmove. UpdateSceneCaptureContents already waits before its own readback;
	// the tiled RenderCapture paths reach staging acquisition only through here, so this one wait covers
	// every caller. Must run on the game thread (all callers do).
	check(IsInGameThread());
	InitFence.Wait();
	check(Textures.Num() > 0);
	const FTextureRHIRef& Texture = Textures[NextIndex];
	NextIndex = (NextIndex + 1) % Textures.Num();
	return Texture;
}

bool FTempoStagingTextureRing::IsValid(EPixelFormat PixelFormat)
{
	check(IsInGameThread());
	InitFence.Wait();
	return Textures.Num() > 0 && Textures[0].IsValid() && Textures[0]->IsValid() && Textures[0]->GetFormat() == PixelFormat;
}

float GetTimerPeriod(float RateHz)
{
	// Don't allow a negative or zero rate.
	return 1.0 / FMath::Max(UE_KINDA_SMALL_NUMBER, RateHz);
}

namespace
{
// When a newly started capture timer is first due, from now.
//
// In FixedStep, at the next multiple of the period in sim time, so that every sensor at a rate
// captures on the same steps, and in every run. A period of a whole number of steps is counted in
// those steps, so it lands on its step exactly, whatever the rate's float holds. That holds only when
// the timer is set from its own callback: FTimerManager holds a timer set before it has ticked in a
// frame (while paused, between frames) pending, and starts counting its delay only once its next tick
// has added that tick's delta, so a timer started there first fires a game frame late. So
// OnCaptureTimerFired re-arms the timer this way on every firing, and from that first firing on,
// captures follow the grid wherever the timer was started. Otherwise, one period from now.
//
// Either way, the float just below that delay. FTimerManager fires a timer only once it is strictly
// overdue, and its clock and a timer's expiries are sums of the same floats (frame deltas and the
// period), so a timer due exactly on a frame, as one is whenever its period is a whole number of
// frames, would fire a frame late, every period. One float below breaks that tie exactly. A period
// that is not a whole number of frames in float (a rate float can't hold exactly) makes no such
// guarantee, since its expiries drift against the frames regardless.
float GetFirstCaptureDelay(const UWorld* World, float RateHz)
{
	const float TimerPeriod = GetTimerPeriod(RateHz);
	double FirstDelay = TimerPeriod;

	const UTempoCoreSettings* CoreSettings = GetDefault<UTempoCoreSettings>();
	const ATempoWorldSettings* WorldSettings = Cast<ATempoWorldSettings>(World->GetWorldSettings());
	if (WorldSettings && World->IsGameWorld() && CoreSettings->GetTimeMode() == ETimeMode::FixedStep)
	{
		// The timer clock advances by whole game frames, so count from the current game frame's start:
		// part-way through one, sim time has moved over steps the timer clock hasn't yet.
		const int32 StepsPerSecond = CoreSettings->GetSimulatedStepsPerSecond();
		const int32 StepsIntoGameFrame = WorldSettings->GetStepsIntoGameFrame();
		const uint64 Steps = WorldSettings->GetFixedStepsCount() - StepsIntoGameFrame;
		const double Now = World->GetTimeSeconds() - static_cast<double>(StepsIntoGameFrame) / StepsPerSecond;
		const double Rate = FMath::Max<double>(UE_KINDA_SMALL_NUMBER, RateHz);

		const double PeriodSteps = StepsPerSecond / Rate;
		const int64 WholePeriodSteps = FMath::RoundToInt64(PeriodSteps);
		if (WholePeriodSteps >= 1 && FMath::IsNearlyEqual(PeriodSteps, static_cast<double>(WholePeriodSteps), PeriodSteps * 1.e-6))
		{
			// In whole steps, exactly. Through the rate's float, the multiple this timer just fired on can
			// come out a hair short of itself, which a floor would count as still ahead, and the timer
			// would fire again on the very next frame.
			const uint64 PeriodStepsCount = static_cast<uint64>(WholePeriodSteps);
			const uint64 NextSteps = (Steps / PeriodStepsCount + 1) * PeriodStepsCount;
			FirstDelay = static_cast<double>(NextSteps) / StepsPerSecond - Now;
		}
		else
		{
			const double NextPeriod = FMath::FloorToDouble(static_cast<double>(Steps) * Rate / StepsPerSecond) + 1.0;
			FirstDelay = NextPeriod / Rate - Now;
			// A multiple that falls on a step can come out a hair short of it, as above; a thousandth of a
			// step is the slack. Right after switching to FixedStep, when sim time is still off the step
			// grid, a period shorter than a step can also put that multiple behind it.
			while (FirstDelay <= 1.e-3 / StepsPerSecond)
			{
				FirstDelay += 1.0 / Rate;
			}
		}
	}

	return std::nextafter(static_cast<float>(FirstDelay), 0.0f);
}
}

void UTempoSceneCaptureComponent2D::RestartCaptureTimer()
{
	UWorld* World = GetWorld();
	if (!World)
	{
		return;
	}
	World->GetTimerManager().SetTimer(TimerHandle, this, &UTempoSceneCaptureComponent2D::OnCaptureTimerFired, GetTimerPeriod(RateHz), true, GetFirstCaptureDelay(World, RateHz));
}

void UTempoSceneCaptureComponent2D::OnCaptureTimerFired()
{
	OnCaptureTimer();

	UWorld* World = GetWorld();
	if ((World->IsGameWorld() && GetDefault<UTempoCoreSettings>()->GetTimeMode() == ETimeMode::FixedStep)
		|| !FMath::IsNearlyEqual(World->GetTimerManager().GetTimerRate(TimerHandle), GetTimerPeriod(RateHz)))
	{
		RestartCaptureTimer();
	}
}

void UTempoSceneCaptureComponent2D::OnCaptureTimer()
{
	if (!HasPendingRequests())
	{
		return;
	}

	bool bWorldRenderingDisabled = false;
	if (const APlayerController* PlayerController = UGameplayStatics::GetPlayerController(GetWorld(), 0))
	{
		if (const ULocalPlayer* ClientPlayer = PlayerController->GetLocalPlayer())
		{
			if (const UGameViewportClient* ViewportClient = ClientPlayer->ViewportClient)
			{
				bWorldRenderingDisabled = ViewportClient->bDisableWorldRendering;
			}
		}
	}

	// If world rendering is enabled, we'll capture the scene with the main render. Otherwise, we'll capture it now.
	if (bWorldRenderingDisabled)
	{
		CaptureScene();
	}
	else
	{
		CaptureSceneDeferred();
	}
}

FTextureRHIRef UTempoSceneCaptureComponent2D::AcquireNextStagingTexture()
{
	return StagingRing.AcquireNext();
}
