// Copyright Tempo Simulation, LLC. All Rights Reserved

#include "TempoLidar.h"

#include "TempoSensors.h"
#include "TempoActorLabeler.h"
#include "TempoSensorsConstants.h"

#include "TempoConversion.h"
#include "TempoCoreUtils.h"
#include "TempoCustomDepthSkipViewExtension.h"
#include "TempoLidarParticipatingMediaViewExtension.h"
#include "TempoMotionVectorRewarpViewExtension.h"
#include "TempoMultiViewCapture.h"

#include "TempoSensors/Common.pb.h"
#include "TempoSensors/Lidar.pb.h"

#include "TempoSensorsSettings.h"
#include "TempoSensorsTypes.h"
#include "TempoSensorsUtils.h"

#include "Components/ExponentialHeightFogComponent.h"
#include "Components/LocalFogVolumeComponent.h"
#include "Engine/TextureRenderTarget2D.h"
#include "Kismet/GameplayStatics.h"
#include "Materials/MaterialInstanceDynamic.h"
#include "Math/PerspectiveMatrix.h"
#include "RenderingThread.h"
#include "SceneViewExtension.h"
#include "TextureResource.h"
#include "UObject/UObjectIterator.h"

namespace
{
	constexpr int32 LeftTileIndex = 0;
	constexpr int32 CenterTileIndex = 1;
	constexpr int32 RightTileIndex = 2;
}

UTempoLidar::UTempoLidar()
{
	PrimaryComponentTick.bCanEverTick = true;
	MeasurementTypes = { EMeasurementType::LIDAR_SCAN };
	bAutoActivate = true;

	// The lidar primary is never itself captured (it exists only as a container for family-level
	// settings the multi-view helper reads: ShowFlags, hide/show lists, view owner, etc.). Still,
	// match the tile-era CaptureSource so the atlas format is PF_A16B16G16R16 / LDR-compatible.
	CaptureSource = ESceneCaptureSource::SCS_FinalColorLDR;
	RenderTargetFormat = ETextureRenderTargetFormat::RTF_RGBA16f;
	PixelFormatOverride = EPixelFormat::PF_A16B16G16R16;

	// Disable as many unnecessary rendering features as possible for the tile family render.
	OptimizeShowFlagsForNoColor(ShowFlags);
	bUseRayTracingIfEnabled = false;
}

namespace
{
	bool AnyRequestsColor(const TArray<FLidarScanRequest>& Requests)
	{
		for (const FLidarScanRequest& Req : Requests)
		{
			if (Req.Request.include_color())
			{
				return true;
			}
		}
		return false;
	}

	TAutoConsoleVariable<bool> CVarLidarDepthOnly(
		TEXT("Tempo.Lidar.DepthOnly"), true,
		TEXT("Whether a lidar whose clients read neither labels nor reflectivities stops rendering after the depth pass. ")
		TEXT("Turns r.SceneCapture.DepthPrepassOptimization on when it first does."),
		ECVF_Default);

	bool NeedsMaterials(const FLidarScanRequest& Req)
	{
		return !Req.Request.exclude_reflectivities() || !Req.Request.exclude_labels() || Req.Request.include_color();
	}

	bool AnyNeedsMaterials(const TArray<FLidarScanRequest>& Requests)
	{
		return Requests.ContainsByPredicate(&NeedsMaterials);
	}

	// Calls Visitor with the shared read as its own type.
	template <typename VisitorType>
	auto VisitSharedRead(const FTextureRead& Read, VisitorType&& Visitor)
	{
		FTextureRead& Mutable = const_cast<FTextureRead&>(Read);
		const FName Type = Read.GetType();
		if (Type == TEXT("LidarColorShared"))
		{
			return Visitor(static_cast<TLidarSharedTextureRead<FLidarPixelWithColor>&>(Mutable));
		}
		if (Type == TEXT("LidarDepthOnlyShared"))
		{
			return Visitor(static_cast<TLidarSharedTextureRead<FLidarPixelDepthOnly>&>(Mutable));
		}
		return Visitor(static_cast<TLidarSharedTextureRead<FLidarPixel>&>(Mutable));
	}

	bool AnyRequestsLabels(const TArray<FLidarScanRequest>& Requests)
	{
		for (const FLidarScanRequest& Req : Requests)
		{
			if (!Req.Request.exclude_labels())
			{
				return true;
			}
		}
		return false;
	}
}

TOptional<TFuture<void>> UTempoLidar::SendMeasurements()
{
	TOptional<TFuture<void>> Future;

	// Reads the readback watcher already launched (LaunchDecodeForRead_AnyThread) are done with.
	TextureReadQueue.PopLaunchedReads();

	// Snapshot color demand before draining, mirroring TempoCamera's bDepthEnabled flow: if all
	// pending requests opt out of color, we should flip back off. The post-drain queue may be
	// empty so we have to read color intent here.
	bool bHadColorRequests;
	bool bHadRequests;
	bool bHadMaterialsRequests;
	{
		FScopeLock RequestsLock(&RequestsMutex);
		bHadColorRequests = AnyRequestsColor(PendingRequests) || bColorRequestedSinceSend;
		bColorRequestedSinceSend = false;
		bHadRequests = !PendingRequests.IsEmpty() || bAnsweredSinceSend;
		bAnsweredSinceSend = false;
		bHadMaterialsRequests = AnyNeedsMaterials(PendingRequests) || bMaterialsRequestedSinceSend;
		bMaterialsRequestedSinceSend = false;
		LastSendTimeSeconds = GetWorld()->GetTimeSeconds();
	}

	if (TextureReadQueue.NextReadComplete())
	{
		// The readback watcher launches decodes too (LaunchDecodeForRead_AnyThread). Both check that
		// none is in flight, take the read and the requests, and count the decode in flight under
		// RequestsMutex, so the segments of one sweep never cross another's.
		FScopeLock RequestsLock(&RequestsMutex);
		TSharedPtr<FTextureRead> TextureRead = DecodesInFlight->load() == 0 ? TextureReadQueue.DequeueIfReadComplete() : nullptr;
		if (TextureRead)
		{
			TArray<FLidarScanRequest> Requests = TakeRequestsAnsweredBy_Locked(*TextureRead);
			Future = DecodeAndRespond_Locked(MoveTemp(TextureRead), MoveTemp(Requests), GetWorld()->GetTimeSeconds());
		}
	}

	// Toggle color mode based on client intent. Use the pre-drain snapshot OR'd with any new
	// requests pending (either newly arrived during this function or left over because the last
	// read couldn't satisfy them).
	bool bColorNeeded;
	bool bMaterialsNeeded;
	{
		FScopeLock RequestsLock(&RequestsMutex);
		bColorNeeded = bHadColorRequests || AnyRequestsColor(PendingRequests);
		bMaterialsNeeded = bHadMaterialsRequests || AnyNeedsMaterials(PendingRequests);
	}
	if (bColorNeeded)
	{
		FramesWithoutColor = 0;
		if (!bColorEnabled)
		{
			SetColorEnabled(true);
		}
	}
	else
	{
		// Debounce the OFF transition: a streaming client briefly has no request pending between
		// receiving a response and re-issuing the next request. Flipping off on that gap and back
		// on the next frame races the RT/staging swap on the render thread (the previous
		// UpdateResource may not have completed) and corrupts in-flight reads.
		//
		// Count engine frames, not calls: between frames, while a client advances steps, this runs
		// every millisecond or so with no frame passing.
		if (LastFrameWithoutColor != GFrameCounter)
		{
			LastFrameWithoutColor = GFrameCounter;
			++FramesWithoutColor;
		}
		if (bColorEnabled && FramesWithoutColor >= ColorOffDebounceFrames)
		{
			SetColorEnabled(false);
		}
	}

	// The same for materials, except that a lidar nobody is streaming keeps the mode it has.
	if (bMaterialsNeeded || bColorEnabled || !CanRenderDepthOnly())
	{
		FramesWithoutMaterials = 0;
		SetDepthOnly(false);
	}
	else if (bHadRequests)
	{
		if (LastFrameWithoutMaterials != GFrameCounter)
		{
			LastFrameWithoutMaterials = GFrameCounter;
			++FramesWithoutMaterials;
		}
		// Switching drops the reads in flight, and a client that waits for each step's sweep would wait
		// forever for one of those. So switch only with none, or else at a later call, in any frame.
		if (FramesWithoutMaterials >= MaterialsOffDebounceFrames && TextureReadQueue.Num() == 0)
		{
			SetDepthOnly(true);
		}
	}

	// Take the opportunity to apply any reconfigure that was detected earlier but had to be
	// deferred because reads were still in flight.
	TryApplyPendingReconfigure();

	return Future;
}

bool UTempoLidar::HasDetectedParameterChange() const
{
	return HorizontalFOV != HorizontalFOV_Internal
		|| VerticalFOV != VerticalFOV_Internal
		|| HorizontalBeams != HorizontalBeams_Internal
		|| VerticalBeams != VerticalBeams_Internal
		|| BeamDivergence != BeamDivergence_Internal
		|| SamplingStrategy != SamplingStrategy_Internal
		|| BeamCalibration != BeamCalibration_Internal
		|| bSimulateParticipatingMedia != bSimulateParticipatingMedia_Internal
		|| MediaRangeBins != MediaRangeBins_Internal;
}

void UTempoLidar::DeactivateAllTiles()
{
	for (FTempoLidarTile& Tile : Tiles)
	{
		if (Tile.bActive)
		{
			DeactivateTile(Tile);
		}
	}
}

void UTempoLidar::ReconfigureTilesNow()
{
	// Drain all active tiles (releases their view states + PPMs) before re-configuring with new
	// parameters. Caller must have confirmed no reads are in flight.
	DeactivateAllTiles();

	SyncTiles();
	UpdateInternalMirrors();

	// Shared RT geometry depends on the (possibly changed) slice sizes, so rebuild it.
	if (UTempoCoreUtils::IsGameWorld(this))
	{
		InitSharedRenderTarget();
	}
}

void UTempoLidar::UpdateInternalMirrors()
{
	HorizontalFOV_Internal = HorizontalFOV;
	VerticalFOV_Internal = VerticalFOV;
	HorizontalBeams_Internal = HorizontalBeams;
	VerticalBeams_Internal = VerticalBeams;
	BeamDivergence_Internal = BeamDivergence;
	SamplingStrategy_Internal = SamplingStrategy;
	BeamCalibration_Internal = BeamCalibration;
	bSimulateParticipatingMedia_Internal = bSimulateParticipatingMedia;
	MediaRangeBins_Internal = MediaRangeBins;
}

void UTempoLidar::OnUnregister()
{
	// Deactivates every tile while the scene is still valid.
	Super::OnUnregister();

	// Unregisters the extension from the engine's list. Render commands still in flight hold their
	// own reference and keep it alive until they have run; its results texture is released on the
	// render thread first.
	if (MediaExtension.IsValid())
	{
		MediaExtension->ReleaseResources();
		MediaExtension.Reset();
	}
	CustomDepthSkipExtension.Reset();
	MediaStagingRing.Release();
}

FTempoCustomDepthSkipViewExtension* UTempoLidar::GetOrCreateCustomDepthSkipExtension()
{
	if (!CustomDepthSkipExtension.IsValid())
	{
		const UWorld* World = GetWorld();
		if (!GEngine || !World || !World->Scene)
		{
			return nullptr;
		}
		CustomDepthSkipExtension = FSceneViewExtensions::NewExtension<FTempoCustomDepthSkipViewExtension>(World->Scene);
	}
	return CustomDepthSkipExtension.Get();
}

FTempoLidarParticipatingMediaViewExtension* UTempoLidar::GetOrCreateMediaExtension()
{
	if (!MediaExtension.IsValid())
	{
		const UWorld* World = GetWorld();
		if (!GEngine || !World || !World->Scene)
		{
			return nullptr;
		}
		MediaExtension = FSceneViewExtensions::NewExtension<FTempoLidarParticipatingMediaViewExtension>(World->Scene);
	}
	return MediaExtension.Get();
}

#if WITH_EDITOR
void UTempoLidar::PostEditChangeProperty(FPropertyChangedEvent& PropertyChangedEvent)
{
	Super::PostEditChangeProperty(PropertyChangedEvent);

	const FName MemberPropertyName = (PropertyChangedEvent.MemberProperty != nullptr) ? PropertyChangedEvent.MemberProperty->GetFName() : NAME_None;
	if (MemberPropertyName == GET_MEMBER_NAME_CHECKED(UTempoLidar, HorizontalFOV) ||
		MemberPropertyName == GET_MEMBER_NAME_CHECKED(UTempoLidar, VerticalFOV) ||
		MemberPropertyName == GET_MEMBER_NAME_CHECKED(UTempoLidar, HorizontalBeams) ||
		MemberPropertyName == GET_MEMBER_NAME_CHECKED(UTempoLidar, VerticalBeams) ||
		MemberPropertyName == GET_MEMBER_NAME_CHECKED(UTempoLidar, BeamCalibration) ||
		MemberPropertyName == GET_MEMBER_NAME_CHECKED(UTempoLidar, BeamDivergence) ||
		MemberPropertyName == GET_MEMBER_NAME_CHECKED(UTempoLidar, SamplingStrategy) ||
		MemberPropertyName == GET_MEMBER_NAME_CHECKED(UTempoLidar, bSimulateParticipatingMedia) ||
		MemberPropertyName == GET_MEMBER_NAME_CHECKED(UTempoLidar, MediaRangeBins))
	{
		// Route through the same choke point as the runtime Tick path.
		bReconfigurePending = true;
		TryApplyPendingReconfigure();
	}
}
#endif

FVector2D SphericalToPerspective(double AzimuthDeg, double ElevationDeg)
{
	const double TanAzimuth = FMath::Tan(FMath::DegreesToRadians(AzimuthDeg));
	const double TanElevation = FMath::Tan(FMath::DegreesToRadians(ElevationDeg));
	return FVector2D(TanAzimuth, TanElevation * FMath::Sqrt(TanAzimuth * TanAzimuth + 1));
}

void PerspectiveToSpherical(const FVector2D& PerspectiveImagePlaneLocation, double& AzimuthDeg, double& ElevationDeg)
{
	const double Azimuth = FMath::Atan(PerspectiveImagePlaneLocation.X);
	const double TanAzimuth = FMath::Tan(Azimuth);
	const double Elevation = FMath::Atan(PerspectiveImagePlaneLocation.Y / FMath::Sqrt(TanAzimuth * TanAzimuth + 1));

	AzimuthDeg = FMath::RadiansToDegrees(Azimuth);
	ElevationDeg = FMath::RadiansToDegrees(Elevation);
}

FVector SphericalToCartesian(double AzimuthDeg, double ElevationDeg, double Distance)
{
	const double Azimuth = FMath::DegreesToRadians(AzimuthDeg);
	const double Elevation = FMath::DegreesToRadians(ElevationDeg);
	return Distance * FVector(FMath::Cos(-Elevation) * FMath::Cos(Azimuth), FMath::Cos(-Elevation) * FMath::Sin(Azimuth), FMath::Sin(-Elevation));
}

// ------------------------------------------------------------------------------------
// Tile Management
// ------------------------------------------------------------------------------------

void UTempoLidar::AllocateTileViewState(FTempoLidarTile& Tile)
{
	if (Tile.ViewState.GetReference() == nullptr)
	{
		UWorld* World = GetWorld();
		if (World && World->Scene)
		{
			Tile.ViewState.Allocate(World->Scene->GetFeatureLevel());
		}
	}
}

void UTempoLidar::AddReferencedObjects(UObject* InThis, FReferenceCollector& Collector)
{
	UTempoLidar* This = CastChecked<UTempoLidar>(InThis);
	for (FTempoLidarTile& Tile : This->Tiles)
	{
		if (FSceneViewStateInterface* Ref = Tile.ViewState.GetReference())
		{
			Ref->AddReferencedObjects(Collector);
		}
	}
	Super::AddReferencedObjects(InThis, Collector);
}

void UTempoLidar::DeactivateTile(FTempoLidarTile& Tile)
{
	Tile.bActive = false;
	Tile.ViewState.Destroy();
	// Retire the PPM instead of nulling: render commands from prior captures may still reference
	// it, and dropping the only UPROPERTY reference lets GC flag it as "about to be deleted"
	// mid-render (FMaterialRenderProxy::CacheUniformExpressions asserts).
	RetirePPM(Tile.PostProcessMaterialInstance);
	Tile.PostProcessMaterialInstance = nullptr;
	Tile.PostProcessSettings = FPostProcessSettings();
	// Drop the tile's share of the beam table. Any decode still in flight holds its own reference,
	// so this only releases the memory once nothing is using it — and at a few hundred thousand
	// beams that is not a trivial amount to leave attached to a tile that is no longer rendering.
	Tile.BeamSamples.Reset();
	Tile.bCameraCut = false;
	Tile.LastCaptureWorldTime = -1.0;
}

void UTempoLidar::ApplyLabelOverridesToTiles()
{
	for (FTempoLidarTile& Tile : Tiles)
	{
		if (Tile.bActive)
		{
			ApplyLabelOverrideParameters(Tile.PostProcessMaterialInstance);
		}
	}
}

void UTempoLidar::ApplyTilePostProcess(FTempoLidarTile& Tile)
{
	const UTempoSensorsSettings* TempoSensorsSettings = GetDefault<UTempoSensorsSettings>();
	check(TempoSensorsSettings);

	const TObjectPtr<UMaterialInterface> DesiredMaterial = bColorEnabled
		? TempoSensorsSettings->GetLidarPostProcessMaterialWithColor()
		: TempoSensorsSettings->GetLidarPostProcessMaterial();
	if (!DesiredMaterial)
	{
		UE_LOG(LogTempoSensors, Error, TEXT("Lidar post-process material is not set in TempoSensors settings (bColorEnabled=%d)"), bColorEnabled);
		return;
	}

	// Rebuild the MID if the source material doesn't match (e.g., bColorEnabled toggled). Retire
	// the old MID rather than just dropping the UPROPERTY ref — queued render commands may still
	// hold its FMaterialRenderProxy, and GC collecting it mid-render fatals CacheUniformExpressions.
	if (Tile.PostProcessMaterialInstance && Tile.PostProcessMaterialInstance->Parent != DesiredMaterial)
	{
		RetirePPM(Tile.PostProcessMaterialInstance);
		Tile.PostProcessMaterialInstance = nullptr;
	}

	if (!Tile.PostProcessMaterialInstance)
	{
		Tile.PostProcessMaterialInstance = UMaterialInstanceDynamic::Create(DesiredMaterial.Get(), this);
		Tile.MinDepth = GEngine->NearClipPlane;
		Tile.MaxDepth = TempoSensorsSettings->GetMaxLidarDepth();
		Tile.PostProcessMaterialInstance->SetScalarParameterValue(TEXT("MinDepth"), Tile.MinDepth);
		Tile.PostProcessMaterialInstance->SetScalarParameterValue(TEXT("MaxDepth"), Tile.MaxDepth);
		// Both formats now use a 24-bit depth lane: WithColor reserves the top 8 bits of each fp32
		// lane as a NaN/denormal-safety prefix, and no-color gives up its top depth byte to carry
		// reflectivity. Both therefore discretize inverse depth to 2^24 levels.
		Tile.PostProcessMaterialInstance->SetScalarParameterValue(TEXT("MaxDiscreteDepth"), GTempoCamera_Max_Discrete_Depth);
	}

	ApplyLabelOverrideParameters(Tile.PostProcessMaterialInstance);

	Tile.PostProcessMaterialInstance->EnsureIsComplete();

	// In color mode, the photoreal settings (Lumen GI/reflections, MegaLights, AE, etc.) live on
	// THIS component's PostProcessSettings via ApplyPhotorealisticRenderSettings — but the
	// multi-view setup defaults each view to GI = None and only applies the *tile's* PP as an
	// override. So we have to copy the primary's settings into the tile (mirroring TempoCamera's
	// ApplyTilePostProcess pattern) or the per-view render falls back to direct-light-only and
	// shadows show only sky/atmospheric scattering (the "blue shadows" artifact).
	// In no-color mode, none of those overrides are set (OptimizeShowFlagsForNoColor handles the
	// strip-down via show flags instead of PP), so copying is a no-op cost-wise.
	Tile.PostProcessSettings = PostProcessSettings;
	Tile.PostProcessSettings.WeightedBlendables.Array.Empty();
	Tile.PostProcessSettings.WeightedBlendables.Array.Add(FWeightedBlendable(1.0, Tile.PostProcessMaterialInstance));
}

double UTempoLidar::GetEffectiveVerticalFOV() const
{
	if (BeamCalibration.Num() > 0)
	{
		float MinElev = TNumericLimits<float>::Max();
		float MaxElev = TNumericLimits<float>::Lowest();
		for (const FLidarBeamCalibration& B : BeamCalibration)
		{
			MinElev = FMath::Min(MinElev, B.ElevationDeg);
			MaxElev = FMath::Max(MaxElev, B.ElevationDeg);
		}
		const float AbsMaxElev = FMath::Max(FMath::Abs(MinElev), FMath::Abs(MaxElev));
		// Pad by one beam-spacing so edge beams land inside the rendered image.
		const float BeamSpacing = (BeamCalibration.Num() > 1)
			? (MaxElev - MinElev) / (BeamCalibration.Num() - 1) : 1.0f;
		return FMath::Max(1.0, static_cast<double>(2.0f * AbsMaxElev + BeamSpacing));
	}
	return VerticalFOV;
}

int32 UTempoLidar::GetEffectiveVerticalBeams() const
{
	return BeamCalibration.Num() > 0 ? BeamCalibration.Num() : VerticalBeams;
}

double UTempoLidar::GetMaxAbsAzimuthOffsetDeg() const
{
	float MaxAbs = 0.0f;
	for (const FLidarBeamCalibration& B : BeamCalibration)
	{
		MaxAbs = FMath::Max(MaxAbs, FMath::Abs(B.AzimuthOffsetDeg));
	}
	return static_cast<double>(MaxAbs);
}

void UTempoLidar::GetOutputElevationRangeDeg(double& MinOut, double& MaxOut) const
{
	if (BeamCalibration.IsEmpty())
	{
		MinOut = -VerticalFOV / 2.0;
		MaxOut = VerticalFOV / 2.0;
		return;
	}
	// Output elevations are negated from the internal ElevationDeg convention, so the most-negative
	// output comes from the most-positive ElevationDeg.
	MinOut = TNumericLimits<double>::Max();
	MaxOut = TNumericLimits<double>::Lowest();
	for (const FLidarBeamCalibration& B : BeamCalibration)
	{
		MinOut = FMath::Min(MinOut, static_cast<double>(-B.ElevationDeg));
		MaxOut = FMath::Max(MaxOut, static_cast<double>(-B.ElevationDeg));
	}
}

// Precompute the per-beam geometry for a tile. None of it depends on anything rendered, only on the
// tile's pixel grid and the beam pattern, so it belongs at configuration time. See FTempoLidarBeamSample.
void UTempoLidar::BuildBeamSamples(FTempoLidarTile& Tile) const
{
	const int32 NumHorizontalBeams = Tile.HorizontalBeams;
	const int32 NumVerticalBeams = GetEffectiveVerticalBeams();
	if (NumHorizontalBeams <= 0 || NumVerticalBeams <= 0 || Tile.SizeXY.X <= 0 || Tile.SizeXY.Y <= 0)
	{
		Tile.BeamSamples.Reset();
		Tile.ImagePlanePixelStep = FVector2D::ZeroVector;
		return;
	}

	const double TileVerticalFOV = GetEffectiveVerticalFOV();

	// Mirrors Decode's setup exactly: the mapping between spherical coordinates and the rendered
	// pixel grid has to agree with what the renderer produced.
	const FVector2D ImagePlaneSize = 2.0 * SphericalToPerspective(Tile.EffectiveFOVAngle / 2.0, TileVerticalFOV / 2.0);
	const FVector2D SizeXYOffset = (FVector2D(Tile.SizeXY) - Tile.SizeXYFOV) / 2.0;

	auto ImagePlaneLocationToPixelCoordinate = [&](const FVector2D& ImagePlaneLocation)
	{
		return (FVector2D::UnitVector / 2.0 + ImagePlaneLocation / ImagePlaneSize) * (Tile.SizeXYFOV - FVector2D::UnitVector) + SizeXYOffset;
	};
	auto PixelCoordinateToImagePlaneLocation = [&](const FVector2D& PixelCoordinate)
	{
		return ((PixelCoordinate - SizeXYOffset) / (Tile.SizeXYFOV - FVector2D::UnitVector) - (FVector2D::UnitVector / 2.0)) * ImagePlaneSize;
	};

	// Fraction of the FOV, in [-0.5, 0.5], at which beam Index of Count sits. A single beam has no
	// spread to distribute and sits on the tile axis.
	auto Spread = [](int32 Index, int32 Count)
	{
		return Count > 1 ? -0.5 + static_cast<double>(Index) / (Count - 1) : 0.0;
	};

	TArray<FTempoLidarBeamSample> Samples;
	Samples.SetNumUninitialized(NumHorizontalBeams * NumVerticalBeams);

	int32 NumClamped = 0;
	for (int32 HorizontalBeam = 0; HorizontalBeam < NumHorizontalBeams; ++HorizontalBeam)
	{
		const double NominalAzimuthDeg = Spread(HorizontalBeam, NumHorizontalBeams) * Tile.FOVAngle;

		for (int32 VerticalBeam = 0; VerticalBeam < NumVerticalBeams; ++VerticalBeam)
		{
			const bool bCalibrated = BeamCalibration.IsValidIndex(VerticalBeam);
			const double ElevationDeg = bCalibrated
				? BeamCalibration[VerticalBeam].ElevationDeg
				: Spread(VerticalBeam, NumVerticalBeams) * TileVerticalFOV;
			const double AzimuthDeg = NominalAzimuthDeg + (bCalibrated ? BeamCalibration[VerticalBeam].AzimuthOffsetDeg : 0.0);

			const FVector2D PixelCoordinate = ImagePlaneLocationToPixelCoordinate(SphericalToPerspective(AzimuthDeg, ElevationDeg));
			FIntPoint Coord(FMath::RoundToInt32(PixelCoordinate.X), FMath::RoundToInt32(PixelCoordinate.Y));

			// EffectiveFOVAngle is padded so calibrated rays land inside the grid, but clamp rather
			// than trust it: this index is used unchecked in the decode's inner loop, and a beam
			// that falls outside would read off the end of the image.
			const FIntPoint ClampedCoord(
				FMath::Clamp(Coord.X, 0, Tile.SizeXY.X - 1),
				FMath::Clamp(Coord.Y, 0, Tile.SizeXY.Y - 1));
			NumClamped += (ClampedCoord != Coord) ? 1 : 0;
			Coord = ClampedCoord;

			double AzimuthDegNearest, ElevationDegNearest;
			PerspectiveToSpherical(PixelCoordinateToImagePlaneLocation(FVector2D(Coord.X, Coord.Y)), AzimuthDegNearest, ElevationDegNearest);

			FTempoLidarBeamSample& Sample = Samples[HorizontalBeam * NumVerticalBeams + VerticalBeam];
			Sample.PixelIndex = Coord.X + Tile.SizeXY.X * Coord.Y;
			Sample.RayDirectionUnit = FVector3f(SphericalToCartesian(AzimuthDeg, ElevationDeg, 1.0));
			Sample.NearestDirectionUnit = FVector3f(SphericalToCartesian(AzimuthDegNearest, ElevationDegNearest, 1.0));
			Sample.DepthToDistanceDivisor = static_cast<float>(
				FMath::Cos(FMath::DegreesToRadians(AzimuthDegNearest)) * FMath::Cos(FMath::DegreesToRadians(ElevationDegNearest)));
			// Negated from the internal (Unreal-local) convention so that client-side point-cloud
			// math renders in the expected right-handed Z-up frame.
			Sample.AzimuthRad = static_cast<float>(FMath::DegreesToRadians(-(AzimuthDeg + Tile.YawOffset)));
			Sample.ElevationRad = static_cast<float>(FMath::DegreesToRadians(-ElevationDeg));
		}
	}

	if (NumClamped > 0)
	{
		UE_LOG(LogTempoSensors, Warning,
			TEXT("Lidar %s: %d of %d beams fall outside the rendered %dx%d grid and were clamped to its edge. "
				"Their returns will be wrong. This means the tile's padded FOV does not cover the calibrated beam directions."),
			*GetSensorName(), NumClamped, Samples.Num(), Tile.SizeXY.X, Tile.SizeXY.Y);
	}

	Tile.BeamSamples = MakeShared<const TArray<FTempoLidarBeamSample>>(MoveTemp(Samples));
	// PixelCoordinateToImagePlaneLocation is linear in the pixel coordinate, with this slope.
	Tile.ImagePlanePixelStep = ImagePlaneSize / (Tile.SizeXYFOV - FVector2D::UnitVector);
}

void UTempoLidar::ConfigureTile(FTempoLidarTile& Tile, double InYawOffset, double SubHorizontalFOV, int32 SubHorizontalBeams, bool bActivate)
{
	if (!bActivate)
	{
		if (Tile.bActive)
		{
			DeactivateTile(Tile);
		}
		return;
	}

	Tile.YawOffset = InYawOffset;
	Tile.FOVAngle = SubHorizontalFOV;
	Tile.HorizontalBeams = SubHorizontalBeams;

	// Pad the rendered horizontal FOV symmetrically by the worst-case beam AzimuthOffsetDeg so a
	// calibrated ray at the extreme beam still projects inside the pixel grid. Pixel count scales
	// linearly with the FOV expansion to keep angular resolution roughly constant.
	const double MaxAzOffsetDeg = GetMaxAbsAzimuthOffsetDeg();
	Tile.EffectiveFOVAngle = (Tile.FOVAngle > 0.0f)
		? static_cast<float>(Tile.FOVAngle + 2.0 * MaxAzOffsetDeg)
		: Tile.FOVAngle;

	const double EffectiveVertFOV = GetEffectiveVerticalFOV();
	const double UndistortedVerticalImagePlaneSize = 2.0 * FMath::Tan(FMath::DegreesToRadians(EffectiveVertFOV) / 2.0);
	const FVector2D ImagePlaneSize = 2.0 * SphericalToPerspective(Tile.EffectiveFOVAngle / 2.0, EffectiveVertFOV / 2.0);

	const double AspectRatio = ImagePlaneSize.Y / ImagePlaneSize.X;

	// Render resolution is driven by beam divergence, not beam count: each pixel subtends roughly
	// one beam-width — the smallest feature the sensor can physically resolve. The pipeline renders
	// square angular pixels: the vertical pixel count follows the FOV aspect ratio so that Decode
	// (which maps via ImagePlaneSize/SizeXYFOV) and the render projection (whose vertical FOV comes
	// from the SizeX/SizeY aspect, see RenderCapture) stay consistent. A single divergence drives
	// both axes; TODO: true independent H/V resolution would require driving the projection's
	// vertical FOV explicitly (e.g. via DistortedVerticalFOV) instead of from the pixel aspect, and
	// matching that in Decode.
	double HorizontalSpan;
	switch (SamplingStrategy)
	{
	case ETempoLidarSamplingStrategy::Conservative:
		// Size for the tile center, where the spherical-to-perspective mapping is coarsest, so no
		// pixel is coarser than a beam-width anywhere. ImagePlaneSize.X spans the (padded) FOV in
		// tangent units; at the center one tangent unit subtends one radian.
		HorizontalSpan = ImagePlaneSize.X / FMath::DegreesToRadians(BeamDivergence);
		break;
	case ETempoLidarSamplingStrategy::Simple:
	default:
		// Size linearly across the FOV: the average pitch is one beam-width, so the center renders
		// slightly coarser and the edges finer.
		HorizontalSpan = Tile.EffectiveFOVAngle / BeamDivergence;
		break;
	}
	Tile.SizeXYFOV = FVector2D(HorizontalSpan, AspectRatio * HorizontalSpan);

	Tile.SizeXY = FIntPoint(FMath::CeilToInt32(Tile.SizeXYFOV.X), FMath::CeilToInt32(Tile.SizeXYFOV.Y));
	Tile.DistortionFactor = UndistortedVerticalImagePlaneSize / ImagePlaneSize.Y;
	Tile.DistortedVerticalFOV = FMath::RadiansToDegrees(2.0 * FMath::Atan(FMath::Tan(FMath::DegreesToRadians(EffectiveVertFOV) / 2.0) * Tile.DistortionFactor));

	// After SizeXY / SizeXYFOV are final: the beam-to-pixel mapping depends on the pixel grid.
	BuildBeamSamples(Tile);

	AllocateTileViewState(Tile);
	ApplyTilePostProcess(Tile);

	// First frame with fresh view state must force a camera cut so TAA (if ever enabled) doesn't
	// sample uninitialized history.
	Tile.bCameraCut = !Tile.bActive || Tile.bCameraCut;
	Tile.bActive = true;
}

void UTempoLidar::SyncTiles()
{
	// Tiles copy the family-level settings when configured, so those come first.
	ApplyFamilyRenderSettings();

	FTempoLidarTile& L = Tiles[LeftTileIndex];
	FTempoLidarTile& C = Tiles[CenterTileIndex];
	FTempoLidarTile& R = Tiles[RightTileIndex];

	// We allow up to 120 degrees horizontal FOV per tile.
	if (HorizontalFOV <= 120.0)
	{
		ConfigureTile(L, 0.0, 0.0, 0, false);
		ConfigureTile(C, 0.0, HorizontalFOV, HorizontalBeams, true);
		ConfigureTile(R, 0.0, 0.0, 0, false);
	}
	else if (HorizontalFOV <= 240.0)
	{
		const double BeamGapSize = HorizontalFOV / (HorizontalBeams - 1);
		const int32 LeftSegmentBeams = FMath::CeilToInt32(HorizontalBeams / 2.0);
		const int32 RightSegmentBeams = HorizontalBeams - LeftSegmentBeams;
		const double LeftSegmentFOV = BeamGapSize * (LeftSegmentBeams - 1);
		const double RightSegmentFOV = BeamGapSize * (RightSegmentBeams - 1);
		ConfigureTile(L, -(LeftSegmentFOV + BeamGapSize) / 2.0, LeftSegmentFOV, LeftSegmentBeams, true);
		ConfigureTile(C, 0.0, 0.0, 0, false);
		ConfigureTile(R, (RightSegmentFOV + BeamGapSize) / 2.0, RightSegmentFOV, RightSegmentBeams, true);
	}
	else
	{
		const double BeamGapSize = HorizontalFOV / (HorizontalFOV < 360.0 ? HorizontalBeams - 1 : HorizontalBeams);
		const int32 SideSegmentBeams = FMath::CeilToInt32(HorizontalBeams / 3.0);
		const int32 CenterSegmentBeams = HorizontalBeams - 2 * SideSegmentBeams;
		const double SideSegmentFOV = BeamGapSize * (SideSegmentBeams - 1);
		const double CenterSegmentFOV = BeamGapSize * (CenterSegmentBeams - 1);
		ConfigureTile(L, -BeamGapSize - (CenterSegmentFOV + SideSegmentFOV) / 2.0, SideSegmentFOV, SideSegmentBeams, true);
		ConfigureTile(C, 0.0, CenterSegmentFOV, CenterSegmentBeams, true);
		ConfigureTile(R, BeamGapSize + (CenterSegmentFOV + SideSegmentFOV) / 2.0, SideSegmentFOV, SideSegmentBeams, true);
	}
}

bool UTempoLidar::HasPendingRequests() const
{
	FScopeLock RequestsLock(&RequestsMutex);
	return bRequestedSinceCapture || !PendingRequests.IsEmpty();
}

bool UTempoLidar::HasPendingMeasurementRequests() const
{
	// Only a request still waiting can be answered: a read sent with none would be dropped. And wait
	// for every stream the last read answered, while a write is still in flight that could be the
	// missing stream's: once none is, every stream still open has asked again, and one still missing
	// has closed.
	FScopeLock RequestsLock(&RequestsMutex);
	if (PendingRequests.IsEmpty())
	{
		return false;
	}
	return HaveLastAnsweredStreamsAsked_Locked() || !FTempoServer::Get().HasUnflushedWork();
}

bool UTempoLidar::HaveLastAnsweredStreamsAsked_Locked() const
{
	for (const FDelegateHandle& Stream : LastAnsweredStreams)
	{
		if (!PendingRequests.ContainsByPredicate([&Stream](const FLidarScanRequest& Pending) { return Pending.ResponseContinuation.GetHandle() == Stream; }))
		{
			return false;
		}
	}
	return true;
}

void UTempoLidar::RequestMeasurement(const TempoSensors::LidarScanRequest& Request, const TResponseDelegate<TempoSensors::LidarScanSegment>& ResponseContinuation)
{
	FScopeLock RequestsLock(&RequestsMutex);
	// A stream's handler is re-invoked when its write queue drains, which can happen while a decode
	// task is still responding with the sweep's later segments; that stream then asks here a second
	// time for the same request. One entry per stream, or the next sweep would go to it twice.
	for (const FLidarScanRequest& Pending : PendingRequests)
	{
		if (Pending.ResponseContinuation.GetHandle() == ResponseContinuation.GetHandle())
		{
			return;
		}
	}
	PendingRequests.Add({ Request, ResponseContinuation});
	bRequestedSinceCapture = true;
	if (!Request.exclude_labels())
	{
		LastLabelRequestFrame = GFrameCounter;
	}
}

void SelectLidarReturns(ETempoLidarReturnMode Mode, const FTempoLidarEcho& Surface, const FTempoLidarEcho& Medium,
	FTempoLidarEcho& OutPrimary, FTempoLidarEcho& OutSecondary)
{
	OutPrimary = FTempoLidarEcho();
	OutSecondary = FTempoLidarEcho();

	if (!Surface.bValid && !Medium.bValid)
	{
		return;
	}
	if (Surface.bValid != Medium.bValid)
	{
		// Only one echo: every mode reports it, and dual mode has no second.
		OutPrimary = Surface.bValid ? Surface : Medium;
		return;
	}

	const FTempoLidarEcho& Nearest = Surface.Distance <= Medium.Distance ? Surface : Medium;
	const FTempoLidarEcho& Farthest = Surface.Distance <= Medium.Distance ? Medium : Surface;
	// Ties go to the surface: it is the echo the sensor would report without media.
	const FTempoLidarEcho& Strongest = Medium.Intensity > Surface.Intensity ? Medium : Surface;
	const FTempoLidarEcho& Weakest = Medium.Intensity > Surface.Intensity ? Surface : Medium;

	switch (Mode)
	{
	case ETempoLidarReturnMode::First:
		OutPrimary = Nearest;
		break;
	case ETempoLidarReturnMode::Last:
		OutPrimary = Farthest;
		break;
	case ETempoLidarReturnMode::Dual:
		OutPrimary = Strongest;
		OutSecondary = Weakest;
		break;
	case ETempoLidarReturnMode::Strongest:
	default:
		OutPrimary = Strongest;
		break;
	}
}

namespace
{
	// pcg3d, from Jarzynski and Olano, "Hash Functions for GPU Rendering" (JCGT 2020): a hash of
	// three words into three, good enough that adjacent inputs (neighboring beams) give
	// uncorrelated outputs.
	void Pcg3d(uint32& X, uint32& Y, uint32& Z)
	{
		X = X * 1664525u + 1013904223u;
		Y = Y * 1664525u + 1013904223u;
		Z = Z * 1664525u + 1013904223u;
		X += Y * Z;
		Y += Z * X;
		Z += X * Y;
		X ^= X >> 16u;
		Y ^= Y >> 16u;
		Z ^= Z >> 16u;
		X += Y * Z;
		Y += Z * X;
		Z += X * Y;
	}
}

uint32 LidarRangeNoiseStream(int32 Seed, int32 SequenceId, int32 TileIndex)
{
	uint32 X = static_cast<uint32>(Seed);
	uint32 Y = static_cast<uint32>(SequenceId);
	uint32 Z = static_cast<uint32>(TileIndex);
	Pcg3d(X, Y, Z);
	return X;
}

float LidarRangeNoiseSample(uint32 Stream, uint32 BeamIndex, uint32 EchoIndex)
{
	uint32 X = Stream;
	uint32 Y = BeamIndex;
	uint32 Z = EchoIndex;
	Pcg3d(X, Y, Z);
	// Two uniforms from the top 24 bits of each word, which a float holds exactly. U1 is in (0, 1]
	// so its log is finite, which bounds a sample at sqrt(2 ln 2^24), about 5.8 standard deviations.
	constexpr float InvTwoPow24 = 1.0f / 16777216.0f;
	const float U1 = static_cast<float>((X >> 8u) + 1u) * InvTwoPow24;
	const float U2 = static_cast<float>(Y >> 8u) * InvTwoPow24;
	return FMath::Sqrt(-2.0f * FMath::Loge(U1)) * FMath::Cos(UE_TWO_PI * U2);
}

float ApplyLidarRangeNoise(float Distance, float StdNormalSample, float StdDev, float StdDevFraction,
	float MinDistance, float MaxDistance)
{
	const float Sigma = StdDev + StdDevFraction * Distance;
	if (Sigma <= 0.0f)
	{
		return Distance;
	}
	return FMath::Clamp(Distance + Sigma * StdNormalSample, MinDistance, MaxDistance);
}

ETempoLidarSurfaceFit EstimateLidarSurfaceNormal(const FVector& Center, const FVector* const Neighbors[4],
	const FVector& ShadingNormal, double SinMaxAngleOfIncidence, FVector& OutNormal)
{
	const FVector LineOfSight = Center.GetSafeNormal();

	// The less steep of the tangents to the two neighbors along one image axis, or zero if neither
	// is a surface rather than a jump. Steepness is |cos| of the tangent's angle to the line of
	// sight: a surface at incidence a has tangents no steeper than sin(a), the steepest being the
	// one in the plane of incidence.
	auto AxisTangent = [&Center, &LineOfSight, SinMaxAngleOfIncidence](const FVector* Before, const FVector* After)
	{
		FVector Best = FVector::ZeroVector;
		double BestSteepness = SinMaxAngleOfIncidence;
		for (const FVector* Neighbor : { Before, After })
		{
			if (!Neighbor)
			{
				continue;
			}
			const FVector Tangent = (*Neighbor - Center).GetSafeNormal();
			if (Tangent.IsZero())
			{
				continue;
			}
			const double Steepness = FMath::Abs(FVector::DotProduct(Tangent, LineOfSight));
			if (Steepness <= BestSteepness)
			{
				Best = Tangent;
				BestSteepness = Steepness;
			}
		}
		return Best;
	};

	auto FacingSensor = [&LineOfSight](const FVector& Normal)
	{
		return FVector::DotProduct(Normal, LineOfSight) > 0.0 ? -Normal : Normal;
	};

	const FVector ColumnTangent = AxisTangent(Neighbors[0], Neighbors[1]);
	const FVector RowTangent = AxisTangent(Neighbors[2], Neighbors[3]);

	if (!ColumnTangent.IsZero() && !RowTangent.IsZero())
	{
		const FVector Normal = FVector::CrossProduct(ColumnTangent, RowTangent).GetSafeNormal();
		if (!Normal.IsZero())
		{
			OutNormal = FacingSensor(Normal);
			return ETempoLidarSurfaceFit::Plane;
		}
	}

	const FVector Shading = ShadingNormal.GetSafeNormal();
	const FVector Tangent = ColumnTangent.IsZero() ? RowTangent : ColumnTangent;
	if (!Tangent.IsZero())
	{
		// The normal must be perpendicular to the tangent the geometry gave; of those, the one
		// nearest the shading normal.
		const FVector Normal = (Shading - FVector::DotProduct(Shading, Tangent) * Tangent).GetSafeNormal();
		if (!Normal.IsZero())
		{
			OutNormal = FacingSensor(Normal);
			return ETempoLidarSurfaceFit::Tangent;
		}
	}

	OutNormal = Shading;
	return ETempoLidarSurfaceFit::None;
}

namespace
{
	// Decoder body shared by FLidarPixel and FLidarPixelWithColor specializations. The color branch
	// is constexpr-guarded: the no-color path emits identical proto bytes as before this change.
	template <typename PixelType>
	bool DecodeLidarRead(const TLidarTextureReadBase<PixelType>& Read, float TransmissionTime,
		TempoSensors::LidarScanSegment& ScanSegmentOut)
	{
		const int32 NumReturns = Read.HorizontalBeams * Read.VerticalBeams;

		// Per-beam geometry, precomputed when the tile was configured; see FTempoLidarBeamSample.
		const TArray<FTempoLidarBeamSample>* const BeamSamples = Read.BeamSamples.Get();
		if (!ensureMsgf(BeamSamples && BeamSamples->Num() == NumReturns,
			TEXT("Lidar read has no matching beam sample table (%d entries for %d returns). Dropping scan."),
			BeamSamples ? BeamSamples->Num() : -1, NumReturns))
		{
			return false;
		}

		// Pre-size the packed repeated-scalar output fields so parallel workers can write
		// directly into their contiguous backing storage — no intermediate per-return objects.
		// Azimuths/elevations are per-return to leave room for non-gridded beam patterns.
		// Packed little-endian scalar blobs (float32 for distances/intensities/azimuths/elevations,
		// uint32 for labels). Size each byte buffer once and write directly into its contiguous storage,
		// mirroring the reflectivities/colors path below so workers never touch repeated-field internals.
		std::string* const DistancesOut = ScanSegmentOut.mutable_distances_m();
		DistancesOut->resize(static_cast<size_t>(NumReturns) * sizeof(float));
		float* const DistancesData = reinterpret_cast<float*>(DistancesOut->data());
		std::string* const IntensitiesOut = ScanSegmentOut.mutable_intensities();
		IntensitiesOut->resize(static_cast<size_t>(NumReturns) * sizeof(float));
		float* const IntensitiesData = reinterpret_cast<float*>(IntensitiesOut->data());
		std::string* const LabelsOut = ScanSegmentOut.mutable_labels();
		LabelsOut->resize(static_cast<size_t>(NumReturns) * sizeof(uint32_t));
		uint32_t* const LabelsData = reinterpret_cast<uint32_t*>(LabelsOut->data());
		std::string* const AzimuthsOut = ScanSegmentOut.mutable_azimuths_rad();
		AzimuthsOut->resize(static_cast<size_t>(NumReturns) * sizeof(float));
		float* const AzimuthsData = reinterpret_cast<float*>(AzimuthsOut->data());
		std::string* const ElevationsOut = ScanSegmentOut.mutable_elevations_rad();
		ElevationsOut->resize(static_cast<size_t>(NumReturns) * sizeof(float));
		float* const ElevationsData = reinterpret_cast<float*>(ElevationsOut->data());

		// Reflectivity blob: 1 byte per return, populated in both color and no-color modes. Same
		// H-outer/V-inner layout as the scalar fields above (index h * VerticalBeams + v).
		ScanSegmentOut.mutable_reflectivities()->assign(static_cast<size_t>(NumReturns), '\0');
		char* const ReflectivitiesData = ScanSegmentOut.mutable_reflectivities()->data();

		// Color blob (only allocated for the color variant). Packed 3 bytes per return, indexed
		// 3 * (h * VerticalBeams + v), with byte order set by the project's color image encoding.
		char* ColorsData = nullptr;
		EColorImageEncoding ColorEncoding = EColorImageEncoding::BGR8;
		if constexpr (std::is_same_v<PixelType, FLidarPixelWithColor>)
		{
			std::string* ColorsOut = ScanSegmentOut.mutable_colors();
			ColorsOut->assign(static_cast<size_t>(NumReturns * 3), '\0');
			ColorsData = ColorsOut->data();
			const UTempoSensorsSettings* TempoSensorsSettings = GetDefault<UTempoSensorsSettings>();
			if (TempoSensorsSettings)
			{
				ColorEncoding = TempoSensorsSettings->GetColorImageEncoding();
			}
			ScanSegmentOut.set_color_encoding(ColorEncoding == EColorImageEncoding::BGR8
				? TempoSensors::ColorEncoding::CE_BGR8
				: TempoSensors::ColorEncoding::CE_RGB8);
		}

		// Participating media: per-pixel results next to the pixel, when they were simulated for
		// this capture. Without them every beam has at most its surface echo.
		const bool bMedia = Read.MediaImage.Num() == Read.Image.Num();
		const FTempoLidarMediaPixel* const MediaPixels = bMedia ? Read.MediaImage.GetData() : nullptr;
		const ETempoLidarReturnMode ReturnMode = Read.ReturnMode;
		const bool bDual = ReturnMode == ETempoLidarReturnMode::Dual;
		const float MinDetectableIntensity = bMedia ? Read.MinDetectableIntensity : 0.0f;
		const bool bRangeNoise = Read.RangeNoiseStdDev > 0.0f || Read.RangeNoiseStdDevFraction > 0.0f;

		// The second return's arrays exist only in dual mode; same layouts as the first's. It carries
		// no colors: both echoes of a beam come from the same pixel, so they would repeat the first's.
		float* SecondDistancesData = nullptr;
		float* SecondIntensitiesData = nullptr;
		uint32_t* SecondLabelsData = nullptr;
		char* SecondReflectivitiesData = nullptr;
		if (bDual)
		{
			ScanSegmentOut.mutable_second_reflectivities()->assign(static_cast<size_t>(NumReturns), '\0');
			SecondReflectivitiesData = ScanSegmentOut.mutable_second_reflectivities()->data();
			std::string* const SecondDistancesOut = ScanSegmentOut.mutable_second_distances_m();
			SecondDistancesOut->resize(static_cast<size_t>(NumReturns) * sizeof(float));
			SecondDistancesData = reinterpret_cast<float*>(SecondDistancesOut->data());
			std::string* const SecondIntensitiesOut = ScanSegmentOut.mutable_second_intensities();
			SecondIntensitiesOut->resize(static_cast<size_t>(NumReturns) * sizeof(float));
			SecondIntensitiesData = reinterpret_cast<float*>(SecondIntensitiesOut->data());
			std::string* const SecondLabelsOut = ScanSegmentOut.mutable_second_labels();
			SecondLabelsOut->resize(static_cast<size_t>(NumReturns) * sizeof(uint32_t));
			SecondLabelsData = reinterpret_cast<uint32_t*>(SecondLabelsOut->data());
		}

		// Per-scan constants for the loop below. The incidence test compares cosines, which is the
		// same test as comparing angles (cosine is monotonic over [0, 180] degrees) without an acos
		// per return, and the world-to-sensor normal transform is the inverse rotation and scale
		// taken once rather than inverted per return.
		const double CosMaxAngleOfIncidence = FMath::Cos(FMath::DegreesToRadians(Read.MaxAngleOfIncidence));
		const double SinMaxAngleOfIncidence = FMath::Sin(FMath::DegreesToRadians(Read.MaxAngleOfIncidence));
		// MaxDistance for the reach test below, with a relative margin far wider than the rounding in
		// the intersection it stands in for, so a beam it rules out could not have returned.
		const double MaxDistanceWithMargin = Read.MaxDistance * (1.0 + 1e-4);
		// A pixel's point is depth * (1, X, -Y) at image plane location (X, Y), so stepping one
		// column adds StepX to the second component and one row subtracts StepY from the third.
		const FVector ColumnRayStep(0.0, Read.ImagePlanePixelStep.X, 0.0);
		const FVector RowRayStep(0.0, 0.0, -Read.ImagePlanePixelStep.Y);
		const int32 ImageWidth = Read.ImageSize.X;
		const int32 ImageHeight = Read.ImageSize.Y;
		const FQuat InverseCaptureRotation = Read.CaptureTransform.GetRotation().Inverse();
		const FVector InverseCaptureScale = FTransform::GetSafeScaleReciprocal(Read.CaptureTransform.GetScale3D());

		// H-outer, V-inner layout: each ParallelFor iteration owns a contiguous V-length stripe
		// of every output array, so threads never share cache lines.
		ParallelFor(Read.HorizontalBeams, [&Read, BeamSamples, CosMaxAngleOfIncidence, SinMaxAngleOfIncidence, MaxDistanceWithMargin,
			ColumnRayStep, RowRayStep, ImageWidth, ImageHeight, InverseCaptureRotation, InverseCaptureScale,
			DistancesData, IntensitiesData, LabelsData, AzimuthsData, ElevationsData, ReflectivitiesData, ColorsData, ColorEncoding,
			MediaPixels, ReturnMode, bDual, MinDetectableIntensity, bRangeNoise,
			SecondDistancesData, SecondIntensitiesData, SecondLabelsData, SecondReflectivitiesData](int32 HorizontalBeam)
		{
			for (int32 VerticalBeam = 0; VerticalBeam < Read.VerticalBeams; ++VerticalBeam)
			{
				const FTempoLidarBeamSample& Sample = (*BeamSamples)[HorizontalBeam * Read.VerticalBeams + VerticalBeam];
				const PixelType& Pixel = Read.Image[Sample.PixelIndex];
				// Both pixel formats discretize inverse depth to 24 bits (2^24 levels).
				constexpr float MaxDiscreteDepthValue = GTempoCamera_Max_Discrete_Depth;
				const float NearestDepth = Pixel.Depth(Read.MinDepth, Read.MaxDepth, MaxDiscreteDepthValue);
				const FVector NearestDirection(Sample.NearestDirectionUnit);
				const FVector RayDirectionUnit(Sample.RayDirectionUnit);
				const float NearestDistance = NearestDepth / Sample.DepthToDistanceDivisor;
				const FVector NearestPoint = NearestDirection * NearestDistance;

				// Whatever the surface's orientation, a plane through NearestPoint that the beam meets
				// within the incidence cutoff is hit no nearer than
				// NearestDistance * (1 - |NearestDirection - RayDirectionUnit| / cos(MaxAngleOfIncidence)).
				// Where that is past MaxDistance (sky, ground out of range) there is no surface echo, so
				// the surface normal is not estimated at all.
				const double ReachPastMax = NearestDistance - MaxDistanceWithMargin;
				const bool bSurfaceOutOfReach = ReachPastMax > 0.0 && CosMaxAngleOfIncidence > 0.0
					&& FMath::Square(ReachPastMax * CosMaxAngleOfIncidence)
						> (NearestDirection - RayDirectionUnit).SizeSquared() * FMath::Square(static_cast<double>(NearestDistance));

				// The surface echo, as before participating media: none past the max angle of
				// incidence or the max distance.
				FTempoLidarEcho Surface;
				if (!bSurfaceOutOfReach)
				{
					// Without materials there is no rendered normal. Where the neighbors don't give a plane
					// either, the surface is taken to face the sensor.
					constexpr bool bDepthOnlyPixel = std::is_same_v<PixelType, FLidarPixelDepthOnly>;
					const FVector LocalNormal = bDepthOnlyPixel
						? -NearestDirection
						: InverseCaptureScale * InverseCaptureRotation.RotateVector(Pixel.Normal());

					// The rendered normal carries the material's normal map. That is right for how much
					// light comes back, but not for where the surface is, so the plane the beam is
					// intersected with, and the incidence cutoff, take their normal from the geometry:
					// the neighboring pixels' points, rebuilt from their depths.
					const FVector NearestRay = NearestDirection / Sample.DepthToDistanceDivisor;
					const int32 Column = Sample.PixelIndex % ImageWidth;
					const int32 Row = Sample.PixelIndex / ImageWidth;
					FVector NeighborPoints[4];
					const FVector* Neighbors[4] = { nullptr, nullptr, nullptr, nullptr };
					auto AddNeighbor = [&](int32 Slot, int32 PixelOffset, const FVector& RayOffset)
					{
						const float Depth = Read.Image[Sample.PixelIndex + PixelOffset].Depth(Read.MinDepth, Read.MaxDepth, MaxDiscreteDepthValue);
						NeighborPoints[Slot] = (NearestRay + RayOffset) * Depth;
						Neighbors[Slot] = &NeighborPoints[Slot];
					};
					if (Column > 0) { AddNeighbor(0, -1, -ColumnRayStep); }
					if (Column < ImageWidth - 1) { AddNeighbor(1, 1, ColumnRayStep); }
					if (Row > 0) { AddNeighbor(2, -ImageWidth, -RowRayStep); }
					if (Row < ImageHeight - 1) { AddNeighbor(3, ImageWidth, RowRayStep); }
					FVector SurfaceNormal;
					EstimateLidarSurfaceNormal(NearestPoint, Neighbors, LocalNormal, SinMaxAngleOfIncidence, SurfaceNormal);
					const double CosAngleOfIncidence = FVector::DotProduct(SurfaceNormal, -RayDirectionUnit);
					// A bump can face away from a beam whose surface faces it; it returns nothing then,
					// not a negative intensity.
					const double CosShadingIncidence = FMath::Max(0.0, FVector::DotProduct(bDepthOnlyPixel ? SurfaceNormal : LocalNormal.GetSafeNormal(), -RayDirectionUnit));

					if (CosAngleOfIncidence >= CosMaxAngleOfIncidence)
					{
						// The intersection depends only on the ray's direction, so the unit vector
						// serves as the second point on the line.
						const FPlane SurfacePlane(NearestPoint, SurfaceNormal);
						const FVector HitPoint = FMath::LinePlaneIntersection(FVector::ZeroVector, RayDirectionUnit, SurfacePlane);

						const double Distance = HitPoint.Length();
						if (Distance <= Read.MaxDistance)
						{
							Surface.Distance = static_cast<float>(FMath::Max(Read.MinDistance, Distance));
							Surface.Intensity = static_cast<float>(CosShadingIncidence * Read.IntensitySaturationDistance / FMath::Max(Read.IntensitySaturationDistance, Distance));
							Surface.ReflectivityByte = Pixel.ReflectivityByte();
							Surface.Label = static_cast<uint8>(Pixel.Label());
							Surface.bValid = true;
						}
					}
				}

				// Through participating media the surface echo comes back attenuated both ways, and
				// the medium adds an echo of its own.
				FTempoLidarEcho Medium;
				Medium.bMedium = true;
				if (MediaPixels)
				{
					const FTempoLidarMediaPixel& Media = MediaPixels[Sample.PixelIndex];
					const float Transmittance = Media.SurfaceTransmittance();
					Surface.Intensity *= Transmittance * Transmittance;
					if (Surface.Intensity < MinDetectableIntensity)
					{
						Surface.bValid = false;
					}
					if (Media.HasMediumEcho())
					{
						Medium.Distance = Media.MediumRange(static_cast<float>(Read.MaxDistance));
						Medium.Intensity = Media.MediumIntensity();
						if (Read.bMediaReflectivityFromReturn)
						{
							// What a perpendicular surface at this range returns per unit reflectivity.
							const float Falloff = static_cast<float>(Read.IntensitySaturationDistance / FMath::Max(Read.IntensitySaturationDistance, static_cast<double>(Medium.Distance)));
							Medium.ReflectivityByte = static_cast<uint8>(FMath::Clamp(FMath::RoundToInt(255.0f * Medium.Intensity / FMath::Max(Falloff, UE_SMALL_NUMBER)), 0, 255));
						}
						else
						{
							Medium.ReflectivityByte = Media.MediumReflectivityByte();
						}
						Medium.Label = Read.MediumEchoLabel != 0 ? Read.MediumEchoLabel : Media.MediumLabel();
						Medium.bValid = Medium.Intensity >= MinDetectableIntensity
							&& Medium.Distance >= Read.MinDistance && Medium.Distance <= Read.MaxDistance;
					}
				}

				const int32 Idx = HorizontalBeam * Read.VerticalBeams + VerticalBeam;

				// Range noise is the sensor's timing error, so it applies to each echo it times,
				// before it chooses between them: First and Last compare the ranges it measured.
				// Each echo draws by its kind, not by the slot it is reported in, so which return
				// mode is set does not change a given echo's noise.
				if (bRangeNoise)
				{
					auto AddRangeNoise = [&Read, Idx](FTempoLidarEcho& Echo, uint32 EchoIndex)
					{
						if (Echo.bValid)
						{
							Echo.Distance = ApplyLidarRangeNoise(Echo.Distance,
								LidarRangeNoiseSample(Read.RangeNoiseStream, static_cast<uint32>(Idx), EchoIndex),
								Read.RangeNoiseStdDev, Read.RangeNoiseStdDevFraction,
								static_cast<float>(Read.MinDistance), static_cast<float>(Read.MaxDistance));
						}
					};
					AddRangeNoise(Surface, 0u);
					AddRangeNoise(Medium, 1u);
				}

				FTempoLidarEcho Primary;
				FTempoLidarEcho Secondary;
				SelectLidarReturns(ReturnMode, Surface, Medium, Primary, Secondary);

				// Already negated into the client's right-handed frame, and offset by the tile yaw.
				AzimuthsData[Idx] = Sample.AzimuthRad;
				ElevationsData[Idx] = Sample.ElevationRad;

				// A medium echo reports the medium's label and, as reflectivity, the equivalent surface
				// reflectivity of its return or its albedo estimate (bMediaReflectivityFromReturn).
				// For a non-return (Distance == 0) the label and reflectivity are meaningless but
				// harmless, mirroring how colors are written unconditionally.
				auto WriteEcho = [&](const FTempoLidarEcho& Echo, float* Distances, float* Intensities, uint32_t* Labels, char* Reflectivities)
				{
					Distances[Idx] = Echo.bValid ? QuantityConverter<CM2M>::Convert(Echo.Distance) : 0.0f;
					Intensities[Idx] = Echo.bValid ? Echo.Intensity : 0.0f;
					Labels[Idx] = Echo.bValid ? Echo.Label : Pixel.Label();
					Reflectivities[Idx] = static_cast<char>(Echo.bValid ? Echo.ReflectivityByte : Pixel.ReflectivityByte());
				};
				WriteEcho(Primary, DistancesData, IntensitiesData, LabelsData, ReflectivitiesData);
				if (bDual)
				{
					WriteEcho(Secondary, SecondDistancesData, SecondIntensitiesData, SecondLabelsData, SecondReflectivitiesData);
				}

				// The color, for either echo, is what the pixel rendered.
				if constexpr (std::is_same_v<PixelType, FLidarPixelWithColor>)
				{
					char* const ColorOut = ColorsData + Idx * 3;
					if (ColorEncoding == EColorImageEncoding::BGR8)
					{
						ColorOut[0] = static_cast<char>(Pixel.B());
						ColorOut[1] = static_cast<char>(Pixel.G());
						ColorOut[2] = static_cast<char>(Pixel.R());
					}
					else
					{
						ColorOut[0] = static_cast<char>(Pixel.R());
						ColorOut[1] = static_cast<char>(Pixel.G());
						ColorOut[2] = static_cast<char>(Pixel.B());
					}
				}
			}
		});

		switch (ReturnMode)
		{
		case ETempoLidarReturnMode::First:
			ScanSegmentOut.set_return_mode(TempoSensors::LidarReturnMode::LRM_FIRST);
			break;
		case ETempoLidarReturnMode::Last:
			ScanSegmentOut.set_return_mode(TempoSensors::LidarReturnMode::LRM_LAST);
			break;
		case ETempoLidarReturnMode::Dual:
			ScanSegmentOut.set_return_mode(TempoSensors::LidarReturnMode::LRM_DUAL);
			break;
		case ETempoLidarReturnMode::Strongest:
		default:
			ScanSegmentOut.set_return_mode(TempoSensors::LidarReturnMode::LRM_STRONGEST);
			break;
		}

		Read.ExtractMeasurementHeader(TransmissionTime, ScanSegmentOut.mutable_header());

		ScanSegmentOut.set_scan_count(Read.NumCaptureComponents);
		ScanSegmentOut.set_horizontal_beams(Read.HorizontalBeams);
		ScanSegmentOut.set_vertical_beams(Read.VerticalBeams);
		// Distances are emitted in meters (see CM2M conversion above), so the range is too.
		ScanSegmentOut.mutable_distance_range_m()->set_min(QuantityConverter<CM2M>::Convert(Read.MinDistance));
		ScanSegmentOut.mutable_distance_range_m()->set_max(QuantityConverter<CM2M>::Convert(Read.MaxDistance));
		ScanSegmentOut.mutable_azimuth_range_rad()->set_max(FMath::DegreesToRadians(Read.HorizontalFOV / 2.0 + Read.RelativeYaw));
		ScanSegmentOut.mutable_azimuth_range_rad()->set_min(FMath::DegreesToRadians(-Read.HorizontalFOV / 2.0 + Read.RelativeYaw));
		ScanSegmentOut.mutable_elevation_range_rad()->set_max(FMath::DegreesToRadians(Read.MaxOutputElevationDeg));
		ScanSegmentOut.mutable_elevation_range_rad()->set_min(FMath::DegreesToRadians(Read.MinOutputElevationDeg));

		return true;
	}
}

bool TTextureRead<FLidarPixel>::Decode(float TransmissionTime, TempoSensors::LidarScanSegment& ScanSegmentOut) const
{
	return DecodeLidarRead(*this, TransmissionTime, ScanSegmentOut);
}

bool TTextureRead<FLidarPixelWithColor>::Decode(float TransmissionTime, TempoSensors::LidarScanSegment& ScanSegmentOut) const
{
	return DecodeLidarRead(*this, TransmissionTime, ScanSegmentOut);
}

bool TTextureRead<FLidarPixelDepthOnly>::Decode(float TransmissionTime, TempoSensors::LidarScanSegment& ScanSegmentOut) const
{
	return DecodeLidarRead(*this, TransmissionTime, ScanSegmentOut);
}

TArray<FLidarScanRequest> UTempoLidar::TakeRequestsAnsweredBy_Locked(const FTextureRead& Read)
{
	const bool bLabelsRendered = VisitSharedRead(Read, [](const auto& Shared) { return Shared.bLabelsRendered; });
	const bool bReadDepthOnly = Read.GetType() == TEXT("LidarDepthOnlyShared");
	if (bLabelsRendered)
	{
		bLabelRequestAnsweredSinceCapture |= AnyRequestsLabels(PendingRequests);
		return MoveTemp(PendingRequests);
	}
	// A read captured without its custom depth pass has all-zero labels. A request that wants labels
	// waits for the first read that has them, which RenderCapture renders while one is pending. Only
	// the streams this read answers become the last answered (DecodeAndRespond_Locked), so the next
	// read waits for each of them to ask again, as after any other read.
	TArray<FLidarScanRequest> Answered;
	TArray<FLidarScanRequest> Waiting;
	for (FLidarScanRequest& Pending : PendingRequests)
	{
		if (bReadDepthOnly ? !NeedsMaterials(Pending) : Pending.Request.exclude_labels())
		{
			Answered.Add(MoveTemp(Pending));
		}
		else
		{
			Waiting.Add(MoveTemp(Pending));
		}
	}
	PendingRequests = MoveTemp(Waiting);
	return Answered;
}

TFuture<void> UTempoLidar::DecodeAndRespond_Locked(TSharedPtr<FTextureRead> Read, TArray<FLidarScanRequest> Requests, double TransmissionTime)
{
	// A decode that answers nobody leaves the last answered streams standing: they may still be
	// writing, and the next read waits for them as before.
	if (!Requests.IsEmpty())
	{
		LastAnsweredStreams.Reset();
		for (const FLidarScanRequest& Request : Requests)
		{
			LastAnsweredStreams.Add(Request.ResponseContinuation.GetHandle());
		}
	}

	DecodesInFlight->fetch_add(1);
	TFuture<void> Future = Async(EAsyncExecution::TaskGraph, [
		Read = MoveTemp(Read),
		Requests = MoveTemp(Requests),
		TransmissionTimeCpy = TransmissionTime,
		InFlight = DecodesInFlight
		]
	{
		TRACE_CPUPROFILER_EVENT_SCOPE(TempoLidarDecodeAndRespond);

		const bool bWithColor = Read->GetType() == TEXT("LidarColorShared");
		const bool bReadDepthOnly = Read->GetType() == TEXT("LidarDepthOnlyShared");
		TArray<TUniquePtr<FTextureRead>> TextureReads = VisitSharedRead(*Read, [](auto& Shared) { return Shared.SplitIntoSlices(); });

		TArray<TempoSensors::LidarScanSegment> Segments;
		Segments.SetNum(TextureReads.Num());
		// A slice that fails to decode is withheld rather than sent empty, so a client counting
		// segments per sweep sees a missing one, not a malformed one.
		TArray<bool> Decoded;
		Decoded.SetNumZeroed(TextureReads.Num());
		if (!Requests.IsEmpty())
		{
			ParallelFor(TextureReads.Num(), [&TextureReads, &Segments, &Decoded, TransmissionTimeCpy, bWithColor, bReadDepthOnly](int Index)
			{
				TRACE_CPUPROFILER_EVENT_SCOPE(TempoLidarDecode);
				if (bWithColor)
				{
					Decoded[Index] = static_cast<TTextureRead<FLidarPixelWithColor>*>(TextureReads[Index].Get())->Decode(TransmissionTimeCpy, Segments[Index]);
				}
				else if (bReadDepthOnly)
				{
					Decoded[Index] = static_cast<TTextureRead<FLidarPixelDepthOnly>*>(TextureReads[Index].Get())->Decode(TransmissionTimeCpy, Segments[Index]);
				}
				else
				{
					Decoded[Index] = static_cast<TTextureRead<FLidarPixel>*>(TextureReads[Index].Get())->Decode(TransmissionTimeCpy, Segments[Index]);
				}
			});
		}

		TRACE_CPUPROFILER_EVENT_SCOPE(TempoLidarRespond);
		for (int32 Index = 0; Index < Segments.Num(); ++Index)
		{
			if (!Decoded[Index])
			{
				continue;
			}
			for (const auto& Request : Requests)
			{
				Request.ResponseContinuation.ExecuteIfBound(Segments[Index], grpc::Status_OK);
			}
		}
		InFlight->fetch_sub(1);
	});

	return Future;
}

void UTempoLidar::LaunchDecodeForRead_AnyThread(const TSharedRef<FTextureRead>& Read)
{
	if (DecodesInFlight->load() != 0)
	{
		return;
	}

	// A read is decoded only for the requests waiting for it; with none it is kept for the game
	// thread's next send, exactly as before.
	FScopeLock RequestsLock(&RequestsMutex);
	if (DecodesInFlight->load() != 0 || PendingRequests.IsEmpty())
	{
		return;
	}
	// Nor while a stream the last decode answered hasn't asked again: its last response may still be
	// being written, and this read would be lost to it (see HasPendingMeasurementRequests). Whether
	// that stream has closed instead is the server's to say, on the game thread, whose send then takes
	// the read.
	if (!HaveLastAnsweredStreamsAsked_Locked())
	{
		return;
	}
	TSharedPtr<FTextureRead> TextureRead = TextureReadQueue.ClaimIfHead(Read);
	if (!TextureRead)
	{
		return;
	}
	bColorRequestedSinceSend |= AnyRequestsColor(PendingRequests);
	bAnsweredSinceSend = true;
	bMaterialsRequestedSinceSend |= AnyNeedsMaterials(PendingRequests);
	// With only requests that want labels waiting, a read without them is decoded for nobody, as at the
	// game thread's send, rather than held at the head of the queue in front of the labeled read.
	TArray<FLidarScanRequest> Requests = TakeRequestsAnsweredBy_Locked(*TextureRead);
	// What the game thread's next send would stamp: the read was captured at the end of a tick, after
	// the last send, and the world's clock reads its capture time until the next tick.
	const double TransmissionTime = FMath::Max(LastSendTimeSeconds, TextureRead->CaptureTime);
	WatcherDecodes.Add(DecodeAndRespond_Locked(MoveTemp(TextureRead), MoveTemp(Requests), TransmissionTime));
}

void UTempoLidar::WaitForDecodes()
{
	TArray<TFuture<void>> Decodes;
	{
		FScopeLock RequestsLock(&RequestsMutex);
		Decodes = MoveTemp(WatcherDecodes);
	}
	for (const TFuture<void>& Decode : Decodes)
	{
		Decode.Wait();
	}
}

void UTempoLidar::BeginPlay()
{
	Super::BeginPlay();

	FScopeLock Lock(&LaunchHandle->Lock);
	LaunchHandle->Lidar = this;
}

void UTempoLidar::EndPlay(const EEndPlayReason::Type EndPlayReason)
{
	// The sensor service waits for a sensor's decodes only while the sensor is active in its world,
	// and a level change cleans the world up after its actors' EndPlay. A decode the watcher launched
	// after that wait would answer the streams of a world being torn down, during its garbage
	// collection. So no launch starts after this one, and the ones already launched finish here.
	{
		FScopeLock Lock(&LaunchHandle->Lock);
		LaunchHandle->Lidar = nullptr;
	}
	WaitForDecodes();

	Super::EndPlay(EndPlayReason);
}

void UTempoLidar::SetColorEnabled(bool bColorEnabledIn)
{
	if (bColorEnabled == bColorEnabledIn)
	{
		return;
	}

	UE_LOG(LogTempoSensors, Display, TEXT("Setting owner: %s lidar: %s color enabled: %d"), *GetOwnerName(), *GetSensorName(), bColorEnabledIn);

	bColorEnabled = bColorEnabledIn;
	// Color wins, and ApplyColorEnabled rebuilds the atlas for it.
	bDepthOnly = false;
	ApplyColorEnabled();
}

bool UTempoLidar::CanRenderDepthOnly() const
{
	const UWorld* World = GetWorld();
	return CVarLidarDepthOnly.GetValueOnGameThread() && !bSimulateParticipatingMedia
		&& World && TempoMultiViewCapture::CanDepthPassBeComplete(World->Scene);
}

void UTempoLidar::SetDepthOnly(bool bDepthOnlyIn)
{
	if (bDepthOnly == bDepthOnlyIn)
	{
		return;
	}

	UE_LOG(LogTempoSensors, Display, TEXT("Setting owner: %s lidar: %s depth only: %d"), *GetOwnerName(), *GetSensorName(), bDepthOnlyIn);

	bDepthOnly = bDepthOnlyIn;
	if (bDepthOnly)
	{
		// Without this a scene depth capture still renders materials and lighting.
		if (IConsoleVariable* Optimization = IConsoleManager::Get().FindConsoleVariable(TEXT("r.SceneCapture.DepthPrepassOptimization")))
		{
			if (Optimization->GetInt() == 0)
			{
				Optimization->Set(1, ECVF_SetByCode);
			}
		}
	}
	for (FTempoLidarTile& Tile : Tiles)
	{
		Tile.bCameraCut = true;
		// What KeepMovingPrimitivesInDepthPass set, which only depth-only captures want.
		Tile.PostProcessSettings.bOverride_MotionBlurPerObjectSize = false;
	}
	if (UTempoCoreUtils::IsGameWorld(this))
	{
		InitSharedRenderTarget();
	}
}

void UTempoLidar::ApplyFamilyRenderSettings()
{
	// Color mode uses Lumen + ray tracing + the full tonemap/AE/show-flag set so the WithColor PPM
	// samples a realistically lit scene; the no-color path strips those out for the fast aux-only
	// render. Reset the PostProcessSettings and ShowFlags blocks before reapplying so toggling off
	// cleanly drops the Lumen/MegaLights overrides set by the helper.
	PostProcessSettings = FPostProcessSettings();
	ShowFlags = FEngineShowFlags(ESFIM_Game);
	if (bColorEnabled)
	{
		ApplyPhotorealisticRenderSettings(PostProcessSettings, ShowFlags, bUseRayTracingIfEnabled);
		// TSR's sub-pixel jitter is great for full-screen rendering but produces visible
		// per-frame jitter in lidar returns — each beam reads a single pixel and TSR shifts
		// which pixel that is across frames. Temporal accumulation isn't needed for a sensor
		// that integrates once per beam, so turn it off (the camera helper turned it on).
		ShowFlags.SetTemporalAA(false);
		ShowFlags.SetAntiAliasing(false);
	}
	else
	{
		OptimizeShowFlagsForNoColor(ShowFlags);
		bUseRayTracingIfEnabled = false;
	}

	if (bSimulateParticipatingMedia)
	{
		// The media profile is built from the fog the camera would render, read off the renderer's
		// per-view fog constants and, for volumetric fog, its froxel grid. Both exist only when fog
		// renders for the family, so render it (the no-color PPM ignores the resulting color).
		ShowFlags.SetFog(true);
		ShowFlags.SetVolumetricFog(true);
	}
}

void UTempoLidar::ApplyColorEnabled()
{
	ApplyFamilyRenderSettings();

	// Swap each active tile's PPM to the matching variant. ApplyTilePostProcess retires the old
	// MID if its parent material doesn't match the bColorEnabled-selected one.
	for (FTempoLidarTile& Tile : Tiles)
	{
		if (Tile.bActive)
		{
			ApplyTilePostProcess(Tile);
			// Force a camera cut on the next render: TAA history from the previous render mode
			// is invalid because the post-process pipeline (and exposure) is being swapped.
			Tile.bCameraCut = true;
		}
	}

	// The atlas pixel format depends on bColorEnabled. Any in-flight reads reference the old
	// format's staging textures, so drop them and rebuild the shared RT + staging ring at the
	// new size. This is the same drain-and-reinit path the depth toggle takes on the camera.
	if (UTempoCoreUtils::IsGameWorld(this))
	{
		InitSharedRenderTarget();
	}
}

// ------------------------------------------------------------------------------------
// Shared RT / capture timer
// ------------------------------------------------------------------------------------

void UTempoLidar::InitRenderTarget()
{
	// The lidar primary never renders its own CaptureScene (ShouldManageOwnReadback / Timer both
	// return false); SharedTextureTarget is the only RT it manages. Do NOT call Super::InitRenderTarget
	// because that would allocate the inherited TextureTarget + staging textures we never use.
	InitSharedRenderTarget();
}

void UTempoLidar::InitSharedRenderTarget()
{
	// Walk active slices in Left->Center->Right order, assigning each its horizontal offset
	// within the packed RT. Packed width is the running sum; packed height is the max slice height.
	int32 PackedX = 0;
	int32 MaxY = 0;
	for (FTempoLidarTile& Tile : Tiles)
	{
		if (!Tile.bActive)
		{
			continue;
		}
		Tile.SliceDestOffsetX = PackedX;
		PackedX += Tile.SizeXY.X;
		MaxY = FMath::Max(MaxY, Tile.SizeXY.Y);
	}

	if (PackedX <= 0 || MaxY <= 0)
	{
		return;
	}

	// Drop pending reads BEFORE swapping the RT pointer, not after. Otherwise the render thread
	// can pick up OnRenderCompleted between the SharedTextureTarget swap and the queue Empty(),
	// iterate stale in-flight reads (still pointing at old 8B staging), and feed them the new 16B
	// RT — Read() then issues CopyTexture(NEW_RT, OLD_STAGING) with mismatched per-pixel sizes and
	// the subsequent map+memcpy crashes in _platform_memmove. Empty()-then-swap closes that window;
	// the captured TSharedPtr in the pending render-command closure still keeps the old RT+staging
	// pair alive together until it runs.
	TextureReadQueue.Empty();

	SharedTextureTarget = NewObject<UTextureRenderTarget2D>(this);
	SharedTextureTarget->TargetGamma = GetDefault<UTempoSensorsSettings>()->GetSceneCaptureGamma();
	SharedTextureTarget->bGPUSharedFlag = true;
	if (bColorEnabled)
	{
		// 4x float32 lanes per pixel, used as raw 32-bit byte carriers. The WithColor PPM writes
		// asfloat(packed_uint) into each lane; FLidarPixelWithColor reads the same 16 bytes back
		// as uint32[4]. UTextureRenderTarget2D::IsSupportedFormat rejects PF_R32G32B32A32_UINT for
		// PPM render targets, so we use the float variant — same stride, same memory pattern.
		SharedTextureTarget->RenderTargetFormat = ETextureRenderTargetFormat::RTF_RGBA32f;
		SharedTextureTarget->InitCustomFormat(PackedX, MaxY, EPixelFormat::PF_A32B32G32R32F, true);
	}
	else if (bDepthOnly)
	{
		SharedTextureTarget->RenderTargetFormat = ETextureRenderTargetFormat::RTF_R32f;
		SharedTextureTarget->InitCustomFormat(PackedX, MaxY, EPixelFormat::PF_R32_FLOAT, true);
	}
	else
	{
		SharedTextureTarget->RenderTargetFormat = ETextureRenderTargetFormat::RTF_RGBA16f;
		SharedTextureTarget->InitCustomFormat(PackedX, MaxY, EPixelFormat::PF_A16B16G16R16, true);
	}

	AllocateStagingTextures(SharedTextureTarget->SizeX, SharedTextureTarget->SizeY, SharedTextureTarget->GetFormat());

	// The media results are read back through their own ring, sized like the atlas so every tile's
	// view rect indexes both the same way.
	if (bSimulateParticipatingMedia)
	{
		MediaStagingRing.Allocate(GetName() + TEXT(" Media"), GetNumStagingTextures(), SharedTextureTarget->SizeX, SharedTextureTarget->SizeY,
			FTempoLidarParticipatingMediaViewExtension::ResultsFormat);
	}
	else
	{
		MediaStagingRing.Release();
		if (MediaExtension.IsValid())
		{
			MediaExtension->ReleaseResources();
		}
	}
}

int32 UTempoLidar::GetNumActiveTiles() const
{
	int32 Count = 0;
	for (const FTempoLidarTile& Tile : Tiles)
	{
		if (Tile.bActive)
		{
			++Count;
		}
	}
	return Count;
}

void UTempoLidar::RenderCapture()
{
	// SharedTextureTarget and its resource are validated by the base MaybeMarkPendingCapture, but
	// we need the resource pointer here so the render command closure can capture it by value.
	FTextureRenderTargetResource* SharedRTResource = SharedTextureTarget->GameThread_GetRenderTargetResource();

	UWorld* World = GetWorld();
	FSceneInterface* Scene = World ? World->Scene : nullptr;
	if (!Scene)
	{
		return;
	}

	bool bLabelsPending;
	{
		// A request still waiting counts toward the next capture too, even if a decode takes it first.
		FScopeLock RequestsLock(&RequestsMutex);
		bRequestedSinceCapture = !PendingRequests.IsEmpty();
		bLabelsPending = AnyRequestsLabels(PendingRequests);
		// The debounce also counts from the last response with labels: a streaming client asks again
		// only after it, and its first request may have arrived long before.
		if (bLabelRequestAnsweredSinceCapture)
		{
			LastLabelRequestFrame = GFrameCounter;
			bLabelRequestAnsweredSinceCapture = false;
		}
	}

	// Like the camera, the lidar renders its tiles via RenderTiles' own FSceneRenderer and never
	// calls UpdateSceneCaptureContents, so expand FRayTracingScene's readback rings here before
	// rendering or the engine-default ring of 4 overruns once several sensors capture per frame.
	EnsureRayTracingReadbackBuffersExpanded(Scene);

	// The no-color lidar renders with ray tracing off (bUseRayTracingIfEnabled = false, Lumen forced to
	// None per view), so without this the render's EndFrame() would delete the readback buffers the main
	// viewport's ray-tracing scene still has copies in flight against. Also enqueued before RenderTiles.
	PinRayTracingSceneUsedThisFrame(Scene);

	// Per-tile view origin (shared across tiles) — the lidar's world location.
	const FTransform LidarWorld = GetComponentToWorld();
	const FVector ViewLocation = LidarWorld.GetTranslation();
	const FQuat LidarWorldRotation = LidarWorld.GetRotation();

	// Axis swap for UE view rotation convention: view x = world z, view y = world x, view z = world y.
	const FMatrix ViewAxisSwap(
		FPlane(0, 0, 1, 0),
		FPlane(1, 0, 0, 0),
		FPlane(0, 1, 0, 0),
		FPlane(0, 0, 0, 1));

	// Build per-tile view setups and per-slice reads. Each tile's ViewRect inside the atlas is
	// (SliceDestOffsetX, 0) to (SliceDestOffsetX + SizeXY.X, SizeXY.Y), matching the pack layout
	// FLidarSharedTextureRead::SplitIntoSlices expects.
	const int32 NumActiveTiles = GetNumActiveTiles();
	double MinOutputElevationDeg, MaxOutputElevationDeg;
	GetOutputElevationRangeDeg(MinOutputElevationDeg, MaxOutputElevationDeg);
	TArray<TempoMultiViewCapture::FViewSetup> ViewSetups;
	ViewSetups.Reserve(NumActiveTiles);

	TArray<TUniquePtr<TTextureRead<FLidarPixel>>> Slices;
	TArray<TUniquePtr<TTextureRead<FLidarPixelWithColor>>> SlicesWithColor;
	TArray<TUniquePtr<TTextureRead<FLidarPixelDepthOnly>>> SlicesDepthOnly;
	if (bColorEnabled)
	{
		SlicesWithColor.Reserve(NumActiveTiles);
	}
	else
	{
		Slices.Reserve(NumActiveTiles);
	}

	const double CaptureTime = World->GetTimeSeconds();

	// Ticks since the tiles last rendered, for the volumetric fog history blend (see
	// FScopedVolumetricFogHistoryRescale). One setting for the family, so the largest tile factor;
	// tiles capture together and only differ when one was just activated.
	const double SceneTickDeltaSeconds = World->GetDeltaSeconds();
	float MaxExtrapolationFactor = 1.0f;

	// Participating media are simulated by a view extension gathered into this render only, whose
	// results the read picks up next to the atlas. The staging ring is allocated with the atlas;
	// without it (a reconfigure not yet applied) render without media rather than pair the read with
	// nothing.
	FTempoLidarParticipatingMediaViewExtension* MediaExt = bSimulateParticipatingMedia && !bDepthOnly ? GetOrCreateMediaExtension() : nullptr;
	const bool bMedia = MediaExt != nullptr && MediaStagingRing.IsValid(FTempoLidarParticipatingMediaViewExtension::ResultsFormat);

	int32 PackedX = 0;
	int32 MaxY = 0;
	for (FTempoLidarTile& Tile : Tiles)
	{
		if (!Tile.bActive)
		{
			continue;
		}

		// Tile world rotation = lidar world rotation * tile yaw; view matrix is the inverse
		// quaternion followed by the capture-view axis swap.
		const FQuat TileWorldRotation = LidarWorldRotation * FRotator(0.0, Tile.YawOffset, 0.0).Quaternion();
		FMatrix ViewRotationMatrix = FQuatRotationMatrix(TileWorldRotation.Inverse()) * ViewAxisSwap;

		// Perspective projection matching the tile's SizeXY + EffectiveFOVAngle. EffectiveFOVAngle
		// is the padded beam FOV (covers AzimuthOffsetDeg); the rendered pixel grid must span at
		// least this range so calibrated rays don't fall outside it. Near-clip from the primary's
		// override (or the engine default) — lidar tiles historically inherit this.
		const float UnscaledFOV = Tile.EffectiveFOVAngle * (float)PI / 360.0f;
		const float ViewFOV = FMath::Atan((1.0f + Overscan) * FMath::Tan(UnscaledFOV));
		const float NearClip = bOverride_CustomNearClippingPlane ? CustomNearClippingPlane : GNearClippingPlane;
		const FIntPoint TileSize = Tile.SizeXY;
		const float YAxisMultiplier = static_cast<float>(TileSize.X) / static_cast<float>(TileSize.Y);

		FMatrix ProjectionMatrix;
#if ENGINE_MAJOR_VERSION == 5 && ENGINE_MINOR_VERSION >= 8
		// ERHIZBuffer was removed in 5.8; an inverted (reversed) Z buffer is now always assumed.
		if (/* DISABLES CODE */ (true))
#else
		if ((int32)ERHIZBuffer::IsInverted)
#endif
		{
			ProjectionMatrix = FReversedZPerspectiveMatrix(ViewFOV, ViewFOV, 1.0f, YAxisMultiplier, NearClip, NearClip);
		}
		else
		{
			ProjectionMatrix = FPerspectiveMatrix(ViewFOV, ViewFOV, 1.0f, YAxisMultiplier, NearClip, NearClip);
		}

		if (bDepthOnly)
		{
			TempoMultiViewCapture::KeepMovingPrimitivesInDepthPass(Tile.PostProcessSettings);
		}

		TempoMultiViewCapture::FViewSetup& Setup = ViewSetups.AddDefaulted_GetRef();
		Setup.ViewState = Tile.ViewState.GetReference();
		Setup.PostProcessSettings = &Tile.PostProcessSettings;
		Setup.PostProcessBlendWeight = 1.0f;
		Setup.bCameraCut = Tile.bCameraCut;
		Tile.bCameraCut = false;
		// A camera cut discards the history there would be to rescale.
		if (!Setup.bCameraCut)
		{
			MaxExtrapolationFactor = FMath::Max(MaxExtrapolationFactor,
				FTempoMotionVectorRewarpViewExtension::ComputeExtrapolationFactor(CaptureTime, Tile.LastCaptureWorldTime, SceneTickDeltaSeconds));
		}
		Tile.LastCaptureWorldTime = CaptureTime;
		Setup.ViewLocation = ViewLocation;
		Setup.ViewRotationMatrix = ViewRotationMatrix;
		Setup.ProjectionMatrix = ProjectionMatrix;
		Setup.ViewRect = FIntRect(FIntPoint(Tile.SliceDestOffsetX, 0), FIntPoint(Tile.SliceDestOffsetX + TileSize.X, TileSize.Y));
		Setup.FOV = Tile.FOVAngle;

		// Build the per-slice read with the metadata its Decode path expects.
		const FTransform TileWorldTransform(TileWorldRotation, ViewLocation);
		auto BuildSlice = [&]<typename P>(TArray<TUniquePtr<TTextureRead<P>>>& Out)
		{
			TTextureRead<P>* Slice = new TTextureRead<P>(
				Tile.SizeXY, SequenceId, CaptureTime, GetOwnerName(), GetSensorName(),
				GetComponentTransform(), TileWorldTransform, Tile.FOVAngle,
				Tile.HorizontalBeams, GetEffectiveVerticalBeams(),
				MinOutputElevationDeg, MaxOutputElevationDeg,
				IntensitySaturationDistance, MaxAngleOfIncidence,
				NumActiveTiles, Tile.YawOffset, Tile.MinDepth, Tile.MaxDepth,
				MinDistance, MaxDistance, Tile.BeamSamples, Tile.ImagePlanePixelStep);
			Slice->ReturnMode = ReturnMode;
			Slice->MinDetectableIntensity = MinDetectableIntensity;
			Slice->bMediaReflectivityFromReturn = bMediaReflectivityFromReturn;
			Slice->MediumEchoLabel = static_cast<uint8>(FMath::Clamp(MediumEchoLabel, 0, 255));
			Slice->RangeNoiseStdDev = RangeNoiseStdDev;
			Slice->RangeNoiseStdDevFraction = RangeNoiseStdDevFraction;
			Slice->RangeNoiseStream = LidarRangeNoiseStream(RangeNoiseSeed, SequenceId, static_cast<int32>(&Tile - Tiles));
			if (bMedia)
			{
				Slice->MediaImage.SetNumUninitialized(Tile.SizeXY.X * Tile.SizeXY.Y);
			}
			Out.Emplace(Slice);
		};
		if (bColorEnabled)
		{
			BuildSlice.template operator()<FLidarPixelWithColor>(SlicesWithColor);
		}
		else if (bDepthOnly)
		{
			BuildSlice.template operator()<FLidarPixelDepthOnly>(SlicesDepthOnly);
		}
		else
		{
			BuildSlice.template operator()<FLidarPixel>(Slices);
		}

		PackedX = FMath::Max(PackedX, Tile.SliceDestOffsetX + Tile.SizeXY.X);
		MaxY = FMath::Max(MaxY, Tile.SizeXY.Y);
	}

	if (bMedia)
	{
		FTempoLidarMediaCaptureSetup Setup;
		Setup.ResultsSize = FIntPoint(SharedTextureTarget->SizeX, SharedTextureTarget->SizeY);
		Setup.Sensor.NumBins = MediaRangeBins;
		// The first bin ends at the sensor's minimum range, or at 50 cm when that is closer, so the
		// log spacing does not spend its bins on the first few centimeters. Nothing inside the
		// minimum range returns either way; the resolve only lets it attenuate.
		Setup.Sensor.FirstBinEdge = static_cast<float>(FMath::Max(MinDistance, 50.0));
		Setup.Sensor.MinRange = static_cast<float>(MinDistance);
		Setup.Sensor.MaxRange = static_cast<float>(MaxDistance);
		Setup.Sensor.ExtinctionScale = MediaExtinctionScale;
		Setup.Sensor.TranslucencyExtinctionScale = MediaTranslucencyExtinctionScale;
		Setup.Sensor.TranslucencyAlbedoScale = MediaTranslucencyAlbedoScale;
		Setup.Sensor.Backscatter = MediaBackscatter;
		Setup.Sensor.IntensitySaturationDistance = static_cast<float>(IntensitySaturationDistance);
		Setup.Sensor.bStochastic = bStochasticMediaReturns;
		Setup.Sensor.Seed = static_cast<uint32>(SequenceId);
		Setup.bIncludeTranslucency = bMediaIncludesTranslucency;

		// Fog is labeled through its actors, which render no custom depth of their own. The height
		// fog and the volumetric fog grid, which only exists with a height fog component, carry the
		// label of the height fog the renderer composes, the first registered in the scene, which
		// the extension picks out of every candidate by the scene's id for it; each local fog volume
		// carries its own actor's, so a steam volume and the ambient fog can read differently.
		if (const UTempoActorLabeler* Labeler = World->GetSubsystem<UTempoActorLabeler>())
		{
			for (TObjectIterator<UExponentialHeightFogComponent> It; It; ++It)
			{
				if (!IsValid(*It) || It->GetWorld() != World || !It->IsRegistered() || !It->IsVisible())
				{
					continue;
				}
				FTempoLidarMediaLabeledHeightFog& HeightFog = Setup.LabeledHeightFogs.AddDefaulted_GetRef();
				// The scene keys its fogs by their component's address.
				HeightFog.Id = reinterpret_cast<uint64>(*It);
				HeightFog.Label = static_cast<uint32>(Labeler->GetActorLabelValue(It->GetOwner()).Get(0));
			}
			for (TObjectIterator<ULocalFogVolumeComponent> It; It; ++It)
			{
				if (!IsValid(*It) || It->GetWorld() != World || !It->IsRegistered() || !It->IsVisible())
				{
					continue;
				}
				FTempoLidarMediaLabeledVolume& Volume = Setup.LabeledFogVolumes.AddDefaulted_GetRef();
				Volume.WorldPosition = It->GetComponentTransform().GetTranslation();
				Volume.Label = static_cast<uint32>(Labeler->GetActorLabelValue(It->GetOwner()).Get(0));
			}
		}
		MediaExt->SetCaptureSetup(Setup);
	}

	// Render all views in one family directly into SharedTextureTarget. The media extension is
	// gathered only into this family: active around the render, nothing else can gather it.
	if (bMedia)
	{
		MediaExt->SetActive(true);
	}
	// Labels come only from the custom depth pass; skip it while no client wants them. A request for
	// labels can wait longer than the debounce (a slow lidar, a long readback), so one still pending
	// keeps the pass on too.
	const bool bLabelsNeeded = bLabelsPending || GFrameCounter - LastLabelRequestFrame <= static_cast<uint64>(LabelOffDebounceFrames);
	FTempoCustomDepthSkipViewExtension* CustomDepthSkip = bLabelsNeeded || bDepthOnly ? nullptr : GetOrCreateCustomDepthSkipExtension();
	if (CustomDepthSkip)
	{
		CustomDepthSkip->SetActive(true);
	}
	{
		TempoMultiViewCapture::FScopedVolumetricFogHistoryRescale ScopedFogHistory(MaxExtrapolationFactor);
		TempoMultiViewCapture::RenderTiles(Scene, this, SharedTextureTarget, ViewSetups,
			bDepthOnly ? ESceneCaptureSource::SCS_SceneDepth : ESceneCaptureSource::SCS_FinalColorLDR);
	}
	if (CustomDepthSkip)
	{
		CustomDepthSkip->SetActive(false);
	}
	// A depth-only capture never reaches the custom depth pass, so there is nothing to skip.
	const bool bLabelsRendered = CustomDepthSkip == nullptr && !bDepthOnly;
	if (bMedia)
	{
		MediaExt->SetActive(false);
	}

	TSharedPtr<FTextureRead> NewRead;
	if (bColorEnabled)
	{
		NewRead = MakeShared<TLidarSharedTextureRead<FLidarPixelWithColor>>(
			FIntPoint(PackedX, MaxY), SequenceId, CaptureTime, GetOwnerName(), GetSensorName(),
			GetComponentTransform(), MoveTemp(SlicesWithColor), bLabelsRendered);
	}
	else if (bDepthOnly)
	{
		NewRead = MakeShared<TLidarSharedTextureRead<FLidarPixelDepthOnly>>(
			FIntPoint(PackedX, MaxY), SequenceId, CaptureTime, GetOwnerName(), GetSensorName(),
			GetComponentTransform(), MoveTemp(SlicesDepthOnly), bLabelsRendered);
	}
	else
	{
		NewRead = MakeShared<TLidarSharedTextureRead<FLidarPixel>>(
			FIntPoint(PackedX, MaxY), SequenceId, CaptureTime, GetOwnerName(), GetSensorName(),
			GetComponentTransform(), MoveTemp(Slices), bLabelsRendered);
	}

	NewRead->StagingTexture = AcquireNextStagingTexture();

	// The readback watcher reads this off the render thread and launches the decode straight away,
	// through the lidar's handle, instead of leaving it to the game thread's next poll.
	NewRead->OnReadCompleteOffRenderThread = [Handle = TWeakPtr<FLaunchHandle>(LaunchHandle)](const TSharedRef<FTextureRead>& Read)
	{
		if (const TSharedPtr<FLaunchHandle> Pinned = Handle.Pin())
		{
			FScopeLock Lock(&Pinned->Lock);
			if (Pinned->Lidar)
			{
				Pinned->Lidar->LaunchDecodeForRead_AnyThread(Read);
			}
		}
	};

	if (bMedia)
	{
		// The media results go to their own staging texture, copied behind the render and ahead of
		// the atlas copy, whose fence then covers both.
		const FTextureRHIRef MediaStaging = MediaStagingRing.AcquireNext();
		auto SetMediaStaging = [&]<typename P>()
		{
			auto* SharedRead = static_cast<TLidarSharedTextureRead<P>*>(NewRead.Get());
			SharedRead->MediaStagingTexture = MediaStaging;
			SharedRead->MediaImage.SetNumUninitialized(PackedX * MaxY);
		};
		if (bColorEnabled)
		{
			SetMediaStaging.template operator()<FLidarPixelWithColor>();
		}
		else
		{
			SetMediaStaging.template operator()<FLidarPixel>();
		}
		TSharedRef<FTempoLidarParticipatingMediaViewExtension, ESPMode::ThreadSafe> MediaExtRef = MediaExtension.ToSharedRef();
		ENQUEUE_RENDER_COMMAND(TempoLidarMediaStagingCopy)([MediaExtRef, MediaStaging](FRHICommandListImmediate& RHICmdList)
		{
			MediaExtRef->CopyResultsToStaging_RenderThread(RHICmdList, MediaStaging);
		});
	}

	SequenceId++;

	// Single copy from the packed atlas to staging — the atlas IS the packed output.
	FTextureRead::EnqueueStagingCopy(NewRead, SharedRTResource);

	TextureReadQueue.Enqueue(MoveTemp(NewRead));
}

template <typename PixelType>
FName TLidarSharedTextureRead<PixelType>::GetType() const
{
	if constexpr (std::is_same_v<PixelType, FLidarPixel>)
	{
		return TEXT("LidarShared");
	}
	else if constexpr (std::is_same_v<PixelType, FLidarPixelDepthOnly>)
	{
		return TEXT("LidarDepthOnlyShared");
	}
	else
	{
		return TEXT("LidarColorShared");
	}
}

template <typename PixelType>
void TLidarSharedTextureRead<PixelType>::ReadAdditional_RenderThread(FRHICommandListImmediate& RHICmdList)
{
	if (MediaImage.IsEmpty())
	{
		return;
	}
	// The atlas read has just waited on the fence behind both copies, so no fence is needed here.
	// Without a matching staging texture the media are left unread, so the slices get none and
	// decode every beam as it would be without media; a zeroed image would read as a fully
	// attenuated beam and drop every surface return instead.
	if (!MediaStagingTexture.IsValid() || !FTextureRead::StagingMatches(MediaStagingTexture, this->ImageSize, sizeof(FTempoLidarMediaPixel)))
	{
		UE_LOG(LogTempoSensors, Warning, TEXT("Skipping lidar media read: no matching staging texture. Reporting no media for this scan."));
		return;
	}
	FTextureRead::CopyStagingSurface(RHICmdList, MediaStagingTexture, nullptr, reinterpret_cast<uint8*>(MediaImage.GetData()), this->ImageSize, sizeof(FTempoLidarMediaPixel));
	bMediaRead = true;
}

template <typename PixelType>
TArray<TUniquePtr<FTextureRead>> TLidarSharedTextureRead<PixelType>::SplitIntoSlices()
{
	TRACE_CPUPROFILER_EVENT_SCOPE(TempoLidarSplitIntoSlices);

	TArray<TUniquePtr<FTextureRead>> Result;
	Result.Reserve(Slices.Num());

	// Only media that were actually read are handed to the slices; a skipped read, of the media or
	// of the whole atlas, leaves the preallocated image unset.
	const bool bMedia = bMediaRead && MediaImage.Num() == this->ImageSize.X * this->ImageSize.Y;
	int32 RunningX = 0;
	for (TUniquePtr<TTextureRead<PixelType>>& Slice : Slices)
	{
		const FIntPoint SliceSize = Slice->ImageSize;
		const int32 SrcX = RunningX;
		const int32 PackedWidth = this->ImageSize.X;
		TTextureRead<PixelType>* SlicePtr = Slice.Get();
		TArray<PixelType>& PackedImage = this->Image;
		TArray<FTempoLidarMediaPixel>& PackedMedia = MediaImage;
		// A slice only keeps a media image it can be filled from: none when the atlas has none to
		// give, or when its own was sized for something else.
		const bool bSliceMedia = bMedia && SlicePtr->MediaImage.Num() == SliceSize.X * SliceSize.Y;
		if (!bSliceMedia)
		{
			SlicePtr->MediaImage.Empty();
		}
		ParallelFor(SliceSize.Y, [SlicePtr, &PackedImage, &PackedMedia, bSliceMedia, SrcX, PackedWidth, SliceSize](int32 Row)
		{
			FMemory::Memcpy(
				&SlicePtr->Image[Row * SliceSize.X],
				&PackedImage[Row * PackedWidth + SrcX],
				SliceSize.X * sizeof(PixelType));
			if (bSliceMedia)
			{
				FMemory::Memcpy(
					&SlicePtr->MediaImage[Row * SliceSize.X],
					&PackedMedia[Row * PackedWidth + SrcX],
					SliceSize.X * sizeof(FTempoLidarMediaPixel));
			}
		});
		RunningX += SliceSize.X;
		Result.Emplace(Slice.Release());
	}
	Slices.Empty();
	return Result;
}

template struct TLidarSharedTextureRead<FLidarPixel>;
template struct TLidarSharedTextureRead<FLidarPixelWithColor>;
template struct TLidarSharedTextureRead<FLidarPixelDepthOnly>;
