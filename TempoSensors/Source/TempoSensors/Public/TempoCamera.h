// Copyright Tempo Simulation, LLC. All Rights Reserved

#pragma once

#include <atomic>

#include "TempoSensors/Camera.pb.h"
#include "TempoMeasurements.h"
#include "TempoMultiViewCapture.h"
#include "TempoTiledSceneCaptureComponent.h"
#include "TempoServer.h"
#include "TempoSensorsConstants.h"

#include "CoreMinimal.h"
#include "HAL/CriticalSection.h"
#include "Templates/PimplPtr.h"
#include "Engine/Scene.h"
#include "SceneTypes.h"
#include "ShowFlags.h"

class FTextureRenderTargetResource;

#include "TempoCamera.generated.h"

class FTempoMotionVectorRewarpViewExtension;
class FTempoCustomDepthSkipViewExtension;
class FTempoCameraEncodedImages;
class FTempoCameraSplitBuffers;
struct FTempoCameraSplitRead;
class FTempoCameraExposureMeter;
struct FLensModel;
struct FDistortionRenderConfig;
enum class ETempoTileFrustumFit : uint8;

// Texture filter applied by the distortion post-process material when sampling the perspective
// render target. Maps directly to the "FilterType" scalar parameter (Nearest=0, Bilinear=1,
// Bicubic=2, Lanczos3=3) — the order matches the material switch.
UENUM(BlueprintType)
enum class ETempoTextureFilterType : uint8
{
	Nearest  UMETA(DisplayName="Nearest", ToolTip="Point sampling. Cheapest; ideal when output and render rasterization are pixel-aligned (no distortion)."),
	Bilinear UMETA(DisplayName="Bilinear", ToolTip="2x2 linear filtering. Cheapest option for a distorted lens, but noticeably blurrier than Bicubic."),
	Bicubic  UMETA(DisplayName="Bicubic", ToolTip="4x4 cubic (Catmull-Rom) filtering. Default for any distorted lens: keeps nearly all detail at fractional sample positions."),
	Lanczos3 UMETA(DisplayName="Lanczos-3", ToolTip="6x6 Lanczos filtering, clamped to the nearest 2x2 texels to suppress ringing. Slightly sharper than Bicubic when UpsamplingFactor is near 1; little visible difference above that. 36 texel reads instead of Bicubic's 9 bilinear taps."),
};

// 4-byte pixel format where first 3 bytes are color, 4th byte is label.
struct FCameraPixelNoDepth
{
	static constexpr bool bSupportsDepth = false;
	// The color bytes are B, G, R in memory order.
	static constexpr bool bColorIsBGR = true;

	uint8 B() const { return U1; }
	uint8 G() const { return U2; }
	uint8 R() const { return U3; }

	uint8 Label() const { return U4; }

private:
	uint8 U1 = 0;
	uint8 U2 = 0;
	uint8 U3 = 0;
	uint8 U4 = 0;
};

// Turns the camera's depth code back into a depth in cm. The code is logarithmic: 0 at MaxDepth,
// GTempoCamera_Max_Depth_Code at MinDepth (see TempoSensorsConstants.h), and arrives in the top 22
// bits of the 24-bit depth lane, so the depth is MaxDepth * 2^(Code * K). An exp2 per pixel made
// the decode ten times slower than the inverse-depth one it replaced, so the code is split into
// 11-bit halves, 2^(Hi + Lo) = 2^Hi * 2^Lo, and each half is a table lookup: two loads and a
// multiply per pixel. The float tables are built in double and are within 1.5e-7 of the exact
// depth for every code, a fifteenth of a code step. Build one per decode, not per row or pixel:
// that is 4096 exp2s and 16 KB.
struct FCameraDepthDecoder
{
	FCameraDepthDecoder(float MinDepth, float MaxDepth)
	{
		const double Log2RatioPerCode = FMath::Log2(static_cast<double>(MinDepth) / MaxDepth) / GTempoCamera_Max_Depth_Code;
		for (uint32 Index = 0; Index < TableSize; ++Index)
		{
			High[Index] = static_cast<float>(MaxDepth * FMath::Exp2(static_cast<double>(Index << LowBits) * Log2RatioPerCode));
			Low[Index] = static_cast<float>(FMath::Exp2(static_cast<double>(Index) * Log2RatioPerCode));
		}
	}

	float operator()(uint32 DepthLane) const
	{
		const uint32 Code = (DepthLane >> 2) & GTempoCamera_Max_Depth_Code;
		return High[Code >> LowBits] * Low[Code & (TableSize - 1)];
	}

private:
	static constexpr uint32 LowBits = 11;
	static constexpr uint32 TableSize = 1u << LowBits;
	static_assert(GTempoCamera_Max_Depth_Code == (1u << (2 * LowBits)) - 1u, "The two tables must cover the depth code exactly");

	float High[TableSize];
	float Low[TableSize];
};

// 8-byte pixel format where first 3 bytes are color, 4th byte is label.
// 5th-8th bytes are a uint32 representing discrete depth.
struct FCameraPixelWithDepth
{
	static constexpr bool bSupportsDepth = true;
	// The color bytes are R, G, B in memory order.
	static constexpr bool bColorIsBGR = false;

	uint8 B() const { return U3; }
	uint8 G() const { return U2; }
	uint8 R() const { return U1; }

	uint8 Label() const { return U4; }

	// The 24-bit depth lane, whose top 22 bits are the camera's depth code (see FCameraDepthDecoder).
	uint32 DepthLane() const { return U5; }

private:
	uint8 U1 = 0;
	uint8 U2 = 0;
	uint8 U3 = 0;
	uint8 U4 = 0;
	uint32 U5 = 0;
};

template <>
struct TTextureRead<FCameraPixelWithDepth> : TTextureReadBase<FCameraPixelWithDepth>
{
	TTextureRead(const FIntPoint& ImageSizeIn, int32 SequenceIdIn, double CaptureTimeIn, const FString& OwnerNameIn,
	   const FString& SensorNameIn, const FTransform& SensorTransformIn, float MinDepthIn, float MaxDepthIn,
	   TMap<uint8, uint8>&& InstanceToSemanticMapIn, TSet<uint8>&& ClassInstanceIdsIn = TSet<uint8>(),
	   bool bLabelsRenderedIn = true)
	   : TTextureReadBase(ImageSizeIn, SequenceIdIn, CaptureTimeIn, OwnerNameIn, SensorNameIn, SensorTransformIn),
	   MinDepth(MinDepthIn), MaxDepth(MaxDepthIn), InstanceToSemanticMap(MoveTemp(InstanceToSemanticMapIn)),
	   ClassInstanceIds(MoveTemp(ClassInstanceIdsIn)), bLabelsRendered(bLabelsRenderedIn)
	{
	}

	virtual FName GetType() const override { return TEXT("WithDepth"); }

	// Decodes every requested measurement type in one pass over the image, then responds.
	void RespondToRequests(const TArray<FColorImageRequest>& ColorRequests,
		const TArray<FLabelImageRequest>& LabelRequests,
		const TArray<FDepthImageRequest>& DepthRequests,
		const TArray<FBoundingBoxesRequest>& BoundingBoxRequests,
		float TransmissionTime) const;

	float MinDepth;
	float MaxDepth;
	TMap<uint8, uint8> InstanceToSemanticMap;
	// Instance IDs that stand for a whole class (UTempoActorLabeler::GetClassInstanceIds), which get no bounding boxes.
	TSet<uint8> ClassInstanceIds;
	// Whether the capture rendered its custom depth pass. Without it the label channel is zero,
	// so label and bounding box requests stay pending for the next read that has it.
	bool bLabelsRendered;
};

template <>
struct TTextureRead<FCameraPixelNoDepth> : TTextureReadBase<FCameraPixelNoDepth>
{
	TTextureRead(const FIntPoint& ImageSizeIn, int32 SequenceIdIn, double CaptureTimeIn, const FString& OwnerNameIn,
	   const FString& SensorNameIn, const FTransform& SensorTransformIn, TMap<uint8, uint8>&& InstanceToSemanticMapIn,
	   TSet<uint8>&& ClassInstanceIdsIn = TSet<uint8>(), bool bLabelsRenderedIn = true)
	   : TTextureReadBase(ImageSizeIn, SequenceIdIn, CaptureTimeIn, OwnerNameIn, SensorNameIn, SensorTransformIn),
	   InstanceToSemanticMap(MoveTemp(InstanceToSemanticMapIn)), ClassInstanceIds(MoveTemp(ClassInstanceIdsIn)),
	   bLabelsRendered(bLabelsRenderedIn)
	{
	}

	virtual FName GetType() const override { return TEXT("NoDepth"); }

	// Decodes every requested measurement type in one pass over the image, then responds. Takes no
	// depth requests: this read has no depth channel, so those stay pending for the first WithDepth
	// read after the camera finishes reconfiguring.
	void RespondToRequests(const TArray<FColorImageRequest>& ColorRequests,
		const TArray<FLabelImageRequest>& LabelRequests,
		const TArray<FBoundingBoxesRequest>& BoundingBoxRequests,
		float TransmissionTime) const;

	TMap<uint8, uint8> InstanceToSemanticMap;
	// Instance IDs that stand for a whole class (UTempoActorLabeler::GetClassInstanceIds), which get no bounding boxes.
	TSet<uint8> ClassInstanceIds;
	bool bLabelsRendered;
};

struct TEMPOSENSORS_API FTempoCameraIntrinsics
{
	// FocalLength is in pixels; a non-positive one (a lens the camera can't render at its FOV) is
	// reported as 0, ROS's "uncalibrated". PrincipalPoint is a normalized offset from the image center
	// (X right, Y down, in fractions of width/height). (Cx, Cy) follow OpenCV's pixel convention (see
	// PrincipalPointToPixels), so a centered principal point is ((W-1)/2, (H-1)/2).
	FTempoCameraIntrinsics(const FIntPoint& SizeXY, double FocalLength, const FVector2D& PrincipalPoint = FVector2D::ZeroVector);
	const double Fx;
	const double Fy;
	const double Cx;
	const double Cy;
	// Image size in pixels. Carried explicitly so consumers don't infer it from 2*Cx, which is only
	// valid for a centered principal point.
	const int32 Width;
	const int32 Height;
};

class UTempoCamera;

// Per-tile state for the multi-view atlas render. A tile is just a set of view parameters + its own
// view state + distortion assets; no USceneCaptureComponent and no child scene component. The atlas
// render is driven entirely from UTempoCamera::RenderCapture via TempoMultiViewCapture::RenderTiles.
USTRUCT()
struct FTempoCameraTile
{
	GENERATED_BODY()

	// Rotation relative to the parent camera (UE convention: positive yaw=right, positive pitch=up).
	UPROPERTY(VisibleAnywhere)
	FRotator RelativeRotation = FRotator::ZeroRotator;

	// The tile's distorted output extent — width/height in the atlas, *including* any feather
	// margin growth on shared edges. Equals the tile's perspective render output size, which is
	// what the distortion PPM produces and writes into the atlas.
	UPROPERTY(VisibleAnywhere)
	FIntPoint TileOutputSizeXY = FIntPoint::ZeroValue;

	// The tile's destination offset in the atlas. The tile occupies the rect
	// [TileDestOffset, TileDestOffset + TileOutputSizeXY) in atlas pixels. Atlas tile rects are
	// always non-overlapping; with FeatherPixels > 0 the atlas itself is wider than the
	// equidistant output to fit the per-tile feather margins disjointly.
	UPROPERTY(VisibleAnywhere)
	FIntPoint TileDestOffset = FIntPoint::ZeroValue;

	// The slice of the equidistant output image this tile "owns" (centerline pick rule). This is
	// the tile's pre-feather coverage in output space — adjacent tiles' OwnedOutput rects partition
	// the output rect exactly with no overlap. Used by the resolve-map fill to decide which tile
	// is primary at each output pixel and to measure distance to the nearest seam.
	UPROPERTY(VisibleAnywhere)
	FIntPoint OwnedOutputOffset = FIntPoint::ZeroValue;

	// Offset of the tile's covered (rendered) rect within the output image: its owned rect extended
	// by the feather on each seam side. Its size is TileOutputSizeXY.
	UPROPERTY(VisibleAnywhere)
	FIntPoint CoveredOutputOffset = FIntPoint::ZeroValue;

	UPROPERTY(VisibleAnywhere)
	FIntPoint OwnedOutputSize = FIntPoint::ZeroValue;

	// Output focal length for this tile's distortion map fill, in pixels per the model's output
	// unit (r_d for radial / Double Sphere; theta_d radians for Kannala-Brandt). All tiles share
	// the same value — it is the global pixel scale of the full distorted output image.
	double OutputFocalLength = 0.0;

	// The tile's perspective render size (set by InitTileDistortionMap; may differ from TileOutputSizeXY).
	UPROPERTY(VisibleAnywhere)
	FIntPoint SizeXY = FIntPoint::ZeroValue;

	// The tile's perspective render horizontal FOV in degrees (set by InitTileDistortionMap).
	UPROPERTY(VisibleAnywhere)
	float FOVAngle = 90.0f;

	// Signed tan-space frustum bounds (set by InitTileDistortionMap from FDistortionRenderConfig).
	// Drive an off-axis projection matrix that tightly bounds the tile's used render quadrant —
	// for symmetric tiles TanLeft = -TanRight and TanTop = -TanBottom (legacy behavior); for
	// corner / off-axis tiles the bounds are asymmetric, which removes the wasted regions of a
	// symmetric frustum and effectively raises sampling density at the tile's outer edges.
	double TanLeft = -1.0;
	double TanRight = 1.0;
	double TanTop = -1.0;
	double TanBottom = 1.0;

	// How the fit turned and skewed the frustum away from RelativeRotation (set by
	// InitTileDistortionMap; see FDistortionRenderConfig). FitRotation is in Unreal's axes.
	FQuat FitRotation = FQuat::Identity;
	double Skew = 0.0;

	// Re-aim correction in parent r_d units: how far the optical axis sits from the tile's
	// pixel-rect center. Zero for radial/single-capture tiles and for centered fisheye tiles;
	// non-zero for off-axis fisheye tiles, whose aim is the axis of the cone bounding the tile rect.
	double AxisShiftXRd = 0.0;
	double AxisShiftYRd = 0.0;

	UPROPERTY(VisibleAnywhere, Category="Depth")
	float MinDepth = 10.0;

	UPROPERTY(VisibleAnywhere, Category="Depth")
	float MaxDepth = 100000.0;

	// Whether this tile is participating in the current multi-view family.
	UPROPERTY(VisibleAnywhere)
	bool bActive = false;

	// Distortion/label PPM active on this tile's view. Its DistortionMap parameter is bound to
	// DistortionMap below.
	UPROPERTY(VisibleAnywhere)
	UMaterialInstanceDynamic* PostProcessMaterialInstance = nullptr;

	// Per-tile distortion map (PF_R16G16B16A16_UNORM: output→render UV in RG, coverage in B).
	UPROPERTY(VisibleAnywhere)
	UTexture2D* DistortionMap = nullptr;

	// Per-tile post-process settings — carries the distortion PPM blendable + AE bias override.
	UPROPERTY()
	FPostProcessSettings PostProcessSettings;

	// Per-tile scene view state (TAA/AE history). Not a UPROPERTY — manages its own lifetime.
	FSceneViewStateReference ViewState;

	// One-shot camera-cut flag consumed by the next multi-view render.
	bool bCameraCut = false;

	// World time of this tile's last render, or negative if it hasn't rendered since (re)activation.
	// Drives the motion vector rewarp's extrapolation factor.
	double LastCaptureWorldTime = -1.0;
};

// One capture of a camera, set up for rendering: its views and everything its render and the work
// after it need. Its views point at FastPathPP, so it must stay where it was prepared.
struct FTempoCameraPreparedCapture
{
	TArray<TempoMultiViewCapture::FViewSetup> ViewSetups;
	FPostProcessSettings FastPathPP;
	FTempoCameraTile* SingleActiveTile = nullptr;
	FTextureRenderTargetResource* SharedRTResource = nullptr;
	FSceneInterface* Scene = nullptr;
	float ResolutionFraction = 1.0f;
	float MaxExtrapolationFactor = 1.0f;
	bool bSingleTileFastPath = false;
	bool bAnyTileNeedsRewarp = false;
	bool bLabelsNeeded = false;
	// Whether anything will read the color; without it the capture renders unlit.
	bool bColorNeeded = true;
};

UCLASS(Blueprintable, BlueprintType, ClassGroup=(Custom), meta=(BlueprintSpawnableComponent))
class TEMPOSENSORS_API UTempoCamera : public UTempoTiledSceneCaptureComponent
{
	GENERATED_BODY()

public:
	UTempoCamera();

	// UTempoSceneCaptureComponent2D hooks. UTempoCamera drives its own timer and manages its own
	// readback from SharedFinalTextureTarget (not the inherited TextureTarget, which is used as
	// the LDR output of the proxy tonemap capture).
	virtual void InitRenderTarget() override;

	// Rebuild only the depth-dependent resources: SharedFinalTextureTarget (format varies with
	// depth) and the staging texture ring. Leaves the inherited TextureTarget, SharedTextureTarget,
	// and SharedAuxTextureTarget intact so the proxy's persistent view state (TAA/AE history)
	// stays consistent across depth toggles.
	void InitFinalRenderTargetAndStaging();

	// Each request is answered once, by the first capture new enough for it, except that a video request
	// is answered with every frame encoded since the last one, so its requester must not ask again from
	// each answer. Game thread, or from a request's own Respond.
	void RequestMeasurement(FColorImageRequest Request);
	void RequestMeasurement(FLabelImageRequest Request);
	void RequestMeasurement(FDepthImageRequest Request);
	void RequestMeasurement(FBoundingBoxesRequest Request);
	void RequestMeasurement(FVideoRequest Request);
	// Game thread only.
	void RequestMeasurement(FEncodedImageRequest Request);

	// The same, answered with gRPC messages.
	void RequestMeasurement(const TempoSensors::ColorImageRequest& Request, const TResponseDelegate<TempoSensors::ColorImage>& ResponseContinuation);
	void RequestMeasurement(const TempoSensors::LabelImageRequest& Request, const TResponseDelegate<TempoSensors::LabelImage>& ResponseContinuation);
	void RequestMeasurement(const TempoSensors::DepthImageRequest& Request, const TResponseDelegate<TempoSensors::DepthImage>& ResponseContinuation);
	void RequestMeasurement(const TempoSensors::BoundingBoxesRequest& Request, const TResponseDelegate<TempoSensors::BoundingBoxes>& ResponseContinuation);
	void RequestMeasurement(const TempoSensors::VideoRequest& Request, const TResponseDelegate<TempoSensors::VideoFrame>& ResponseContinuation);

	FTempoCameraIntrinsics GetIntrinsics() const;

	// The lens model and distortion coefficients, as set or calibrated.
	const FTempoLensParameters& GetLensParameters() const { return LensParameters; }

	/**
	 * Configure the camera from a calibration: the image size, the focal length and principal point in pixels,
	 * and the lens. The principal point is in OpenCV's pixel convention, which puts pixel centers on integers,
	 * so a centered one is ((W-1)/2, (H-1)/2). The horizontal FOV is the one at which the lens model's own
	 * projection gives FocalLength, on the lens's physical branch, so GetIntrinsics reports the calibration it
	 * was given. A calibration whose corners lie past where the lens's distortion can be inverted is accepted, and
	 * those corners render as out-of-domain, as ValidateFOV reports. It can be called on a running camera. Returns
	 * false, changing nothing, when the principal point is outside the image or no FOV the camera can render
	 * realizes FocalLength with this lens.
	 */
	UFUNCTION(BlueprintCallable, Category = "Tempo")
	bool SetCalibratedIntrinsics(const FIntPoint& InSizeXY, double FocalLength, const FVector2D& PrincipalPoint, const FTempoLensParameters& InLensParameters);

	// Begin ITempoSensorInterface
	virtual TOptional<TFuture<void>> SendMeasurements() override;
	virtual bool HasPendingMeasurementRequests() const override;
	// End ITempoSensorInterface

	bool HasPendingCameraRequests() const;

	// Render-thread hook. Encodes a frame for any pending video stream subscribers, layered on top
	// of the base CPU readback path. Called via UTempoSensorServiceSubsystem::OnRenderFrameCompleted.
	virtual void OnRenderCompleted() override;
	virtual bool IsAwaitingRender() override;
	virtual void BlockUntilMeasurementsReady() const override;

	// Releases the motion vector rewarp extension once Super has deactivated the tiles.
	virtual void OnUnregister() override;

	virtual void BeginPlay() override;

	// Stops the readback watcher's launches and waits for the decodes launched off the game thread,
	// before the world that owns this camera is cleaned up.
	virtual void EndPlay(const EEndPlayReason::Type EndPlayReason) override;

	// USceneCaptureComponent::AddReferencedObjects only walks the inherited ViewStates indirect
	// array; our per-tile FSceneViewStateReference members aren't in that array, so the MIDPool
	// each view state holds (UMaterialInstanceDynamic instances created on demand by
	// UMaterialInterface::OverrideBlendableSettings for any PostProcessVolume material applied to
	// the view) is unreachable from GC. Once those MIDs get collected, queued render commands
	// still hold raw pointers to their FMaterialRenderProxy and fatal in CacheUniformExpressions.
	// Forward each tile's view state to the collector to keep its MIDPool reachable.
	static void AddReferencedObjects(UObject* InThis, FReferenceCollector& Collector);

	// The capture, in phases, for a caller that renders several cameras' views as one view family
	// (UTempoSensorServiceSubsystem). RenderCapture is PrepareCapture then RenderPreparedCapture with
	// a sink that renders immediately.
	//
	// Game thread. Sets up this frame's capture. Returns false if there is nothing to render.
	bool PrepareCapture(FTempoCameraPreparedCapture& Prepared);
	// Renders a prepared capture and everything after it through Sink.
	void RenderPreparedCapture(FTempoCameraPreparedCapture& Prepared, TempoMultiViewCapture::FCaptureSink& Sink);
	// Everything after the views have rendered into the final target: the read, the exposure
	// controller, the staging copy. For a capture whose views another family rendered (a single
	// tile on the fast path) and copied into GetFinalTextureTarget.
	void FinishCapture(FTempoCameraPreparedCapture& Prepared, TempoMultiViewCapture::FCaptureSink& Sink);
	// Lets the camera's view extensions (motion vector rewarp, custom depth skip) be gathered into
	// the family set up while they are active. With bOwnViewsOnly the custom depth skip acts only
	// on this camera's views, for a family other cameras' views share.
	void SetCaptureExtensionsActive(const FTempoCameraPreparedCapture& Prepared, bool bActive, bool bOwnViewsOnly);
	// Whether the camera's capture renders on the single-tile fast path: one view, straight into
	// GetFinalTextureTarget.
	bool IsSingleTileFastPath() const;
	// Calls Callback with each of the camera's view states.
	void ForEachViewState(TFunctionRef<void(FSceneViewStateInterface*)> Callback);
	// The target the fast path renders into and the readback copies from.
	UTextureRenderTarget2D* GetFinalTextureTarget() const { return SharedFinalTextureTarget; }
	// The multi-tile path's pieces, for a caller that renders several multi-tile cameras' tiles as the
	// views of one family: the HDR atlas the tiles render into, the show flags they render with (the
	// camera's own, minus the effects the proxy applies once to the stitched image), and the stitch of
	// the atlas into the camera's HDR image with its exposure meter.
	UTextureRenderTarget2D* GetTilesTextureTarget() const { return SharedTextureTarget; }
	void ApplyTileShowFlags();
	void AddStitch(TempoMultiViewCapture::FCaptureSink& Sink);

protected:
	// Whether to capture this frame: a request is waiting, or one has been since the last capture. See
	// bRequestedSinceCapture.
	virtual bool HasPendingRequests() const override { return bRequestedSinceCapture || HasPendingCameraRequests() || !PendingEncodedImageRequests.IsEmpty(); }
	virtual int32 GetNumActiveTiles() const override;
	virtual void RenderCapture() override;

	TFuture<void> DecodeAndRespond(TSharedPtr<FTextureRead> TextureRead,
		TArray<FColorImageRequest> ColorRequests, TArray<FLabelImageRequest> LabelRequests,
		TArray<FDepthImageRequest> DepthRequests, TArray<FBoundingBoxesRequest> BoundingBoxRequests, double TransmissionTime);

	// Render thread, or the readback watcher's thread right after it read one of this camera's
	// reads: launch the decode of the head read now, with the requests waiting for it, instead of at
	// the game thread's next poll (which is the next step's end while a client steps).
	void LaunchDecodeForCompletedRead_RenderThread();
	virtual void WaitForDecodes() override;

	// Begin UTempoTiledSceneCaptureComponent tile interface
	virtual void SyncTiles() override;
	virtual bool HasDetectedParameterChange() const override;
	virtual void ReconfigureTilesNow() override;
	virtual void UpdateInternalMirrors() override;
	virtual void DeactivateAllTiles() override;
	virtual void ApplyLabelOverridesToTiles() override;
	// End UTempoTiledSceneCaptureComponent tile interface

	// Returns SharedFinalTextureTarget so OnRenderCompleted reads from the merged output.
	virtual UTextureRenderTarget2D* GetReadbackTextureTarget() const override { return SharedFinalTextureTarget; }

	void ConfigureTile(FTempoCameraTile& Tile, double YawOffset, double PitchOffset, double FOutput, const FIntPoint& TileSizeXY, const FIntPoint& TileDestOffset, const FIntPoint& CoveredOffset, const FIntPoint& OwnedOffset, const FIntPoint& OwnedSize, double AxisShiftXRd, double AxisShiftYRd, ETempoTileFrustumFit FrustumFit, bool bActivate);

	// Recompute OutputResolveMap and OutputResolveWeight from the current tile layout. Must run
	// after SyncTiles whenever tile geometry changes. Cheap with FeatherPixels=0 (writes the
	// identity map) and bounded by SizeXY.X * SizeXY.Y otherwise.
	void RebuildResolveMaps();
	void ApplyTilePostProcess(FTempoCameraTile& Tile);
	void SetTileDepthEnabled(FTempoCameraTile& Tile, bool bTileDepthEnabled);
	// The post process material a tile renders with: per depth setting and, with depth on, per path.
	UMaterialInterface* GetTileMaterial(bool bTileDepthEnabled) const;
	void InitTileDistortionMap(FTempoCameraTile& Tile, ETempoTileFrustumFit FrustumFit);
	// Log how densely the tile's perspective render samples its output, relative to UpsamplingFactor 1:
	// the factor the tile needs at its 99th-percentile and most demanding pixels, at the image's optical
	// center and at its least demanding pixel, and its worst-case oversampling. Diagnostic only; does
	// not change the render.
	void LogTileSamplingDensity(const FTempoCameraTile& Tile, const FLensModel& Model, const FDistortionRenderConfig& Config, const FVector2D& PrincipalPoint) const;
	// Push the tile's tan-bounds and filter type onto its distortion PPM. Call after anything that
	// can hand the tile a fresh MID, which starts from the material's placeholder defaults.
	void ApplyTileMaterialParams(FTempoCameraTile& Tile);
	void AllocateTileViewState(FTempoCameraTile& Tile);
	void DeactivateTile(FTempoCameraTile& Tile);

	void SetDepthEnabled(bool bDepthEnabledIn);
	void ApplyDepthEnabled();
	// SetTileDepthEnabled for an active tile, with the rest of what its material needs.
	void ApplyTileDepthEnabled(FTempoCameraTile& Tile);

	void ValidateFOV() const;

#if WITH_EDITOR
	virtual void PostEditChangeProperty(FPropertyChangedEvent& PropertyChangedEvent) override;
#endif

	// Lens distortion parameters. Used by BrownConrady (K1-K3) and Rational (K1-K6) models.
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Tempo")
	FTempoLensParameters LensParameters;

	// Feather width (in equidistant-output pixels) used to blend across tile seams in multi-tile
	// configurations. Each tile renders an extra FeatherPixels of angular margin on every shared
	// edge into a correspondingly larger atlas region; the stitch pass then linearly blends across
	// the 2*FeatherPixels-wide overlap straddling each seam, hiding the per-tile TAA/TSR history
	// discontinuity. Zero disables feathering — atlas equals the equidistant output exactly.
	// Single-tile (Brown-Conrady / Rational / single-capture equidistant) configurations have no
	// seams and ignore this setting. Default 16 px is wide enough to mask per-tile temporal-history
	// differences while keeping perimeter overdraw under a few percent.
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Tempo", meta=(UIMin=0, UIMax=64, ClampMin=0, ClampMax=128))
	int32 FeatherPixels = 16;

	// When true, each tile rasterizes at ScreenPercentage% of its view-rect size and TSR (or
	// TAAU, or spatial upscale, depending on the tile's AA method) upsamples to the full view
	// rect. Tunes rasterization-vs-view-rect ratio only — the perspective render's resolution
	// (the view rect, which is what the distortion PPM samples as scene color) is unchanged.
	// Use UpsamplingFactor to change that. Off by default to match the engine's stock
	// scene-capture behavior; turn on to trade some shading detail for substantial GPU savings.
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Tempo")
	bool bEnableScreenPercentage = false;

	// Per-tile primary screen percentage (rasterization fraction, in percent of the tile's view
	// rect). Applied via the multi-view family's FLegacyScreenPercentageDriver and only honored
	// when bEnableScreenPercentage is true. 100 = no upscale. <100 = render smaller, upsample
	// (TSR when AA is TSR/TAA — the default for our tiles — else spatial). >100 = supersample.
	// Independent of UpsamplingFactor: this scales rasterization relative to the view rect; the
	// view rect itself is set by SizeXY * UpsamplingFactor.
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Tempo", meta=(EditCondition="bEnableScreenPercentage", UIMin=25, UIMax=200, ClampMin=25, ClampMax=200))
	float ScreenPercentage = 100.0f;

	// Scales the perspective render's view-rect resolution (and hence the resolution of the
	// scene color the distortion PPM resamples) by this factor. The equidistant output stays
	// at SizeXY — the stitch+feather pass filters each output pixel's full footprint in the K×
	// distorted atlas down to SizeXY. Useful when distortion is concentrated in a small angular region
	// (wide-FOV / fisheye) and 1:1 perspective:output sampling produces visibly fuzzy or
	// pixelated regions in the resampled output. Independent of bEnableScreenPercentage. Atlas
	// and aux RT memory grow by K². K=1 disables (byte-identical to no-upsampling behavior).
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Tempo", meta=(UIMin=1.0, UIMax=4.0, ClampMin=1.0, ClampMax=4.0))
	float UpsamplingFactor = 1.0f;

	// Shapes the frustum of each tile of a multi-tile (fisheye) camera to what the tile shows, so the
	// most sparsely sampled part of the image is as sharp at a smaller UpsamplingFactor (which this
	// does not change). Two tiles are turned and rolled; four are also skewed, so that the sides of
	// their frustums lean. No effect on single-tile cameras.
	// Disable it if lighting, shadows or ambient occlusion look wrong in a four-tile camera, or change
	// across its seams: some engine effects assume a frustum with upright sides. Distance field AO can
	// shade a few objects wrongly, SSAO comes out slightly dark, and screen space GI and indirect
	// capsule shadows are untested. Also disable it to compare with images captured before this
	// setting existed. Disabled, each tile gets a plain upright frustum around its content, which may
	// need a larger UpsamplingFactor.
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Tempo")
	bool bOptimizeTileFrustums = true;

	// Rescales the object-motion part of each tile's motion vectors to span the interval since the
	// tile last rendered. The engine advances object motion vectors once per scene tick, so a camera
	// capturing every N ticks would otherwise hand TSR and Lumen vectors N times too short for every
	// moving object, and they ghost. Decided per tile per capture from the time actually elapsed
	// since the tile last rendered against the tick's delta: a tile that rendered last tick (a
	// camera at the fixed-step rate, or every tick in wall-clock mode) costs nothing, one that
	// didn't costs a rect copy of the velocity texture and one compute pass over its rect. Only
	// takes effect when r.VelocityOutputPass is 0 (the default) or 1, i.e. velocity is written
	// before the end of the base pass.
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Tempo")
	bool bRewarpMotionVectors = true;

	// When true, TextureFilterType is auto-selected from the lens model + FOV: Pinhole -> Nearest,
	// any other (Brown-Conrady / Rational / KannalaBrandt / DoubleSphere) -> Bicubic.
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Tempo")
	bool bAutoTextureFilterType = true;

	// Texture filter applied by the distortion post-process material when sampling the perspective
	// render target. Editable only when bAutoTextureFilterType is false.
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Tempo", meta=(EditCondition="!bAutoTextureFilterType"))
	ETempoTextureFilterType TextureFilterType = ETempoTextureFilterType::Bilinear;

	// Resolve the filter actually pushed to the distortion PPM: TextureFilterType when manual, else
	// derived from LensParameters.LensModel per the bAutoTextureFilterType comment.
	ETempoTextureFilterType GetEffectiveTextureFilterType() const;

	// Whether this camera can measure depth. Disabled when not requested to optimize performance.
	// Toggled on immediately when a depth request arrives; toggled off only after several
	// consecutive frames without one (debounced) to ride out the sub-frame gap between a streaming
	// gRPC client receiving a response and re-issuing the next request. Without the debounce, the
	// flip races the async RT/staging reinit on the render thread (same failure mode as the
	// lidar's bColorEnabled — see UTempoLidar::FramesWithoutColor).
	UPROPERTY(VisibleAnywhere, BlueprintReadOnly, Category = "Tempo")
	bool bDepthEnabled = false;

	// Frames seen without any depth request. Resets to 0 on every frame a depth request is
	// observed; bDepthEnabled flips off only when this exceeds DepthOffDebounceFrames.
	int32 FramesWithoutDepth = 0;
	uint64 LastFrameWithoutDepth = MAX_uint64;
	static constexpr int32 DepthOffDebounceFrames = 30;

	// The engine frame of the last label or bounding box request. A capture renders the custom
	// depth pass the label channel is packed from only while one is pending or arrived within
	// LabelOffDebounceFrames, the same allowance as depth for a streaming client's gap between a
	// response and its next request.
	uint64 LastLabelRequestFrame = 0;
	static constexpr int32 LabelOffDebounceFrames = 30;

	// The engine frame of the last color or video request: the same allowance, for the lit color.
	uint64 LastColorRequestFrame = 0;
	bool bWasColorNeeded = true;

	// The minimum depth this camera can measure (if depth is enabled). Will be set to the global near clip plane.
	UPROPERTY(VisibleAnywhere, BlueprintReadOnly, Category = "Tempo")
	float MinDepth = 10.0;

	// The maximum depth this camera can measure (if depth is enabled). Will be set to UTempoSensorsSettings::MaxCameraDepth.
	UPROPERTY(VisibleAnywhere, BlueprintReadOnly, Category = "Tempo")
	float MaxDepth = 100000.0;

	int32 NumResponded = 0;

	// The image requests waiting for a frame. Added by the game thread, taken by whichever thread
	// launches a decode (the render thread as a read completes, or the game thread's send): all under
	// RequestsMutex. bDepthRequestedSinceSend carries a taken depth request into the next send's
	// depth toggle.
	TArray<FColorImageRequest> PendingColorImageRequests;
	TArray<FLabelImageRequest> PendingLabelImageRequests;
	TArray<FDepthImageRequest> PendingDepthImageRequests;
	TArray<FBoundingBoxesRequest> PendingBoundingBoxesRequests;
	mutable FCriticalSection RequestsMutex;
	// Taken by the next capture that can answer them. Game thread only.
	TArray<FEncodedImageRequest> PendingEncodedImageRequests;
	TSharedPtr<FTempoCameraEncodedImages, ESPMode::ThreadSafe> EncodedImages;
	bool bDepthRequestedSinceSend = false;
	// Whether an image request has been waiting at some point since the last capture: set as one
	// arrives, and by a capture that leaves one waiting. Game thread only. The server takes a stream's
	// next request early in the frame, before the capture timer, but the render thread decodes an
	// earlier capture's read as soon as it completes, and with pipelined rendering it does so while
	// the game thread runs the next frame. A decode launched between the server's tick and the
	// capture timer takes the request waiting for this frame, and the stream asks again only next
	// frame, so with nothing waiting the capture would be skipped: the stream loses that step. The
	// read captured for it instead waits for the stream's next request.
	bool bRequestedSinceCapture = false;
	// The image request kinds (ERequestKind bits) with a request waiting, and those the last decode
	// launched answered, under RequestsMutex. Every stream asks for its next image only once its last
	// response is written, and a depth image takes longer to write than a color one, so between frames
	// a read can complete with one of a camera's streams back and another not yet. See
	// HasPendingMeasurementRequests.
	enum ERequestKind : uint8 { RK_Color = 1, RK_Label = 2, RK_Depth = 4, RK_BoundingBoxes = 8 };
	uint8 GetPendingRequestKinds_Locked() const;
	// The kinds a completed read can answer.
	static uint8 GetServedRequestKinds(const FTextureRead& Read);
	// The kinds requested lately, whether or not one is waiting. The GPU splits out an image of each (see
	// FTempoCameraSplitRead), so that a stream whose next request comes after the capture finds its image
	// there. Under RequestsMutex.
	uint8 GetRecentRequestKinds_Locked() const;
	uint64 LastRequestFrames[4] = {};
	bool bRequestedBefore[4] = {};
	static constexpr int32 RequestKindForgetFrames = 30;
	void AddRequestKind_Locked(ERequestKind Kind);
	// What to have the GPU split out of this capture, or null to read the packed image back.
	TSharedPtr<FTempoCameraSplitRead> MakeSplitRead(bool bColorRendered, bool bLabelsRendered);
	TSharedPtr<FTempoCameraSplitBuffers> SplitBuffers;
	static uint8 GetRequestKinds(const TArray<FColorImageRequest>& ColorRequests, const TArray<FLabelImageRequest>& LabelRequests,
		const TArray<FDepthImageRequest>& DepthRequests, const TArray<FBoundingBoxesRequest>& BoundingBoxRequests);
	uint8 LastAnsweredRequestKinds = 0;
	// No image stream is answered with a capture older than it asked for. A stream's first request
	// may only be answered by a capture taken after the request arrived. Without this rule, a read
	// that was captured before the client asked (left in the queue, or completing between the
	// request's arrival and the next capture) answers it, and the image predates whatever the client
	// did just before asking, such as moving the camera. Kinds the read can't serve (labels, when it
	// rendered none) wait for the next capture, so one client's streams split across two captures.
	// A later request only needs a capture newer than its stream's last response. That is what lets
	// pipelined rendering answer a request with the capture taken for the one before it (see
	// bRequestedSinceCapture). Streams are told apart by their response delegate, which the server
	// binds once per stream. Under RequestsMutex.
	TMap<FDelegateHandle, int32> StreamLastSequenceIds;
	// A stream not answered for this many captures is forgotten, and its next request counts as a
	// first one. Closed streams leave entries behind; this is what clears them.
	static constexpr int32 StreamForgetCaptures = 100;
	int32 GetMinSequenceId_Locked(const FDelegateHandle& Stream) const;
	// The world time at the game thread's latest send. A decode the render thread launches before the
	// next one is stamped with it, or with its read's capture time if that is later.
	double LastSendTimeSeconds = 0.0;
	// Decodes launched from the render thread or the readback watcher, waited on by the game thread at
	// the frame's send.
	TArray<TFuture<void>> RenderThreadDecodes;
	// The camera's liveness for the readback watcher: each read holds it weakly and the watcher launches
	// the decode through it. BeginPlay sets Camera and EndPlay clears it under the lock, so a launch in
	// progress finishes before EndPlay waits for the decodes, and none starts after it.
	struct FLaunchHandle
	{
		FCriticalSection Lock;
		UTempoCamera* Camera = nullptr;
	};
	TSharedRef<FLaunchHandle> LaunchHandle = MakeShared<FLaunchHandle>();
	// Decodes of this camera in flight, from either thread: a stream's responses stay in capture
	// order because the next decode is launched only when this is zero.
	TSharedRef<std::atomic<int32>> DecodesInFlight = MakeShared<std::atomic<int32>>(0);
	TArray<FVideoRequest> PendingVideoRequests;

	// Guards the video state shared between the game and render threads: PendingVideoRequests (Add
	// in RequestMeasurement, Empty in SendMeasurements) and the lazy publication of the VideoEncoder
	// pointer below. OnRenderCompleted (render thread) snapshots both under this lock, so it never
	// observes a half-constructed encoder, or calls Last() on an array a concurrent Empty() just
	// cleared. (The encoder's own drained-packet handoff is a separate MPSC TQueue, safe on its own.)
	FCriticalSection VideoStateMutex;

	// H.264 encoder shared across all subscribed video stream clients. Created lazily on the first
	// VideoRequest, reconfigured on size/codec/profile/bitrate/KFI changes, kept alive while any
	// requests are pending. TPimplPtr keeps the wrapper out of the header: its deleter is captured
	// (with a complete type) at MakePimpl time, so the compiler-generated members of this UObject --
	// including the UHT vtable-helper constructor emitted in the .gen.cpp -- never need the complete
	// type. (A plain TUniquePtr<incomplete> member fails there with -Wdelete-incomplete.)
	TPimplPtr<class FTempoCameraVideoEncoder> VideoEncoder;

	// Encoder is reconfigured the first time we encode a frame whose params don't match — the
	// camera doesn't know its resolution until SharedFinalTextureTarget is allocated.
	bool bVideoEncoderConfigured = false;

	// The capture in SharedFinalTextureTarget, for the video encoder. The request waiting as it
	// is taken is recorded with it: that request can be answered with an earlier capture's packet before
	// the render thread gets to this one, and checking for a request only then skipped the capture, so
	// the stream lost a frame if the next one was taken before it asked again.
	// Published by RenderCapture via a render command queued behind the RT draws, and touched only on the
	// render thread.
	struct FVideoCapture
	{
		// Whether it has color and has not been encoded.
		bool bUnencoded = false;
		// Whether a request asked for it. Settings and EncoderGeneration are that request's.
		bool bRequested = false;
		int32 SequenceId = 0;
		double CaptureTime = 0.0;
		FTempoVideoSettings Settings;
		uint64 EncoderGeneration = 0;

		// Records the latest of Requests, if there is one, as asking for this capture.
		void TakeSettings(const TArray<FVideoRequest>& Requests)
		{
			if (!Requests.IsEmpty())
			{
				bRequested = true;
				Settings = Requests.Last().Settings;
				EncoderGeneration = Requests.Last().EncoderGeneration;
			}
		}
	};
	FVideoCapture CapturedVideo;

	// Tile slots (fixed size: TL, TR, BL, BR). Stable storage — indices are never invalidated
	// and held addresses remain valid across reconfigures. Transient: runtime-only state.
	UPROPERTY(Transient)
	FTempoCameraTile Tiles[4];

	// Internal tracking for runtime change detection. Mirrors the watched properties after
	// they have been pushed to tiles via ReconfigureTilesNow.
	FTempoLensParameters LensParameters_Internal;
	float FOVAngle_Internal = -1.0f;
	FIntPoint SizeXY_Internal = FIntPoint(-1, -1);
	int32 FeatherPixels_Internal = -1;
	float UpsamplingFactor_Internal = -1.0f;
	bool bOptimizeTileFrustums_Internal = true;
	bool bAutoTextureFilterType_Internal = true;
	ETempoTextureFilterType TextureFilterType_Internal = ETempoTextureFilterType::Bilinear;

	// Shared render target holding the stitched aux output (label + depth bytes) from all
	// active tiles. Merged with the proxy capture's tonemapped color into SharedFinalTextureTarget.
	UPROPERTY(Transient, VisibleAnywhere)
	UTextureRenderTarget2D* SharedAuxTextureTarget = nullptr;

	// HDR, sized to SizeXY (the equidistant output). Produced by the stitch+feather Canvas pass
	// from SharedTextureTarget (the per-tile atlas) via OutputResolveMap/OutputResolveWeight, and
	// consumed by the proxy tonemap PPM as scene color (HDRColorRT). Size matches the proxy
	// capture's TextureTarget so the canvas UV mapping is identity.
	UPROPERTY(Transient, VisibleAnywhere)
	UTextureRenderTarget2D* SharedStitchHDRTextureTarget = nullptr;

	// Per-output-pixel atlas UVs of the two contributing tiles (RGBA fp16: AtlasU_A, AtlasV_A,
	// AtlasU_B, AtlasV_B). Sized to SizeXY. With FeatherPixels=0 only the A pair is meaningful and
	// equals output UV remapped through the (identity) atlas layout.
	UPROPERTY(Transient, VisibleAnywhere)
	UTexture2D* OutputResolveMap = nullptr;

	// Per-output-pixel blend weight (R fp16). Encodes how much tile A contributes; tile B
	// contributes 1-Weight. Pixels outside any feather band have Weight=1 (only A contributes).
	// At a seam centerline Weight=0.5. Sized to SizeXY.
	UPROPERTY(Transient, VisibleAnywhere)
	UTexture2D* OutputResolveWeight = nullptr;

	// Atlas size in pixels. Equals SizeXY when there are no inter-tile seams (single-tile or
	// FeatherPixels=0); otherwise grows by 2*FeatherPixels per shared seam axis to give each
	// tile's covered output a disjoint atlas region.
	FIntPoint AtlasSize = FIntPoint::ZeroValue;

	// Final merged render target. A Canvas pass using the merge material combines the proxy's
	// tonemapped TextureTarget with SharedAuxTextureTarget into this RT; the staging copy reads
	// from here.
	UPROPERTY(Transient, VisibleAnywhere)
	UTextureRenderTarget2D* SharedFinalTextureTarget = nullptr;

	// Dynamic instance of the stitch merge material, with its "ColorRT" and "AuxRT" parameters
	// bound to the tonemapped (inherited TextureTarget) and aux render targets respectively.
	// Created lazily.
	UPROPERTY(Transient)
	UMaterialInstanceDynamic* MergeMID = nullptr;

	// Create MergeMID if needed and (re)bind its ColorRT/AuxRT parameters. Returns nullptr if
	// the merge material is not configured or either source RT is missing.
	UMaterialInstanceDynamic* GetOrCreateStitchMergeMID();

	// Dynamic instance of the aux unpack material with its "TileRT" parameter bound to
	// SharedTextureTarget. The material samples atlas alpha through the resolve map (using the
	// owning-tile UV when Weight >= 0.5, else the secondary tile UV) and unpacks label+depth
	// bits into SharedAuxTextureTarget. Pick-by-ownership (rather than blending) is intentional —
	// label is integer and depth is bit-packed, neither is safely averageable.
	UPROPERTY(Transient)
	UMaterialInstanceDynamic* AuxAtlasMID = nullptr;

	// Create AuxAtlasMID if needed and (re)bind TileRT/OutputResolveMap/OutputResolveWeight.
	// Returns nullptr if the aux material is not configured or SharedTextureTarget is missing.
	UMaterialInstanceDynamic* GetOrCreateAuxAtlasMID();

	// Dynamic instance of the stitch+feather material. Run as a full-screen Canvas pass over
	// SharedStitchHDRTextureTarget. Samples SharedTextureTarget at the two atlas UVs from the
	// resolve map and lerps by the weight, producing the linear HDR equidistant output that the
	// proxy tonemap PPM then consumes as scene color.
	UPROPERTY(Transient)
	UMaterialInstanceDynamic* StitchColorMID = nullptr;

	// Create StitchColorMID if needed and (re)bind AtlasRT/OutputResolveMap/OutputResolveWeight.
	UMaterialInstanceDynamic* GetOrCreateStitchColorMID();

	// Dynamic instance of the proxy tonemap post-process material, with its "HDRColorRT"
	// parameter bound to SharedTextureTarget. Created lazily and appended to this component's
	// PostProcessSettings.WeightedBlendables so it runs during the proxy scene capture.
	UPROPERTY(Transient)
	UMaterialInstanceDynamic* ProxyTonemapMID = nullptr;

	// Create ProxyTonemapMID if needed, (re)bind its HDRColorRT parameter to SharedTextureTarget,
	// and ensure it is present in this component's PostProcessSettings.WeightedBlendables.
	UMaterialInstanceDynamic* GetOrCreateProxyTonemapMID();

	// Exposure bias (EV) applied to every tile's manual exposure before each capture. In the
	// multi-tile path the tiles carry the camera's entire exposure: a tile's PreExposure (what TSR,
	// Lumen and the fp16 scene color see) is then the exposure of the final image, and the proxy
	// capture only tonemaps, at a fixed exposure of 1. The bias is auto exposure re-derived on the
	// CPU from the camera's own light meter (ExposureMeter) with the engine's own target, range and
	// speed rules (UpdateSharedExposure), so the camera's auto exposure settings keep their meaning.
	// The tile family renders with the EyeAdaptation show flag set: the engine only honors
	// AutoExposureBias, and only computes a PreExposure, while it is, and TSR's shading rejection
	// is calibrated for pre-exposed input.
	float SharedExposureBias = 0.0f;
	bool bHasValidSharedExposure = false;

	// Controller state: the engine's smoothed "exposure" luminance (its reciprocal, times the
	// exposure compensation, is the exposure scale) and the sim time of the capture it last stepped on.
	float SmoothedSceneLuminance = 0.0f;
	double LastSharedExposureUpdateTime = -1.0;

	// The light meter: each multi-tile capture's stitched HDR image is metered with the engine's
	// histogram and read back tagged with the bias it was rendered with. The engine's own readback
	// (the proxy's eye adaptation) reports the newest result the GPU has finished, of whichever
	// capture that was, and how many captures old it is varies with load; dividing it by the bias
	// of an assumed capture made the controller oscillate whenever the assumption was wrong.
	TSharedPtr<FTempoCameraExposureMeter, ESPMode::ThreadSafe> ExposureMeter;

	// The id of the newest capture handed to the meter, and of the newest when the controller was
	// last seeded from the fast path; measurements of captures before the seed are discarded.
	int64 ExposureMeterCaptureId = 0;
	int64 ExposureMeterSeedCaptureId = 0;

	// Queue the stitched HDR image just drawn for metering, tagged with the bias it rendered with.
	void EnqueueExposureMeter();

	// Step the exposure controller once per capture: before a multi-tile capture renders, from the
	// light meter's readings through the capture before the previous one, or after a fast path
	// capture, seeded from the tile's own auto exposure so a later switch into the multi-tile path
	// starts at the exposure the scene already has.
	void UpdateSharedExposure(bool bSingleTileFastPath, FTempoCameraTile* SingleActiveTile);

	// Push the per-tile exposure settings (manual method at the shared bias, no physical camera,
	// no bias curve) onto a tile's post-process settings.
	void ApplyTileExposureSettings(FTempoCameraTile& Tile) const;

	// Tracks whether the previous capture used the single-tile fast path. When this flips, the
	// active tile's TAA/AE history was conditioned on a different post-process configuration;
	// force a camera cut on transition so TAA doesn't sample stale history.
	bool bWasSingleTileFastPath = false;

	// Motion vector rewarp extension, created by the first capture that needs it and released in
	// OnUnregister. Gathered only into this camera's tile family, and only while rewarping is on.
	TSharedPtr<FTempoMotionVectorRewarpViewExtension, ESPMode::ThreadSafe> MotionVectorRewarpExtension;

	// Returns the extension, creating it if the world has a scene; nullptr otherwise.
	FTempoMotionVectorRewarpViewExtension* GetOrCreateMotionVectorRewarpExtension();

	// Custom depth skip extension, created by the first capture that needs it and released in
	// OnUnregister. Gathered only into this camera's families, and only while active.
	TSharedPtr<FTempoCustomDepthSkipViewExtension, ESPMode::ThreadSafe> CustomDepthSkipExtension;

	// Returns the extension, creating it if the world has a scene; nullptr otherwise.
	FTempoCustomDepthSkipViewExtension* GetOrCreateCustomDepthSkipExtension();

	// Retention list for distortion textures that have been replaced but may still be referenced
	// by in-flight render commands.
	UPROPERTY(Transient)
	TArray<UTexture2D*> RetainedDistortionMaps;

	// Retire a distortion map that's being replaced: moves it into the retention list so it
	// can't be GC'd while render commands from prior captures still reference it.
	void RetireDistortionMap(UTexture2D* DistortionMap);
};
