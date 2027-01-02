// Copyright Tempo Simulation, LLC. All Rights Reserved

#pragma once

#include "TempoSensorsTypes.h"

#include "CoreMinimal.h"
#include "Engine/DeveloperSettings.h"

#include "TempoSensorsSettings.generated.h"

class UDataTable;

// Broadcast when the set of labels, or which objects earn them, changes. Listeners must re-derive
// everything they cached from the label table and re-label the world.
DECLARE_MULTICAST_DELEGATE(FTempoSensorsLabelSettingsChanged);

// Broadcast when the overridable/overriding label row pair changes, including when the label table
// they name rows in is replaced. Listeners must re-resolve the pair to label IDs and re-push them.
DECLARE_MULTICAST_DELEGATE(FTempoSensorsLabelOverridesChanged);

/**
 * TempoSensors Plugin Settings.
 */
UCLASS(Config=Plugins, DefaultConfig)
class TEMPOSENSORS_API UTempoSensorsSettings : public UDeveloperSettings
{
	GENERATED_BODY()

public:
	UTempoSensorsSettings();

	virtual void PostInitProperties() override;

#if WITH_EDITOR
	virtual FText GetSectionText() const override;
#endif

	// Labels
	TObjectPtr<UDataTable> GetSemanticLabelTable() const { return RuntimeSemanticLabelTable ? ToRawPtr(RuntimeSemanticLabelTable) : SemanticLabelTable.LoadSynchronous(); }
	ELabelType GetLabelType() const { return LabelType; }
	bool GetGloballyUniqueInstanceLabels() const { return bGloballyUniqueInstanceLabels; }
	bool GetInstantaneouslyUniqueInstanceLabels() const { return bInstantaneouslyUniqueInstanceLabels; }
	// Supersede the configured SemanticLabelTable with a table built at runtime. Pass nullptr to fall
	// back to the configured asset — UTempoActorLabeler::Deinitialize does that at world teardown,
	// so a table loaded over the API is scoped to the world it was loaded into rather than to this
	// (rooted, and in the editor long-lived) CDO.
	void SetRuntimeSemanticLabelTable(UDataTable* SemanticLabelTableIn);
	void SetLabelType(ELabelType LabelTypeIn);
	void SetGloballyUniqueInstanceLabels(bool bGloballyUniqueInstanceLabelsIn);
	void SetInstantaneouslyUniqueInstanceLabels(bool bInstantaneouslyUniqueInstanceLabelsIn);
	void SetLabelRowNameOverrides(FName OverridableLabelRowNameIn, FName OverridingLabelRowNameIn);

	// Camera
	TObjectPtr<UMaterialInterface> GetCameraPostProcessMaterialNoDepth() const { return CameraPostProcessMaterialNoDepth.LoadSynchronous(); }
	TObjectPtr<UMaterialInterface> GetCameraPostProcessMaterialWithDepth() const { return CameraPostProcessMaterialWithDepth.LoadSynchronous(); }
	TObjectPtr<UMaterialInterface> GetCameraPostProcessMaterialWithDepthDirect() const { return CameraPostProcessMaterialWithDepthDirect.LoadSynchronous(); }
	bool IsCameraPostProcessMaterialWithDepthDirectNull() const { return CameraPostProcessMaterialWithDepthDirect.IsNull(); }
	TObjectPtr<UMaterialInterface> GetCameraStitchAuxMaterial() const { return CameraStitchAuxMaterial.LoadSynchronous(); }
	TObjectPtr<UMaterialInterface> GetCameraStitchColorFeatherMaterial() const { return CameraStitchColorFeatherMaterial.LoadSynchronous(); }
	TObjectPtr<UMaterialInterface> GetCameraStitchMergeMaterialWithDepth() const { return CameraStitchMergeMaterialWithDepth.LoadSynchronous(); }
	TObjectPtr<UMaterialInterface> GetCameraStitchMergeMaterialNoDepth() const { return CameraStitchMergeMaterialNoDepth.LoadSynchronous(); }
	TObjectPtr<UMaterialInterface> GetCameraProxyTonemapMaterial() const { return CameraProxyTonemapMaterial.LoadSynchronous(); }
	EColorImageEncoding GetColorImageEncoding() const { return ColorImageEncoding; }
	float GetMaxCameraDepth() const { return MaxCameraDepth; }
	float GetSceneCaptureGamma() const { return SceneCaptureGamma; }
	FName GetOverridableLabelRowName() const { return OverridableLabelRowName; }
	FName GetOverridingLabelRowName() const { return OverridingLabelRowName; }
	int32 GetMaxRenderBufferSize() const { return MaxRenderBufferSize; }
	bool GetPipelinedRendering() const { return bPipelinedRendering; }
	void SetPipelinedRendering(bool bPipelinedRenderingIn);
	bool GetLimitGPUFramesInFlight() const { return bLimitGPUFramesInFlight; }
	int32 GetMaxGPUFramesInFlight() const { return MaxGPUFramesInFlight; }
	static constexpr int32 MaxCamerasPerViewFamilyLimit = 16;
	int32 GetMaxCamerasPerViewFamily() const { return MaxCamerasPerViewFamily; }
	void SetMaxCamerasPerViewFamily(int32 MaxCamerasPerViewFamilyIn);
	int32 GetMaxTiledCamerasPerViewFamily() const { return MaxTiledCamerasPerViewFamily; }
	void SetMaxTiledCamerasPerViewFamily(int32 MaxTiledCamerasPerViewFamilyIn);
	double GetMaxGroupedCameraSeparation() const { return MaxGroupedCameraSeparation; }
	void SetMaxGroupedCameraSeparation(double MaxGroupedCameraSeparationIn);
	FTempoSensorsLabelSettingsChanged TempoSensorsLabelSettingsChangedEvent;
	FTempoSensorsLabelOverridesChanged TempoSensorsLabelOverridesChangedEvent;

	// Lidar
	float GetMaxLidarDepth() const { return MaxLidarDepth; }
	TObjectPtr<UMaterialInterface> GetLidarPostProcessMaterial() const { return LidarPostProcessMaterial.LoadSynchronous(); }
	TObjectPtr<UMaterialInterface> GetLidarPostProcessMaterialWithColor() const { return LidarPostProcessMaterialWithColor.LoadSynchronous(); }

	// RayTracingScene Buffer Overrun Workaround
	bool GetRayTracingSceneReadbackBuffersOverrunWorkaroundEnabled() const { return bEnableRayTracingSceneReadbackBuffersOverrunWorkaround; }
	uint32 GetRayTracingSceneMaxReadbackBuffersOverride() const { return RayTracingSceneMaxReadbackBuffersOverride; }

	// RayTracingScene Buffer Release Workaround
	bool GetRayTracingSceneReadbackBuffersReleaseWorkaroundEnabled() const { return bEnableRayTracingSceneReadbackBuffersReleaseWorkaround; }

#if WITH_EDITOR
	virtual void PostEditChangeProperty(FPropertyChangedEvent& PropertyChangedEvent) override;
#endif

private:
	// The data table from which we will load the mapping from Actor classes or static meshes to semantic labels.
	// In Instance label mode we will label all instances of objects that appear in the semantic label table.
	UPROPERTY(EditAnywhere, Config, Category="Labels")
	TSoftObjectPtr<UDataTable> SemanticLabelTable;

	// A label table built at runtime (from JSON, via the API), which supersedes SemanticLabelTable
	// while set. Not Config: a table with no asset behind it has no path to save. Cleared at world
	// teardown, so it cannot silently outlive the session that loaded it.
	UPROPERTY(Transient)
	TObjectPtr<UDataTable> RuntimeSemanticLabelTable;

	// The global label type to use.
	UPROPERTY(EditAnywhere, Config, Category="Labels")
	TEnumAsByte<ELabelType> LabelType = ELabelType::Semantic;

	// Whether to reclaim instance labels for later use when labeled objects are destroyed.
	UPROPERTY(EditAnywhere, Config, Category="Labels", meta=(EditCondition="LabelType != ELabelType::Semantic"))
	bool bGloballyUniqueInstanceLabels = false;

	// Whether to reuse instance labels after exhausting our 251 unique labels.
	UPROPERTY(EditAnywhere, Config, Category="Labels", meta=(EditCondition="LabelType != ELabelType::Semantic"))
	bool bInstantaneouslyUniqueInstanceLabels = false;

	// The post process material that should be used by TempoCamera when not capturing the depth image on the
	// single-tile fast path. Runs after tonemapping.
	UPROPERTY(EditAnywhere, Config, Category="Advanced", meta=( AllowedClasses="/Script/Engine.BlendableInterface", Keywords="PostProcess" ))
	TSoftObjectPtr<UMaterialInterface> CameraPostProcessMaterialNoDepth;

	// The post process material that should be used by TempoCamera on the multi-tile path, whether or not it
	// is capturing the depth image. Must replace the tonemapper: the stitched image is tonemapped later.
	UPROPERTY(EditAnywhere, Config, Category="Advanced", meta=( AllowedClasses="/Script/Engine.BlendableInterface", Keywords="PostProcess" ))
	TSoftObjectPtr<UMaterialInterface> CameraPostProcessMaterialWithDepth;

	// The post process material that should be used by TempoCamera when capturing the depth image on the
	// single-tile fast path. Runs after tonemapping and writes the final render target, so it must pack
	// the color, label and depth itself, in FCameraPixelWithDepth's layout. If unset, a camera with
	// depth on takes the multi-tile path.
	UPROPERTY(EditAnywhere, Config, Category="Advanced", meta=( AllowedClasses="/Script/Engine.BlendableInterface", Keywords="PostProcess" ))
	TSoftObjectPtr<UMaterialInterface> CameraPostProcessMaterialWithDepthDirect;

	// The material used to resolve the per-tile distorted atlas alpha into label+depth bytes in
	// the shared aux render target. Run as a full-screen Canvas pass over the equidistant output.
	// Must have Texture2D parameters "TileRT" (the atlas), "OutputResolveMap" (RGBA fp16 with the
	// two contributing tiles' atlas UVs), and "OutputResolveWeight" (R fp16 with tile-A weight in
	// [0,1]). Picks atlas UV by ownership (Weight >= 0.5 → UV_A else UV_B) — label is integer and
	// depth is bit-packed, neither is safely averageable across a feather band — then point-samples
	// TileRT.a there and unpacks the bit-packed label+depth bytes.
	UPROPERTY(EditAnywhere, Config, Category="Advanced", meta=( AllowedClasses="/Script/Engine.MaterialInterface" ))
	TSoftObjectPtr<UMaterialInterface> CameraStitchAuxMaterial;

	// The material used to resolve the per-tile distorted atlas into the final equidistant HDR output
	// with feathered seams between adjacent tiles. Run as a full-screen Canvas pass that writes to the
	// stitch HDR RT (which the proxy tonemap PPM then reads as scene color). Must have Texture2D
	// parameters "AtlasRT" (the atlas of per-tile distorted outputs), "OutputResolveMap" (RGBA fp16 with
	// channels (AtlasU_A, AtlasV_A, AtlasU_B, AtlasV_B)), and "OutputResolveWeight" (R fp16, weight of
	// tile A in [0,1]). Output color = lerp(sample(AtlasRT, UV_B), sample(AtlasRT, UV_A), Weight).
	UPROPERTY(EditAnywhere, Config, Category="Advanced", meta=( AllowedClasses="/Script/Engine.MaterialInterface" ))
	TSoftObjectPtr<UMaterialInterface> CameraStitchColorFeatherMaterial;

	// Merge material used when depth is enabled. Output RT is PF_A16B16G16R16 (16-bit UNORM per
	// channel, 8 bytes/pixel) matching FCameraPixelWithDepth. Must have Texture2D parameters
	// "ColorRT" (fp16 HDR linear) and "AuxRT" (RGBA8 with label in R and 24-bit depth in GBA).
	// Packs (saturated LDR color bytes, label byte, 24-bit depth bytes) into the 4 UNORM16 channels.
	UPROPERTY(EditAnywhere, Config, Category="Advanced", meta=( AllowedClasses="/Script/Engine.MaterialInterface" ))
	TSoftObjectPtr<UMaterialInterface> CameraStitchMergeMaterialWithDepth;

	// Merge material used when depth is disabled. Output RT is RGBA8 (4 bytes/pixel) matching
	// FCameraPixelNoDepth. Same texture parameters as the WithDepth variant; packs (BGR color
	// bytes, label byte) into the RGBA8 output. AuxRT's G/B/A channels (depth bytes) are ignored.
	UPROPERTY(EditAnywhere, Config, Category="Advanced", meta=( AllowedClasses="/Script/Engine.MaterialInterface" ))
	TSoftObjectPtr<UMaterialInterface> CameraStitchMergeMaterialNoDepth;

	// Post-process material used by UTempoCamera's proxy scene capture. Runs at blendable location
	// "Scene Color Before Bloom" so its output replaces scene color before Bloom/AE/Tonemapper.
	// Must have a Texture2D parameter "HDRColorRT" (Linear Color sampler) bound to the stitched
	// HDR render target; the sampled RGB is written to Emissive Color so the tonemapper operates
	// on the stitched-tile color rather than the (empty) scene render.
	UPROPERTY(EditAnywhere, Config, Category="Advanced", meta=( AllowedClasses="/Script/Engine.BlendableInterface", Keywords="PostProcess" ))
	TSoftObjectPtr<UMaterialInterface> CameraProxyTonemapMaterial;

	// Encoding to use for color images.
	UPROPERTY(EditAnywhere, Config, Category="Camera")
	TEnumAsByte<EColorImageEncoding> ColorImageEncoding = EColorImageEncoding::BGR8;

	// The expected maximum required depth for a camera depth image.
	UPROPERTY(EditAnywhere, Config, Category="Camera")
	float MaxCameraDepth = 100000.0; // 1km

	// Gamma to use for simulated scene captures.
	UPROPERTY(EditAnywhere, Config, Category="Camera")
	float SceneCaptureGamma = 2.2f;

	// The max number of frames per camera to buffer before dropping.
	UPROPERTY(EditAnywhere, Config, Category="Advanced")
	int32 MaxRenderBufferSize = 4;

	// This special row can be overriden by a value passed through the subsurface color.
	UPROPERTY(EditAnywhere, Config, Category="Camera")
	FName OverridableLabelRowName = NAME_None;

	// Anywhere a non-zero subsurface color is found on an object of type OverridableLabelRowName, this label will be used instead.
	UPROPERTY(EditAnywhere, Config, Category="Camera")
	FName OverridingLabelRowName = NAME_None;

	// The expected maximum required depth for a Lidar return.
	UPROPERTY(EditAnywhere, Config, Category="Lidar")
	float MaxLidarDepth = 40000.0; // 400m

	// The lidar PPM used when bColorEnabled is false. Writes scene-color-independent aux channels
	// (normal, label, discretized depth) into a PF_A16B16G16R16 atlas matching FLidarPixel.
	UPROPERTY(EditAnywhere, Config, Category="Advanced", meta=( AllowedClasses="/Script/Engine.BlendableInterface", Keywords="PostProcess" ))
	TSoftObjectPtr<UMaterialInterface> LidarPostProcessMaterial;

	// The lidar PPM used when bColorEnabled is true. Additionally samples scene color and packs
	// the BGR bytes into the wider PF_R32G32B32A32_UINT atlas matching FLidarPixelWithColor.
	UPROPERTY(EditAnywhere, Config, Category="Advanced", meta=( AllowedClasses="/Script/Engine.BlendableInterface", Keywords="PostProcess" ))
	TSoftObjectPtr<UMaterialInterface> LidarPostProcessMaterialWithColor;

	// Whether to enable a hack to work around a buffer overrun bug in FRayTracingScene.
	UPROPERTY(EditAnywhere, Config, Category="Advanced")
	bool bEnableRayTracingSceneReadbackBuffersOverrunWorkaround = true;

	// The size of the FRayTracingScene readback rings (StatsReadback/FeedbackReadback) to use as an
	// override, if enabled. Each ray-tracing scene render advances the ring by one and reuses a slot
	// MaxReadbackBuffers later without checking that the prior copy completed; reusing an in-flight
	// slot trips an assert in FRHIGPUBufferReadback::EnqueueCopy. So this must exceed the number of
	// ray-tracing scene renders in flight: (RT renders per frame) x (GPU frames in flight + margin).
	UPROPERTY(EditAnywhere, Config, Category="Advanced", meta=(EditCondition=bEnableRayTracingSceneReadbackBuffersOverrunWorkaround))
	uint32 RayTracingSceneMaxReadbackBuffersOverride = 128;

	// Whether to enable a hack to stop FRayTracingScene::EndFrame from deleting readback buffers that
	// still have copies in flight. Needed when a sensor renders WITHOUT ray tracing (the depth-only
	// lidar) while something else — the main viewport under r.RayTracing=True plus Lumen hardware ray
	// tracing — builds the ray tracing scene for the same FScene every frame. See
	// UTempoSceneCaptureComponent2D::PinRayTracingSceneUsedThisFrame for the mechanism. Costs some
	// retained render memory: FRayTracingScene stops releasing its pooled buffers on frames where ray
	// tracing genuinely goes unused.
	UPROPERTY(EditAnywhere, Config, Category="Advanced")
	bool bEnableRayTracingSceneReadbackBuffersReleaseWorkaround = true;

	// When true, FixedStep mode allows the game thread to advance without waiting for sensor
	// readback to complete. Sensor images may arrive 1-2 frames late, but throughput increases
	// because the game, render, and readback pipelines run in parallel. Each image's
	// MeasurementHeader carries the correct CaptureTime and SequenceId so clients know which
	// simulation frame the data corresponds to.
	UPROPERTY(EditAnywhere, Config, Category="Advanced")
	bool bPipelinedRendering = false;

	// Render the single-view cameras of one actor, or of actors attached to one (cameras that are each
	// an actor of their own on one vehicle), that sit close together (within
	// MaxGroupedCameraSeparation) as the views of one view family of up to this many cameras, so the scene and family setup (scene update, ray
	// tracing scene, shadow maps, Lumen scene) are done once per family instead of once per camera.
	// 0 (default): every camera renders its own family. A family's views other than the first can
	// differ slightly from the same camera rendered alone: several engine shaders seed per-pixel noise
	// with absolute positions in the scene textures, where every view but the first is offset. Families
	// of exactly two cameras are not formed while Lumen radiosity is hardware ray traced (see
	// UTempoSensorServiceSubsystem's GetMinViewsPerFamily).
	UPROPERTY(EditAnywhere, Config, Category="Advanced", meta=(ClampMin=0, ClampMax=16, UIMin=0, UIMax=16))
	int32 MaxCamerasPerViewFamily = 0;

	// Render the multi-tile cameras (those whose lens is rendered as several perspective tiles) of one
	// actor, or of actors attached to one, that sit close together (within MaxGroupedCameraSeparation)
	// as one view family holding all their tiles, up to this many cameras per family. Each camera's tiles render into its block of a
	// shared atlas, which is copied back to the camera's own tile atlas; its stitch, exposure and the
	// rest of its capture are unchanged. 0 (default): every camera renders its own family. The family's
	// Lumen scene is its first camera's (the one nearest to the others), so the other cameras can
	// differ slightly from the same camera rendered alone where they see surfaces lit from it.
	//
	// This trades GPU memory for throughput. The renderer sizes a family's scene textures (the
	// GBuffer, depth, velocity, and the intermediates of Lumen, temporal upscaling and post-processing)
	// for all of its views together, where cameras rendering one after another reuse one camera's
	// worth, and the family's atlas holds every camera's tiles a second time. So the peak grows with
	// the number of cameras in the largest family, as the per-family work saved does. With more
	// cameras than this on a vehicle they form several families (four cameras at 2: two families of
	// two), which keeps part of the saving at a lower peak. MaxCamerasPerViewFamily trades the same
	// way, for less: its cameras are one view each, at their output resolution.
	UPROPERTY(EditAnywhere, Config, Category="Advanced", meta=(ClampMin=0, ClampMax=16, UIMin=0, UIMax=16))
	int32 MaxTiledCamerasPerViewFamily = 0;

	// Cameras farther apart than this, in centimeters, are not rendered in one view family
	// (MaxCamerasPerViewFamily, MaxTiledCamerasPerViewFamily), even on one vehicle. A family shares one Lumen scene, positioned and
	// updated for its first view (one view origin for families of more than two views), and other
	// per-family state placed from the first view; that is only equivalent to each camera rendering
	// alone when the cameras sit close together, as on one vehicle or rig.
	UPROPERTY(EditAnywhere, Config, Category="Advanced", meta=(ClampMin=0, UIMin=0, Units="cm"))
	double MaxGroupedCameraSeparation = 1000.0;

	// Whether to cap how many render-thread frames the GPU may fall behind. A windowed process gets
	// this cap from the viewport present; one rendering off-screen has no present and so no cap, and
	// the Vulkan RHI recycles uniform-buffer memory and descriptor pools a fixed number of render-thread
	// frames after release with no GPU sync. A GPU more than r.Vulkan.NumFramesToWaitForResourceDelete
	// (2) frames behind then reads recycled memory: VK_ERROR_DEVICE_LOST with a READ_INVALID fault,
	// typically in the camera's stitch merge draw, or a GPU hang. With pipelined rendering nothing on
	// the Tempo side waits either, so the lag grows until the read queues fill. Each render-thread
	// frame writes a GPU fence, and a frame does not end until the fence from MaxGPUFramesInFlight
	// frames earlier has signaled. Costs nothing while the GPU keeps up. The lag is measured and
	// summarized to the log either way (see FTempoGPUFrameThrottle).
	UPROPERTY(EditAnywhere, Config, Category="Advanced")
	bool bLimitGPUFramesInFlight = true;

	// The most render-thread frames of GPU work that may be outstanding when a frame ends. Must stay
	// below r.Vulkan.NumFramesToWaitForResourceDelete (2 by default); the module warns whenever the
	// two are out of step. 1 is what a viewport present enforces: the game thread, the render thread
	// and the GPU still overlap by a frame each, so pipelined rendering keeps its parallelism, and
	// when every frame captures the bound costs nothing. It costs throughput only when cheap frames
	// sit between two captures, since the GPU idles through them. A project in that regime may raise
	// the bound above its cheap-frame count, but must raise the console variable with it, and that
	// variable holds every freed GPU resource for the delay: its VRAM cost is the delay times the
	// memory freed per frame, which can be large.
	UPROPERTY(EditAnywhere, Config, Category="Advanced", meta=(EditCondition=bLimitGPUFramesInFlight, ClampMin=1, ClampMax=64, UIMin=1, UIMax=64))
	int32 MaxGPUFramesInFlight = 1;
};
