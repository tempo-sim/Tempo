// Copyright Tempo Simulation, LLC. All Rights Reserved

#pragma once

#include "TempoTiledSceneCaptureComponent.h"
#include "TempoLidarParticipatingMedia.h"

#include "TempoMeasurements.h"
#include "TempoSensors/Lidar.pb.h"

#include "CoreMinimal.h"
#include "Engine/Scene.h"
#include "SceneTypes.h"
#include "TempoServer.h"
#include "TempoLidar.generated.h"

// 8-byte pixel format (PF_A16B16G16R16, four uint16 channels in memory order R, G, B, A):
//   byte 0,1,2  (R.lo, R.hi, G.lo): normal Nx, Ny, Nz
//   byte 3      (G.hi)            : label
//   byte 4,5,6  (B.lo, B.hi, A.lo): discretized inverse depth (24-bit, low->high)
//   byte 7      (A.hi)            : reflectivity (0-255)
// Depth was historically the full 32 bits (bytes 4-7); it is now 24 bits so the top byte can
// carry a reflectivity estimate. This matches the WithColor format's 24-bit depth lane.
struct FLidarPixel
{
	static constexpr bool bSupportsDepth = false;

	FVector Normal() const
	{
		return FVector( 2.0 * U1 / 255.0 - 1.0, 2.0 * U2 / 255.0 - 1.0, 2.0 * U3 / 255.0 - 1.0 );
	}

	uint8 Label() const { return U4; }

	float Depth(float MinDepth, float MaxDepth, float MaxDiscretizedDepth) const
	{
		// We discretize inverse depth to give more consistent precision vs depth.
		// See https://developer.nvidia.com/content/depth-precision-visualized
		const uint32 DiscreteDepth = static_cast<uint32>(U5)
			| (static_cast<uint32>(U6) << 8) | (static_cast<uint32>(U7) << 16);
		const float InverseDepthFraction = static_cast<float>(DiscreteDepth) / MaxDiscretizedDepth;
		const float InverseDepth = InverseDepthFraction * (1.0 / MinDepth - 1.0 / MaxDepth) + 1.0 / MaxDepth;
		return 1.0 / InverseDepth;
	}

	// Raw 0-255 reflectivity estimate packed by the post-process material.
	uint8 ReflectivityByte() const { return U8; }

private:
	uint8 U1 = 0; // normal Nx
	uint8 U2 = 0; // normal Ny
	uint8 U3 = 0; // normal Nz
	uint8 U4 = 0; // label
	uint8 U5 = 0; // depth bits 0-7
	uint8 U6 = 0; // depth bits 8-15
	uint8 U7 = 0; // depth bits 16-23
	uint8 U8 = 0; // reflectivity
};
static_assert(sizeof(FLidarPixel) == 8, "FLidarPixel must match PF_A16B16G16R16 stride");

// 16-byte pixel format used when color rendering is enabled. PF_A32B32G32R32F atlas: 4 float32
// lanes per pixel, each carrying 24 bits of payload in its low bits. The WithColor PPM packs each
// lane as `(payload & 0x00FFFFFF) | 0x3F000000`, which forces the float into [0.5, 2.0) — always a
// normal positive float, so the GPU output stage can't flush it to zero (denormal) or canonicalize
// it to a fixed pattern (NaN). The high 8 bits are a fixed safety prefix and are masked off here.
// (PF_R32G32B32A32_UINT would have skipped this dance but isn't in IsSupportedFormat's whitelist.)
//   Lane 0 (channel R, low 24 bits, low->high bytes): B, G, R          — packed 24-bit BGR color
//   Lane 1 (channel G, low 24 bits, low->high bytes): Nx, Ny, Nz       — packed octet normal
//   Lane 2 (channel B, low 24 bits): discretized inverse depth         — max 2^24 levels
//   Lane 3 (channel A, low 24 bits, low->high bytes): Label, Reflectivity, spare
struct FLidarPixelWithColor
{
	static constexpr bool bSupportsDepth = false;

	uint8 B() const { return static_cast<uint8>(Payload(0) & 0xFFu); }
	uint8 G() const { return static_cast<uint8>((Payload(0) >> 8) & 0xFFu); }
	uint8 R() const { return static_cast<uint8>((Payload(0) >> 16) & 0xFFu); }
	uint8 Label() const { return static_cast<uint8>(Payload(3) & 0xFFu); }
	uint8 ReflectivityByte() const { return static_cast<uint8>((Payload(3) >> 8) & 0xFFu); }

	FVector Normal() const
	{
		const uint8 Nx = static_cast<uint8>(Payload(1) & 0xFFu);
		const uint8 Ny = static_cast<uint8>((Payload(1) >> 8) & 0xFFu);
		const uint8 Nz = static_cast<uint8>((Payload(1) >> 16) & 0xFFu);
		return FVector(2.0 * Nx / 255.0 - 1.0, 2.0 * Ny / 255.0 - 1.0, 2.0 * Nz / 255.0 - 1.0);
	}

	float Depth(float MinDepth, float MaxDepth, float MaxDiscretizedDepth) const
	{
		const float InverseDepthFraction = static_cast<float>(Payload(2)) / MaxDiscretizedDepth;
		const float InverseDepth = InverseDepthFraction * (1.0 / MinDepth - 1.0 / MaxDepth) + 1.0 / MaxDepth;
		return 1.0 / InverseDepth;
	}

private:
	// Strip the 0x3F000000 safety prefix the PPM ORs in. The low 24 bits are the actual payload.
	uint32 Payload(int Index) const { return Lanes[Index] & 0x00FFFFFFu; }

	uint32 Lanes[4] = {0u, 0u, 0u, 0u};
};
static_assert(sizeof(FLidarPixelWithColor) == 16, "FLidarPixelWithColor must match PF_R32G32B32A32_UINT stride");

// 4-byte pixel format (PF_R32_FLOAT) of a capture that stops after the depth pass: scene depth in cm, and
// nothing that comes from a material.
struct FLidarPixelDepthOnly
{
	static constexpr bool bSupportsDepth = false;

	FVector Normal() const { return FVector::ZeroVector; }
	uint8 Label() const { return 0; }
	uint8 ReflectivityByte() const { return 0; }
	float Depth(float MinDepth, float MaxDepth, float MaxDiscretizedDepth) const
	{
		return FMath::Clamp(SceneDepth, MinDepth, MaxDepth);
	}

private:
	float SceneDepth = 0.0f;
};
static_assert(sizeof(FLidarPixelDepthOnly) == 4, "FLidarPixelDepthOnly must match PF_R32_FLOAT stride");

// Intrinsic calibration for a single beam channel, matching vendor calibration file conventions.
USTRUCT(BlueprintType)
struct FLidarBeamCalibration
{
	GENERATED_BODY()

	// Elevation angle for this beam channel in degrees. Positive = up.
	UPROPERTY(EditAnywhere, BlueprintReadWrite, meta=(UIMin=-90.0, UIMax=90.0, ClampMin=-90.0, ClampMax=90.0))
	float ElevationDeg = 0.0f;

	// Fixed azimuth offset from the nominal spin angle for this channel in degrees.
	// Corresponds to "rotCorrection" / "horizOffsetCorrection" in vendor calibration files.
	UPROPERTY(EditAnywhere, BlueprintReadWrite, meta=(UIMin=-5.0, UIMax=5.0))
	float AzimuthOffsetDeg = 0.0f;

	bool operator==(const FLidarBeamCalibration& Other) const
	{
		return ElevationDeg == Other.ElevationDeg && AzimuthOffsetDeg == Other.AzimuthOffsetDeg;
	}
	bool operator!=(const FLidarBeamCalibration& Other) const { return !(*this == Other); }
};

// Controls how the rendered pixel grid is sized from BeamDivergence. Both render square angular
// pixels; they differ only in where the one-beam-width target is met across the spherical-to-
// perspective mapping (which is coarsest at the tile center, finer toward the edges).
UENUM()
enum class ETempoLidarSamplingStrategy : uint8
{
	// Size linearly across the FOV: the average angular pitch is one beam-width, so the tile center
	// renders slightly coarser than a beam-width and the edges finer. Fewer pixels.
	Simple,
	// Size for the tile center, the coarsest point, so no pixel anywhere is coarser than a
	// beam-width. More pixels, but resolution is guaranteed across the whole FOV.
	Conservative,
};

class UTempoLidar;
class FTempoCustomDepthSkipViewExtension;
class FTempoLidarParticipatingMediaViewExtension;

// Which echo a beam reports when it detects more than one, e.g. a dust cloud in front of a wall.
// Mirrors TempoSensors::LidarReturnMode.
UENUM()
enum class ETempoLidarReturnMode : uint8
{
	// One return per beam: the echo with the highest intensity.
	Strongest,
	// One return per beam: the nearest detectable echo.
	First,
	// One return per beam: the farthest detectable echo.
	Last,
	// Two returns per beam: the strongest echo, and the other detectable echo if there is one.
	Dual,
};

// One candidate return of a beam.
struct FTempoLidarEcho
{
	// Along the ray, cm. Meaningless when not valid.
	float Distance = 0.0f;
	float Intensity = 0.0f;
	// The reflectivity estimate this echo reports: a surface's, from its material, or a medium's,
	// its return-weighted albedo.
	uint8 ReflectivityByte = 0;
	// The label this echo reports: a surface's, or the label of what contributed most to the medium
	// where the echo was drawn. 0 for unlabeled.
	uint8 Label = 0;
	// From participating media (dust, smoke, fog) rather than a surface.
	bool bMedium = false;
	bool bValid = false;
};

// Choose which of a beam's echoes it reports. Primary is the return the segment's top-level arrays
// carry; Secondary is only ever valid in Dual mode, and is the other echo. Either may come back
// invalid, meaning no return. Pure, so it can be tested without a lidar.
TEMPOSENSORS_API void SelectLidarReturns(ETempoLidarReturnMode Mode, const FTempoLidarEcho& Surface, const FTempoLidarEcho& Medium,
	FTempoLidarEcho& OutPrimary, FTempoLidarEcho& OutSecondary);

// Range noise is a pure function of where it is drawn, not a stateful generator, so a scan's noise
// is the same however the decode's ParallelFor schedules its beams, and the same on every run.
// The stream identifies one tile of one scan of one sensor configuration; within it, each beam's
// echoes draw independently.
TEMPOSENSORS_API uint32 LidarRangeNoiseStream(int32 Seed, int32 SequenceId, int32 TileIndex);

// A standard normal sample (mean 0, standard deviation 1) for one echo of one beam, from a PCG hash
// of its stream, beam and echo index through Box-Muller. Pure, so it can be tested without a lidar.
TEMPOSENSORS_API float LidarRangeNoiseSample(uint32 Stream, uint32 BeamIndex, uint32 EchoIndex);

// The range an echo at Distance (cm) reports with range noise: Distance plus a normal error whose
// standard deviation is StdDev (cm) + StdDevFraction * Distance, kept within [MinDistance,
// MaxDistance] so it never leaves the range the segment reports.
TEMPOSENSORS_API float ApplyLidarRangeNoise(float Distance, float StdNormalSample, float StdDev, float StdDevFraction,
	float MinDistance, float MaxDistance);

// How much of a pixel's surface normal EstimateLidarSurfaceNormal could take from the geometry.
enum class ETempoLidarSurfaceFit : uint8
{
	// Both image axes had a continuous neighbor: the normal is entirely the geometry's.
	Plane,
	// Only one axis did: the geometry fixes one tangent, and the shading normal supplies the rest.
	Tangent,
	// Neither did: the shading normal, unchanged.
	None,
};

// The normal a beam's range and incidence cutoff should use for the surface a lidar pixel saw. The
// rendered (shading) normal includes the material's normal map, so a plane through the pixel built
// on it is tilted by every bump, and a beam that falls between pixel centers gets a range off by the
// bump's tilt times the beam's offset. The surface's real orientation is in the depths instead: the
// points of the pixel and its neighbors lie on the geometry.
//
// Center is the pixel's point, and Neighbors its four neighbors' points, in the order column - 1,
// column + 1, row - 1, row + 1, with nullptr for a neighbor off the edge of the tile. All are in the
// same frame as the sensor, which sits at the origin. Along each image axis the estimate takes the
// less steep of the two tangents to the neighbors, so that at a silhouette it uses the side on the
// same surface. A tangent steeper than the incidence cutoff (more nearly along the line of sight
// than SinMaxAngleOfIncidence) is taken to be a jump between surfaces, not a surface: from depths
// alone the two cannot be told apart, and either way it must not set the normal. Where that leaves
// an axis without a tangent (a feature a pixel wide, a surface past the cutoff, a pixel among sky)
// the shading normal fills in the direction the geometry left undetermined.
//
// A Plane or Tangent normal faces the sensor. A None normal is ShadingNormal normalized, facing
// whichever way it faced. Pure, so it can be tested without a lidar.
TEMPOSENSORS_API ETempoLidarSurfaceFit EstimateLidarSurfaceNormal(const FVector& Center, const FVector* const Neighbors[4],
	const FVector& ShadingNormal, double SinMaxAngleOfIncidence, FVector& OutNormal);

// Everything about one beam that depends only on the sensor's configuration and not on anything
// rendered: two spherical/perspective conversions, a spherical-to-cartesian for the beam ray and
// another for the sampled pixel, and the depth-to-distance cosines, a dozen or so transcendentals
// per beam. Computed at configuration time rather than per frame because at a few hundred thousand
// beams that is milliseconds a frame, on a path the game thread waits on.
//
// Built by UTempoLidar::BuildBeamSamples when a tile is configured and shared with every read
// captured against that configuration. Ownership is shared rather than borrowed on purpose: a read
// is dequeued before it is decoded, so the queue looks empty and TryApplyPendingReconfigure is free
// to rebuild the tiles while a decode is still running. Holding the table by TSharedPtr means the
// in-flight decode keeps the configuration it was captured under.
//
// Directions are stored single-precision. They are unit vectors and a cosine product, not
// accumulated quantities, so ~1e-7 of relative error is far below the sensor's own discretization,
// and halving the table keeps the streaming read of it well below the cost it removes.
struct FTempoLidarBeamSample
{
	// Index of the pixel this beam samples, into the slice's Image.
	int32 PixelIndex = 0;

	// Unit vector along the beam's calibrated direction, in the sensor's local frame.
	FVector3f RayDirectionUnit = FVector3f::ZeroVector;

	// Unit vector towards the center of the sampled pixel. The beam's own direction and the
	// direction of the pixel it lands on differ by up to half a pixel, and the returned point is
	// placed along the latter.
	FVector3f NearestDirectionUnit = FVector3f::ZeroVector;

	// cos(azimuth) * cos(elevation) of the sampled pixel: distance = depth / this.
	float DepthToDistanceDivisor = 1.0f;

	// The azimuth and elevation this beam reports, in radians, already negated into the client's
	// right-handed frame and (for azimuth) offset by the tile's yaw.
	float AzimuthRad = 0.0f;
	float ElevationRad = 0.0f;
};

// Per-tile state for the multi-view atlas render. A tile is just a view-rect + view state + PPM; no
// USceneCaptureComponent and no child scene component. The atlas render is driven from
// UTempoLidar::RenderCapture via TempoMultiViewCapture::RenderTiles, which writes each view directly
// into its rect inside SharedTextureTarget — no per-tile copy-pack step is needed.
USTRUCT()
struct FTempoLidarTile
{
	GENERATED_BODY()

	// Rotation relative to the parent lidar (yaw only).
	UPROPERTY(VisibleAnywhere)
	float YawOffset = 0.0f;

	// This tile's horizontal FOV in degrees, covering the nominal beam azimuths.
	UPROPERTY(VisibleAnywhere)
	float FOVAngle = 120.0f;

	// Padded horizontal FOV in degrees. Wider than FOVAngle when BeamCalibration has nonzero
	// AzimuthOffsetDeg entries, so calibrated rays still land inside the rendered pixel grid.
	UPROPERTY(VisibleAnywhere)
	float EffectiveFOVAngle = 120.0f;

	// Number of horizontal beams this tile covers.
	UPROPERTY(VisibleAnywhere)
	int32 HorizontalBeams = 0;

	// Render size in pixels (ceil of SizeXYFOV).
	UPROPERTY(VisibleAnywhere)
	FIntPoint SizeXY = FIntPoint::ZeroValue;

	// Image plane size encompassing the lidar FOV in (upsampled) pixels. SizeXY is the ceil of this.
	UPROPERTY(VisibleAnywhere)
	FVector2D SizeXYFOV = FVector2D::ZeroVector;

	// Distortion factor introduced by the spherical-to-perspective mapping.
	UPROPERTY(VisibleAnywhere)
	double DistortionFactor = 1.0;

	// Effective vertical FOV after the distortion factor is applied.
	UPROPERTY(VisibleAnywhere)
	double DistortedVerticalFOV = 30.0;

	// Horizontal offset of this tile inside SharedTextureTarget (tiles pack L→C→R).
	UPROPERTY(VisibleAnywhere)
	int32 SliceDestOffsetX = 0;

	UPROPERTY(VisibleAnywhere)
	float MinDepth = 10.0f;

	UPROPERTY(VisibleAnywhere)
	float MaxDepth = 40000.0f;

	UPROPERTY(VisibleAnywhere)
	bool bActive = false;

	UPROPERTY(VisibleAnywhere)
	UMaterialInstanceDynamic* PostProcessMaterialInstance = nullptr;

	UPROPERTY()
	FPostProcessSettings PostProcessSettings;

	// Not a UPROPERTY — manages its own lifetime.
	FSceneViewStateReference ViewState;

	// Per-beam geometry for this tile, rebuilt whenever the tile is configured. Shared with every
	// read captured against this configuration; see FTempoLidarBeamSample.
	TSharedPtr<const TArray<FTempoLidarBeamSample>> BeamSamples;

	// How far one pixel moves along each axis of the tile's image plane (the plane one unit ahead of
	// the tile). Pixel (column, row)'s point is depth * (1, X, -Y) at image plane location (X, Y), so
	// a neighbor's point is the same expression one step over, which is how the decode rebuilds the
	// geometry around a beam from depths alone. Set with BeamSamples.
	FVector2D ImagePlanePixelStep = FVector2D::ZeroVector;

	// One-shot camera-cut flag consumed by the next multi-view render.
	bool bCameraCut = false;

	// World time of this tile's last render, or negative if it has not rendered since activation.
	// Sets how many scene ticks the next render's temporal histories have to cover.
	double LastCaptureWorldTime = -1.0;
};

UCLASS(ClassGroup=(Custom), meta=(BlueprintSpawnableComponent))
class TEMPOSENSORS_API UTempoLidar : public UTempoTiledSceneCaptureComponent
{
	GENERATED_BODY()

public:
	UTempoLidar();

#if WITH_EDITOR
	virtual void PostEditChangeProperty(FPropertyChangedEvent& PropertyChangedEvent) override;
#endif

	virtual void OnUnregister() override;

	virtual void BeginPlay() override;

	// Stops the readback watcher's launches and waits for the decodes it launched, before the world
	// that owns this lidar is cleaned up.
	virtual void EndPlay(const EEndPlayReason::Type EndPlayReason) override;

	// Begin ITempoSensorInterface
	virtual TOptional<TFuture<void>> SendMeasurements() override;
	virtual void WaitForDecodes() override;
	virtual bool HasPendingMeasurementRequests() const override;
	// Only with color: without it, a sweep is captured with the stripped-down render, unlit.
	virtual bool RendersLighting() const override { return bColorEnabled; }
	// End ITempoSensorInterface

	// The request is answered once for each segment of the next scan (FTempoLidarSegment::ScanCount).
	void RequestMeasurement(FLidarScanRequest Request);

	// The same, answered with gRPC messages.
	void RequestMeasurement(const TempoSensors::LidarScanRequest& Request, const TResponseDelegate<TempoSensors::LidarScanSegment>& ResponseContinuation);

	// USceneCaptureComponent::AddReferencedObjects only walks the inherited ViewStates indirect
	// array; our per-tile FSceneViewStateReference members aren't in that array, so the MIDPool
	// each view state holds (UMaterialInstanceDynamic instances created on demand by
	// UMaterialInterface::OverrideBlendableSettings for any PostProcessVolume material applied to
	// the view) is unreachable from GC. Once those MIDs get collected, queued render commands
	// still hold raw pointers to their FMaterialRenderProxy and fatal in CacheUniformExpressions.
	// Forward each tile's view state to the collector to keep its MIDPool reachable.
	static void AddReferencedObjects(UObject* InThis, FReferenceCollector& Collector);

protected:
	// UTempoSceneCaptureComponent2D hooks: the lidar manages its own single readback from the packed
	// SharedTextureTarget and drives its own timer; it never calls CaptureScene() on itself.
	virtual bool HasPendingRequests() const override;
	virtual int32 GetNumActiveTiles() const override;
	virtual void InitRenderTarget() override;
	virtual void RenderCapture() override;

	// Splits Read into its slices, decodes them and responds to Requests, on a task, and records the
	// streams it answers. Under RequestsMutex.
	TFuture<void> DecodeAndRespond_Locked(TSharedPtr<FTextureRead> Read, TArray<FLidarScanRequest> Requests, double TransmissionTime);

	// Takes the pending requests Read can answer out of PendingRequests: all of them if it was
	// rendered with labels, and otherwise only those that set exclude_labels. Under RequestsMutex.
	TArray<FLidarScanRequest> TakeRequestsAnsweredBy_Locked(const FTextureRead& Read);

	// The readback watcher's thread, through the lidar's launch handle, right after it read Read: launch
	// its decode now, with the requests waiting for it, instead of at the game thread's next poll, which
	// is the end of the step the client is running.
	void LaunchDecodeForRead_AnyThread(const TSharedRef<FTextureRead>& Read);

	// Initialize the shared packed render target and ring of staging textures. Also assigns each
	// active tile its SliceDestOffsetX and the packed dimensions. Format depends on bColorEnabled.
	// Allocates or releases the participating media results' staging ring too.
	void InitSharedRenderTarget();

	// Set this component's family-level ShowFlags and PostProcessSettings for the current render
	// modes: photoreal when color is enabled, the stripped-down aux render otherwise, and with fog
	// rendered whenever participating media are simulated. Tiles copy these when configured.
	void ApplyFamilyRenderSettings();

	// The view extension running the participating media passes on this lidar's tile family,
	// created on first use.
	FTempoLidarParticipatingMediaViewExtension* GetOrCreateMediaExtension();

	// The view extension that skips this lidar's custom depth pass while no client wants labels,
	// created on first use.
	FTempoCustomDepthSkipViewExtension* GetOrCreateCustomDepthSkipExtension();

	// Begin UTempoTiledSceneCaptureComponent tile interface
	virtual void SyncTiles() override;
	virtual bool HasDetectedParameterChange() const override;
	virtual void ReconfigureTilesNow() override;

	// Precompute the per-beam geometry for a tile. Called from ConfigureTile once the tile's pixel
	// grid is final, since the mapping from beam to pixel depends on it.
	void BuildBeamSamples(FTempoLidarTile& Tile) const;

#if WITH_DEV_AUTOMATION_TESTS
	// The beam-sample tests drive BuildBeamSamples directly and set the beam pattern that feeds it,
	// all of which is protected. See Tests/TempoLidarBeamSamplesTest.cpp.
	friend struct FTempoLidarTestAccess;
#endif
	virtual void UpdateInternalMirrors() override;
	virtual void DeactivateAllTiles() override;
	virtual void ApplyLabelOverridesToTiles() override;
	// End UTempoTiledSceneCaptureComponent tile interface

	void ConfigureTile(FTempoLidarTile& Tile, double InYawOffset, double SubHorizontalFOV, int32 SubHorizontalBeams, bool bActivate);
	void ApplyTilePostProcess(FTempoLidarTile& Tile);
	void AllocateTileViewState(FTempoLidarTile& Tile);
	void DeactivateTile(FTempoLidarTile& Tile);

	// Mirrors TempoCamera's SetDepthEnabled/ApplyDepthEnabled: SetColorEnabled is a no-op if the
	// flag is unchanged, otherwise calls ApplyColorEnabled. ApplyColorEnabled drains in-flight
	// reads, swaps each active tile's PPM to the matching variant, applies the photoreal vs
	// no-color render settings + ray-tracing toggle on the family-level container (this component),
	// and reinits the shared atlas + staging ring at the new format.
	void SetColorEnabled(bool bColorEnabledIn);
	void ApplyColorEnabled();

	// Returns the vertical FOV to use for tile sizing: derived from BeamCalibration when set,
	// otherwise falls back to the VerticalFOV property.
	double GetEffectiveVerticalFOV() const;

	// Returns the vertical beam count: BeamCalibration.Num() when set, else VerticalBeams.
	int32 GetEffectiveVerticalBeams() const;

	// Returns max |AzimuthOffsetDeg| over BeamCalibration, or 0 if no calibration.
	// Used to widen each tile's rendered FOV so calibrated rays don't leave the pixel grid.
	double GetMaxAbsAzimuthOffsetDeg() const;

	// The elevation range a scan segment reports, in degrees, in the client's negated convention:
	// from BeamCalibration when set, otherwise +/- VerticalFOV / 2.
	void GetOutputElevationRangeDeg(double& MinOut, double& MaxOut) const;

	// The measurement types supported. Should be set in constructor of derived classes.
	// (MeasurementTypes is inherited from UTempoTiledSceneCaptureComponent.)

	// The minimum distance this Lidar can measure. Note that GEngine->NearClipPlane must be less than this value.
	UPROPERTY(EditAnywhere, BlueprintReadWrite, meta=(UIMin=0.0, ClampMin=0.0))
	double MinDistance = 10.0; // 10cm

	// The maximum distance this Lidar can measure. Note that UTempoSensorsSettings::MaxLidarDepth must be greater than this value.
	UPROPERTY(EditAnywhere, BlueprintReadWrite, meta=(UIMin=0.0, ClampMin=0.0))
	double MaxDistance = 10000.0; // 100m

	// The distance closer than which perpendicular surfaces will have saturated (1.0) intensity.
	UPROPERTY(EditAnywhere, BlueprintReadWrite, meta=(UIMin=0.0, ClampMin=0.0))
	double IntensitySaturationDistance = 1000.0; // 10m

	// The vertical field of view in degrees.
	UPROPERTY(EditAnywhere, BlueprintReadWrite, meta=(UIMin=0.0001, UIMax=180.0, ClampMin=0.0001, ClampMax=180.0))
	double VerticalFOV = 30.0;

	// The horizontal field of view in degrees.
	UPROPERTY(EditAnywhere, BlueprintReadWrite, meta=(UIMin=0.0001, UIMax=360.0, ClampMin=0.0001, ClampMax=360.0))
	double HorizontalFOV = 120.0;

	// The number of vertical beams.
	UPROPERTY(EditAnywhere, BlueprintReadWrite, meta=(UIMin=1, ClampMin=1))
	int32 VerticalBeams = 64;

	// The number of horizontal beams.
	UPROPERTY(EditAnywhere, BlueprintReadWrite, meta=(UIMin=2, ClampMin=2))
	int32 HorizontalBeams = 200;

	// Full-angle beam divergence in degrees. The rendered image is sized so each pixel subtends one
	// beam-width — the smallest feature the sensor can physically resolve — so render resolution
	// tracks the beam footprint rather than the beam count. A single value covers both axes for now
	// (the pipeline renders square angular pixels); per-axis divergence would need the projection/
	// decode rework noted in ConfigureTile.
	UPROPERTY(EditAnywhere, BlueprintReadWrite, meta=(UIMin=0.0001, ClampMin=0.0001))
	double BeamDivergence = 0.35;

	// How the rendered pixel grid is sized from BeamDivergence. See ETempoLidarSamplingStrategy.
	UPROPERTY(EditAnywhere, BlueprintReadWrite)
	ETempoLidarSamplingStrategy SamplingStrategy = ETempoLidarSamplingStrategy::Simple;

	// The max angle of incidence in degrees from which this Lidar will get a return.
	UPROPERTY(EditAnywhere, BlueprintReadWrite, meta=(UIMin=0.0, UIMax=90.0, ClampMin=0.0, ClampMax=90.0))
	float MaxAngleOfIncidence = 87.5;

	// Standard deviation, in cm, of the Gaussian error added to every reported range (surface and
	// participating-media echoes alike), modeling the sensor's timing jitter. The error is along the
	// beam: azimuth and elevation are unchanged. 0 disables range noise. A sensor's datasheet range
	// accuracy is often quoted as +/- one standard deviation.
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category="TempoLidar", meta=(UIMin=0.0, UIMax=20.0, ClampMin=0.0))
	float RangeNoiseStdDev = 0.0f;

	// Range noise that grows with distance: this fraction of the range is added to RangeNoiseStdDev
	// for each echo's standard deviation. 0.001 adds 1 cm at 10 m.
	UPROPERTY(EditAnywhere, BlueprintReadWrite, AdvancedDisplay, Category="TempoLidar", meta=(UIMin=0.0, UIMax=0.01, ClampMin=0.0))
	float RangeNoiseStdDevFraction = 0.0f;

	// Seeds the range noise. The noise is reproducible for a given seed and sequence_id; two lidars
	// with the same configuration need different seeds to draw different noise.
	UPROPERTY(EditAnywhere, BlueprintReadWrite, AdvancedDisplay, Category="TempoLidar")
	int32 RangeNoiseSeed = 0;

	// Per-beam intrinsic calibration. When non-empty, replaces the uniform VerticalBeams /
	// VerticalFOV grid. Array length determines the beam count; VerticalFOV is derived
	// automatically as a symmetric FOV that encloses all configured elevation angles.
	// Entries are in channel index order (need not be sorted by elevation).
	UPROPERTY(EditAnywhere, BlueprintReadWrite)
	TArray<FLidarBeamCalibration> BeamCalibration;

	// Simulate participating media, meaning fog, dust and smoke, along each beam. Whatever the
	// camera renders as fog attenuates and scatters the beam: the exponential height fog, the
	// volumetric fog grid (so Volume-domain material primitives too), and local fog volumes; see
	// bMediaIncludesTranslucency for dust and smoke built from translucent sprites. Surface returns
	// are attenuated by the two-way transmittance to the surface and dropped when they fall below
	// MinDetectableIntensity; the medium itself produces an echo of its own. Off, none of the extra
	// passes run and the output is unchanged.
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category="TempoLidar")
	bool bSimulateParticipatingMedia = true;

	// Participating media (fog, dust, smoke): also rasterize translucent primitives (Niagara sprites
	// and ribbons, mesh particles, translucent meshes) into each beam's profile with their own
	// materials, so a dust or smoke effect built from translucent sprites attenuates and scatters the
	// beam like fog does. Costs one extra rasterization of those primitives per tile, evaluating
	// opacity only. Additive materials block nothing and are skipped.
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category="TempoLidar", meta=(EditCondition="bSimulateParticipatingMedia"))
	bool bMediaIncludesTranslucency = true;

	// Participating media (fog, dust, smoke): converts the camera's visual opacity into the lidar's
	// optical depth. 1 = what the camera sees is what the beam sees, which holds for fog and dust,
	// whose particles are large compared to the wavelength. Fine smoke scatters less in the near
	// infrared than in visible light: below 1.
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category="TempoLidar", meta=(EditCondition="bSimulateParticipatingMedia", UIMin=0.0, UIMax=4.0, ClampMin=0.0))
	float MediaExtinctionScale = 1.0f;

	// Participating media: an extra factor on the lidar optical depth of translucent primitives
	// (Niagara sprites, particles, translucent meshes) only, on top of MediaExtinctionScale. Lets a
	// sprite effect, whose look is tuned for the camera, carry the optical depth a real dust cloud
	// has for the lidar without changing what fog does. 1 = what the camera sees.
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category="TempoLidar", meta=(EditCondition="bSimulateParticipatingMedia", UIMin=0.0, UIMax=20.0, ClampMin=0.0))
	float MediaTranslucencyExtinctionScale = 1.0f;

	// Participating media: a factor on the albedo estimate of translucent primitives only (their
	// color luminance, saturated at 1). A medium returns at most MediaBackscatter * albedo / 2 of a
	// white wall's echo, so a sprite colored for the camera (dust ~0.2 luminance) stays below
	// MinDetectableIntensity however thick it is; mineral dust is far brighter in the near infrared.
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category="TempoLidar", meta=(EditCondition="bSimulateParticipatingMedia", UIMin=0.0, UIMax=10.0, ClampMin=0.0))
	float MediaTranslucencyAlbedoScale = 1.0f;

	// Participating media (fog, dust, smoke): how much of what a white medium takes out of the beam
	// comes back to the sensor, as a fraction of a perpendicular surface's return. Each medium's
	// return is this times its albedo estimate: a sprite's base color luminance (its emissive for
	// unlit materials), the fog component's albedo for fog. So dark smoke returns less than white
	// fog. See bMediaReflectivityFromReturn for the reflectivity a medium echo reports.
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category="TempoLidar", meta=(EditCondition="bSimulateParticipatingMedia", UIMin=0.0, UIMax=1.0, ClampMin=0.0))
	float MediaBackscatter = 0.1f;

	// Participating media (fog, dust, smoke): report a medium echo's reflectivity as the reflectivity
	// of the perpendicular diffuse surface that would return the same intensity at its range, as a
	// real lidar's calibrated reflectivity is derived from its return. A medium returns only a small
	// fraction of what it takes out of the beam (MediaBackscatter), so dust reads ~1 % like a real
	// sensor's dust echoes. Off, it reports the medium's albedo estimate, which reads as a bright
	// surface.
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category="TempoLidar", meta=(EditCondition="bSimulateParticipatingMedia"))
	bool bMediaReflectivityFromReturn = true;

	// Participating media (fog, dust, smoke): the label every medium echo reports, so a client can
	// tell medium echoes from surface echoes. 0 keeps the label of whatever contributed most to the
	// echo (the fog's or the sprite's own, often unlabeled).
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category="TempoLidar", meta=(EditCondition="bSimulateParticipatingMedia", ClampMin=0, ClampMax=255))
	int32 MediumEchoLabel = 0;

	// Echoes weaker than this are not reported, whether from a surface seen through participating
	// media (fog, dust, smoke) or from the medium itself. Only applied when media are simulated.
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category="TempoLidar", meta=(EditCondition="bSimulateParticipatingMedia", UIMin=0.0, UIMax=1.0, ClampMin=0.0, ClampMax=1.0))
	float MinDetectableIntensity = 0.01f;

	// Participating media (fog, dust, smoke): draw each beam's medium echo range at random from the
	// medium's return distribution, so returns spread through the medium as a real sensor's do. Off,
	// every beam reports the median range of its distribution, which forms a clean shell.
	UPROPERTY(EditAnywhere, BlueprintReadWrite, AdvancedDisplay, Category="TempoLidar", meta=(EditCondition="bSimulateParticipatingMedia"))
	bool bStochasticMediaReturns = true;

	// Participating media (fog, dust, smoke): number of range bins the transmittance profile of each
	// beam is resolved into, log-spaced out to MaxDistance. More bins place medium echoes more
	// precisely at a cost in memory (12 bytes per bin per rendered pixel) and time.
	UPROPERTY(EditAnywhere, BlueprintReadWrite, AdvancedDisplay, Category="TempoLidar", meta=(EditCondition="bSimulateParticipatingMedia", UIMin=8, UIMax=256, ClampMin=2, ClampMax=1024))
	int32 MediaRangeBins = 64;

	// Which echo a beam reports when it detects more than one. Only participating media (fog, dust,
	// smoke) produce a second echo, so without them every mode reports the same returns.
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category="TempoLidar")
	ETempoLidarReturnMode ReturnMode = ETempoLidarReturnMode::Strongest;

	// RateHz and SequenceId are inherited from UTempoSceneCaptureComponent2D.

	// Whether this lidar is currently rendering color. Driven automatically: flips on the first
	// frame any pending request sets include_color, flips off only after several consecutive
	// frames with no color requests. The toggle has a real GPU cost (color mode enables Lumen +
	// ray tracing) and each flip rebuilds the shared RT, so we debounce the OFF transition to
	// survive the brief sub-frame gaps in a streaming gRPC client (response sent → client
	// re-issues next request) — without it, the toggle oscillates and the back-to-back RT swaps
	// race the async UpdateResource on the render thread.
	UPROPERTY(VisibleAnywhere, BlueprintReadOnly, Category="Tempo")
	bool bColorEnabled = false;

	// Frames seen without any color request. Resets to 0 whenever a request with include_color
	// is observed; bColorEnabled flips off only when this exceeds ColorOffDebounceFrames.
	int32 FramesWithoutColor = 0;
	uint64 LastFrameWithoutColor = MAX_uint64;
	static constexpr int32 ColorOffDebounceFrames = 30;

	// Whether this lidar's captures stop after the depth pass, for clients that read neither labels nor
	// reflectivities. Switched as bColorEnabled is: off at once, on after MaterialsOffDebounceFrames.
	UPROPERTY(VisibleAnywhere, BlueprintReadOnly, Category="Tempo")
	bool bDepthOnly = false;
	void SetDepthOnly(bool bDepthOnlyIn);
	bool CanRenderDepthOnly() const;
	int32 FramesWithoutMaterials = 0;
	uint64 LastFrameWithoutMaterials = MAX_uint64;
	static constexpr int32 MaterialsOffDebounceFrames = 30;

	// Guards PendingRequests and the state the readback watcher's launch shares with the game thread.
	mutable FCriticalSection RequestsMutex;
	TArray<FLidarScanRequest> PendingRequests;
	// Whether a request has been waiting at some point since the last capture: set as one arrives, and
	// by a capture that leaves one waiting. The capture timer captures on it, not on PendingRequests
	// alone. The readback watcher launches an earlier capture's decode as soon as its read completes,
	// and that can be during the game frame, after the server took the stream's request and before
	// the capture timer. The decode takes the request, and the stream asks again only once the sweep
	// is written, so with nothing waiting the capture would be skipped: the stream would get no sweep
	// for that frame, and a client waiting for it before it steps on would wait forever. The read
	// captured for it instead waits for the stream's next request.
	bool bRequestedSinceCapture = false;
	// The streams the last decode launched answered, by their request's Stream. One read
	// answers every stream of this lidar, and each asks for its next sweep only once its last response
	// is written, so a read can complete with one stream back and another still being written to.
	// Decoded then, it would answer the first alone and be lost to the second. See
	// HasPendingMeasurementRequests.
	TArray<FDelegateHandle> LastAnsweredStreams;
	// Whether each stream the last decode answered has a request waiting.
	bool HaveLastAnsweredStreamsAsked_Locked() const;
	// Decodes of this lidar in flight, from either thread: a stream's segments stay in sweep order
	// because a decode is launched only when this is zero.
	TSharedRef<std::atomic<int32>> DecodesInFlight = MakeShared<std::atomic<int32>>(0);
	// The decodes the readback watcher launched, waited for by WaitForDecodes.
	TArray<TFuture<void>> WatcherDecodes;
	// World time at the game thread's last send. A decode the watcher launches is stamped with it, or
	// with its read's capture time if that is later.
	double LastSendTimeSeconds = 0.0;
	// Whether a decode the watcher launched answered a color request since the game thread's last send.
	bool bColorRequestedSinceSend = false;
	// The same for any request, and for one that needs materials rendered.
	bool bAnsweredSinceSend = false;
	bool bMaterialsRequestedSinceSend = false;
	// The lidar's liveness for the readback watcher: each read holds it weakly and the watcher launches
	// the decode through it. BeginPlay sets Lidar and EndPlay clears it under the lock, so a launch in
	// progress finishes before EndPlay waits for the decodes, and none starts after it.
	struct FLaunchHandle
	{
		FCriticalSection Lock;
		UTempoLidar* Lidar = nullptr;
	};
	TSharedRef<FLaunchHandle> LaunchHandle = MakeShared<FLaunchHandle>();

	// Tile slots (fixed size: L=0, C=1, R=2). Stable storage — indices are never invalidated
	// and held addresses remain valid across reconfigures. Transient: runtime-only state.
	UPROPERTY(Transient)
	FTempoLidarTile Tiles[3];

	// Mirrors of the watched properties. Updated in ReconfigureTilesNow.
	double HorizontalFOV_Internal = -1.0;
	double VerticalFOV_Internal = -1.0;
	int32 HorizontalBeams_Internal = -1;
	int32 VerticalBeams_Internal = -1;
	double BeamDivergence_Internal = -1.0;
	ETempoLidarSamplingStrategy SamplingStrategy_Internal = ETempoLidarSamplingStrategy::Conservative;
	TArray<FLidarBeamCalibration> BeamCalibration_Internal;
	bool bSimulateParticipatingMedia_Internal = false;
	int32 MediaRangeBins_Internal = -1;

	// The participating media passes' view extension, created on first use; see
	// GetOrCreateMediaExtension. Released on unregister.
	TSharedPtr<FTempoLidarParticipatingMediaViewExtension, ESPMode::ThreadSafe> MediaExtension;

	// See GetOrCreateCustomDepthSkipExtension. Released on unregister.
	TSharedPtr<FTempoCustomDepthSkipViewExtension, ESPMode::ThreadSafe> CustomDepthSkipExtension;

	// The last frame a request without exclude_labels arrived or was answered. Labels stay on while
	// such a request is pending and for LabelOffDebounceFrames after, the same allowance as color for
	// a streaming client's gap between a response and its next request. Game thread only.
	uint64 LastLabelRequestFrame = 0;
	// Whether a request without exclude_labels was answered since the last capture. Set wherever a
	// read is handed its requests (possibly off the game thread), under RequestsMutex; the next
	// capture moves it into LastLabelRequestFrame.
	bool bLabelRequestAnsweredSinceCapture = false;
	static constexpr int32 LabelOffDebounceFrames = 30;

	// Staging ring for the participating media results, sized like the atlas. Allocated only while
	// participating media are simulated.
	FTempoStagingTextureRing MediaStagingRing;

	friend struct TTextureRead<FLidarPixel>;
};

// Shared metadata + ctor for both the no-color and with-color per-slice reads. The pixel type
// is the only difference between the two specializations.
template <typename PixelType>
struct TLidarTextureReadBase : TTextureReadBase<PixelType>
{
	TLidarTextureReadBase(const FIntPoint& ImageSizeIn, int32 SequenceIdIn, double CaptureTimeIn, const FString& OwnerNameIn,
		const FString& SensorNameIn, const FTransform& SensorTransformIn, const FTransform& CaptureTransformIn,
		double HorizontalFOVIn, int32 HorizontalBeamsIn, int32 VerticalBeamsIn,
		double MinOutputElevationDegIn, double MaxOutputElevationDegIn,
		double IntensitySaturationDistanceIn, double MaxAngleOfIncidenceIn,
		int32 NumCaptureComponentsIn, double RelativeYawIn, float MinDepthIn, float MaxDepthIn, double MinDistanceIn, double MaxDistanceIn,
		TSharedPtr<const TArray<FTempoLidarBeamSample>> BeamSamplesIn, const FVector2D& ImagePlanePixelStepIn)
		: TTextureReadBase<PixelType>(ImageSizeIn, SequenceIdIn, CaptureTimeIn, OwnerNameIn, SensorNameIn, SensorTransformIn),
			CaptureTransform(CaptureTransformIn), HorizontalFOV(HorizontalFOVIn), HorizontalBeams(HorizontalBeamsIn),
			VerticalBeams(VerticalBeamsIn), MinOutputElevationDeg(MinOutputElevationDegIn), MaxOutputElevationDeg(MaxOutputElevationDegIn),
			IntensitySaturationDistance(IntensitySaturationDistanceIn),
			MaxAngleOfIncidence(MaxAngleOfIncidenceIn), NumCaptureComponents(NumCaptureComponentsIn), RelativeYaw(RelativeYawIn),
			MinDepth(MinDepthIn), MaxDepth(MaxDepthIn), MinDistance(MinDistanceIn), MaxDistance(MaxDistanceIn),
			BeamSamples(MoveTemp(BeamSamplesIn)), ImagePlanePixelStep(ImagePlanePixelStepIn)
	{
	}

	const FTransform CaptureTransform;
	// Horizontal FOV in degrees, covering the nominal beam azimuths. Reported as the azimuth range.
	double HorizontalFOV;
	int32 HorizontalBeams;
	int32 VerticalBeams;
	// Elevation range the segment reports, in degrees, in the client's (negated) convention.
	double MinOutputElevationDeg;
	double MaxOutputElevationDeg;
	double IntensitySaturationDistance;
	double MaxAngleOfIncidence;
	int32 NumCaptureComponents;
	double RelativeYaw;
	float MinDepth;
	float MaxDepth;
	double MinDistance;
	double MaxDistance;
	// Per-beam geometry for the configuration this read was captured under. Held by shared pointer
	// so a reconfigure mid-decode cannot invalidate it.
	TSharedPtr<const TArray<FTempoLidarBeamSample>> BeamSamples;
	// The tile's FTempoLidarTile::ImagePlanePixelStep, captured with BeamSamples.
	FVector2D ImagePlanePixelStep;

	// The participating media results for this slice, one per pixel of Image, or empty when
	// participating media were not simulated for this capture.
	TArray<FTempoLidarMediaPixel> MediaImage;

	// The sensor model the decode applies to the media results and the mode it reports in.
	ETempoLidarReturnMode ReturnMode = ETempoLidarReturnMode::Strongest;
	float MinDetectableIntensity = 0.0f;
	bool bMediaReflectivityFromReturn = false;
	uint8 MediumEchoLabel = 0;

	// Range noise; see UTempoLidar::RangeNoiseStdDev. RangeNoiseStream is LidarRangeNoiseStream for
	// this read's scan and tile.
	float RangeNoiseStdDev = 0.0f;
	float RangeNoiseStdDevFraction = 0.0f;
	uint32 RangeNoiseStream = 0;
};

template <>
struct TTextureRead<FLidarPixel> : TLidarTextureReadBase<FLidarPixel>
{
	using TLidarTextureReadBase::TLidarTextureReadBase;

	virtual FName GetType() const override { return TEXT("Lidar"); }

	// Returns false, leaving SegmentOut untouched, if the read cannot be decoded.
	bool Decode(float TransmissionTime, FTempoLidarSegment& SegmentOut) const;
};

template <>
struct TTextureRead<FLidarPixelWithColor> : TLidarTextureReadBase<FLidarPixelWithColor>
{
	using TLidarTextureReadBase::TLidarTextureReadBase;

	virtual FName GetType() const override { return TEXT("LidarColor"); }

	// Returns false, leaving SegmentOut untouched, if the read cannot be decoded.
	bool Decode(float TransmissionTime, FTempoLidarSegment& SegmentOut) const;
};

template <>
struct TTextureRead<FLidarPixelDepthOnly> : TLidarTextureReadBase<FLidarPixelDepthOnly>
{
	using TLidarTextureReadBase::TLidarTextureReadBase;

	virtual FName GetType() const override { return TEXT("LidarDepthOnly"); }

	// Returns false, leaving SegmentOut untouched, if the read cannot be decoded.
	bool Decode(float TransmissionTime, FTempoLidarSegment& SegmentOut) const;
};

// A texture read that holds the horizontally-packed pixels of all active lidar slices.
// After readback, SplitIntoSlices() produces one TTextureRead<PixelType> per slice so that
// the existing parallel Decode path (which expects per-slice reads) can proceed unchanged.
template <typename PixelType>
struct TLidarSharedTextureRead : TTextureReadBase<PixelType>
{
	TLidarSharedTextureRead(const FIntPoint& PackedSizeIn, int32 SequenceIdIn, double CaptureTimeIn,
		const FString& OwnerNameIn, const FString& SensorNameIn, const FTransform& SensorTransformIn,
		TArray<TUniquePtr<TTextureRead<PixelType>>> SlicesIn, bool bLabelsRenderedIn = true)
		: TTextureReadBase<PixelType>(PackedSizeIn, SequenceIdIn, CaptureTimeIn, OwnerNameIn, SensorNameIn, SensorTransformIn),
		  Slices(MoveTemp(SlicesIn)), bLabelsRendered(bLabelsRenderedIn)
	{
	}

	virtual FName GetType() const override;

	// Copies the participating media results out of MediaStagingTexture into MediaImage, when this
	// capture has them.
	virtual void ReadAdditional_RenderThread(FRHICommandListImmediate& RHICmdList) override;

	// Move per-slice pixels out of the packed Image (and MediaImage) into each slice's own, returning
	// ownership of the per-slice reads to the caller. This instance should not be used afterward.
	TArray<TUniquePtr<FTextureRead>> SplitIntoSlices();

	// Per-slice reads preallocated at capture time with the correct metadata and sized buffers.
	TArray<TUniquePtr<TTextureRead<PixelType>>> Slices;

	// Whether this capture rendered the custom depth pass its labels come from. Without it every
	// surface return's label is 0, and a request that wants labels waits for a later read.
	bool bLabelsRendered;

	// The participating media results of the whole atlas, and the staging texture they are read
	// through. Empty and null when participating media were not simulated for this capture. The
	// same fence as the atlas covers the staging copy: it is written behind both copies.
	FTextureRHIRef MediaStagingTexture;
	TArray<FTempoLidarMediaPixel> MediaImage;
	// Set once MediaImage has been copied out of the staging texture. Until then it is preallocated
	// but unset, and SplitIntoSlices gives the slices no media.
	bool bMediaRead = false;
};
