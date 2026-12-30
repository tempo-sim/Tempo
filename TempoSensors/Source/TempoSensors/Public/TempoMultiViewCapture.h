// Copyright Tempo Simulation, LLC. All Rights Reserved

#pragma once

#include "CoreMinimal.h"
#include "Engine/Scene.h"
#include "Math/IntRect.h"
#include "Math/Matrix.h"
#include "Math/Vector.h"
#include "RenderGraphFwd.h"
#include "SceneTypes.h"
#include "TempoLidarParticipatingMedia.h"

class FScene;
class FSceneInterface;
class ISceneRenderBuilder;
class IConsoleVariable;
class FSceneUniformBuffer;
class FSceneView;
class FSceneViewStateInterface;
class USceneCaptureComponent2D;
class UTextureRenderTarget2D;

// Consolidates N views into one FSceneViewFamily rendered by a single FSceneRenderer into an atlas
// render target. Each view gets its own ViewRect inside the atlas; each view contributes its own
// FSceneViewState (TAA/AE history) and post-process settings. Owner-level context (show flags,
// hide/show lists, view owner, LOD, ray-tracing) is taken from the PrimaryComponent passed to
// RenderTiles — tiles no longer need to be USceneCaptureComponent2D instances.
namespace TempoMultiViewCapture
{
	struct FViewSetup
	{
		// Per-view scene view state (TAA history). Must be valid per view so that tiles don't share
		// history.
		FSceneViewStateInterface* ViewState = nullptr;

		// The view state whose eye adaptation (exposure buffer, PreExposure, histogram history) the
		// view uses. Null uses the first view's, so the tiles of one camera share one exposure. Views
		// of different cameras rendered in one family pass their own camera's state, so each keeps
		// its own exposure.
		FSceneViewStateInterface* ExposureViewState = nullptr;

		// The component the view's own capture settings come from: view owner, hidden and show-only
		// lists, view distance, LOD factor, ray tracing flag, lighting channels, clip plane and
		// skylight scale. Null uses the family's primary component.
		USceneCaptureComponent2D* OwnerComponent = nullptr;

		// Per-view post-process settings (holds the distortion PPM blendable + AE bias).
		// Pointer aliases a caller-owned FPostProcessSettings; must outlive the RenderTiles call.
		const FPostProcessSettings* PostProcessSettings = nullptr;
		float PostProcessBlendWeight = 1.0f;

		// One-shot per-view camera-cut flag. Consumed by the helper; caller is responsible for
		// clearing/setting on each call.
		bool bCameraCut = false;

		// World-space view origin (usually the camera rig position; all tiles share it).
		FVector ViewLocation = FVector::ZeroVector;

		// View rotation matrix in Unreal's capture convention — i.e. the same matrix
		// FScene::UpdateSceneCaptureContents would compute from a component's transform
		// (caller is responsible for applying the x=z,y=x,z=y axis swap).
		FMatrix ViewRotationMatrix = FMatrix::Identity;

		// Perspective projection matrix matching the tile's render size + FOV + near-clip.
		FMatrix ProjectionMatrix = FMatrix::Identity;

		// Destination rect inside the atlas (AtlasRT). One view renders into this rect.
		FIntRect ViewRect = FIntRect();

		// Tile perspective FOV, stored for post-process depth-correction.
		float FOV = 90.0f;
	};

	// Build one FSceneViewFamily containing all views, create one FSceneRenderer via
	// ISceneRenderBuilder, and Execute it. Synchronously enqueues the render commands before
	// returning; subsequent render commands run after the family render on the render thread.
	//
	// PrimaryComponent supplies family-wide settings: ShowFlags, view extensions, hide/show lists,
	// view owner, LOD, ray-tracing flag, clip plane, lighting channels. CaptureSource is passed
	// explicitly because the primary's own capture may use a different source than the atlas.
	//
	// ResolutionFraction is the GlobalResolutionFraction handed to the family's
	// FLegacyScreenPercentageDriver. 1.0 = no upscaling (each tile rasterizes at its full
	// ViewRect). <1.0 rasterizes at fraction*ViewRect and upsamples to ViewRect — TSR/TAAU when
	// the tile's AA method is TSR/TemporalAA (FSceneView constructor auto-promotes
	// PrimaryScreenPercentageMethod to TemporalUpscale in that case), spatial otherwise.
	TEMPOSENSORS_API void RenderTiles(
		FSceneInterface* Scene,
		USceneCaptureComponent2D* PrimaryComponent,
		UTextureRenderTarget2D* AtlasRT,
		TArrayView<const FViewSetup> Views,
		ESceneCaptureSource CaptureSource,
		float ResolutionFraction = 1.0f);

	// A rect of the atlas copied to another render target of the same format once the family has
	// rendered, inside the same render graph.
	struct FAtlasRectCopy
	{
		FIntRect SourceRect;
		UTextureRenderTarget2D* Destination = nullptr;
	};

	// RenderTiles without executing: the family's renderer is added to Builder, so it renders when
	// the caller executes the builder, in order with whatever else the builder holds, and shares the
	// scene update with the other renderers there. Copies, if any, run right after the render.
	// Returns false if nothing was added.
	TEMPOSENSORS_API bool AddTilesRenderer(
		ISceneRenderBuilder& Builder,
		FSceneInterface* Scene,
		USceneCaptureComponent2D* PrimaryComponent,
		UTextureRenderTarget2D* AtlasRT,
		TArrayView<const FViewSetup> Views,
		ESceneCaptureSource CaptureSource,
		float ResolutionFraction = 1.0f,
		TArrayView<const FAtlasRectCopy> Copies = {});

	// Where a capture's render work goes. Without a builder, straight to the render thread as the
	// capture issues it: each family renders through its own builder, executed at once, and every
	// command runs immediately. With one, the families are added to the builder and the commands
	// become builder commands, run in order with its renders when the caller executes it: the
	// render thread sees the same sequence, and the builder's renders share one scene update.
	class TEMPOSENSORS_API FCaptureSink
	{
	public:
		FCaptureSink() = default;
		explicit FCaptureSink(ISceneRenderBuilder* InBuilder) : Builder(InBuilder) {}

		ISceneRenderBuilder* GetBuilder() const { return Builder; }

		// Game thread work that enqueues render commands (canvas draws, staging copies, ...).
		void Command(TUniqueFunction<void()>&& Function);

		// RenderTiles, or AddTilesRenderer into the builder.
		void RenderTiles(
			FSceneInterface* Scene,
			USceneCaptureComponent2D* PrimaryComponent,
			UTextureRenderTarget2D* AtlasRT,
			TArrayView<const FViewSetup> Views,
			ESceneCaptureSource CaptureSource,
			float ResolutionFraction = 1.0f,
			TArrayView<const FAtlasRectCopy> Copies = {});

	private:
		ISceneRenderBuilder* Builder = nullptr;
	};

	// Render thread. The scene velocity and resolved depth textures a view is being rendered into,
	// and the rect it occupies in them, for view extension hooks whose scene texture uniform buffer
	// doesn't yet expose what they need (the base pass hook's lacks velocity). Reaches into the
	// renderer's FViewFamilyInfo, hence lives here with the other engine-private mirrors. Returns
	// false if the family has no initialized scene textures or either texture is missing.
	TEMPOSENSORS_API bool GetRenderedViewSceneTextures(const FSceneView& View, FRDGTextureRef& OutVelocity, FRDGTextureRef& OutSceneDepth, FIntRect& OutViewRect);

	// Render thread. The inputs the lidar's participating media passes need from a view being
	// rendered: its rect and the family's resolved scene depth, and the fog the camera's fog pass
	// would compose for it, read from the renderer's per-view fog constants and resources (the
	// exponential height fog parameters with the id and albedo of the fog they come from, the
	// volumetric fog froxel grid if one was rendered, and the local fog volume data if local fog
	// volumes are composed analytically). Returns false if
	// the family has no scene textures. Leaves Sensor untouched.
	TEMPOSENSORS_API bool GetViewParticipatingMediaInputs(const FSceneView& View, FTempoLidarMediaPassInputs& OutInputs);

	// Render thread. The translucent mesh batches visible in a view being rendered, dynamic (particle
	// systems and the like) and static, as the renderer gathered them for its own translucency pass,
	// plus the render scene and the scene uniforms a mesh pass over them needs. Batches whose
	// materials are not translucent are filtered by the pass; only the cheap relevance flags are
	// checked here. Returns false if the view has no render scene.
	TEMPOSENSORS_API bool GetViewTranslucentBatches(const FSceneView& View, TArray<FTempoLidarMediaTranslucentBatch>& OutBatches, const FScene*& OutScene, FSceneUniformBuffer*& OutSceneUniforms);

	// What the engine's screen to view space constant (View.ScreenToViewSpace) is missing for an
	// off-axis projection: the view space position, at unit depth, of the projection's center. Zero for
	// a symmetric projection. The engine builds that constant from the projection's scale alone, but the
	// shaders that rebuild view space positions from it (ScreenToViewPos in Common.ush: Lumen's short
	// range AO and GTAO/SSAO) measure them from the optical axis, so on an off-axis tile they see the
	// whole surface leaning, by the angle between the axis and the tile's center.
	//
	// Exact for an upright projection. A skewed one (M[1][0]) also needs a term that grows with height,
	// which the constant can't carry, so there this is right at the center and off toward the top and
	// bottom by the skew.
	TEMPOSENSORS_API FVector2f GetScreenToViewSpaceOffset(const FMatrix& ProjectionMatrix);

	// Whether the scene's depth pass can draw every opaque and masked primitive. False when it draws only
	// occluders. With the engine's default, r.VelocityOutputPass=0, it leaves moving primitives to the
	// velocity pass, which a capture that stops after the depth pass never reaches, unless the view's
	// settings went through KeepMovingPrimitivesInDepthPass. Such a capture misses two things whatever this
	// says: Single Layer Water, whose depth the engine draws to a texture it then doesn't capture, and
	// groom strands, which reach the scene depth only when hair is composed.
	TEMPOSENSORS_API bool CanDepthPassBeComplete(const FSceneInterface* Scene);

	// Game thread. Makes the SCS_SceneDepth captures issued while it lives stop after the depth pass, by
	// turning r.SceneCapture.DepthPrepassOptimization on for them alone. The variable is applied on the
	// render thread in order with the render commands, so no other scene depth capture renders with it. One
	// the project turned on itself is left on.
	//
	// The renderer's constructor also reads it, on the game thread and so before it applies, to turn off
	// occlusion queries. A caller must set the DisableOcclusionQueries show flag for its captures itself.
	class TEMPOSENSORS_API FScopedStopAfterDepthPass
	{
	public:
		explicit FScopedStopAfterDepthPass(bool bEnable);
		~FScopedStopAfterDepthPass();

		FScopedStopAfterDepthPass(const FScopedStopAfterDepthPass&) = delete;
		FScopedStopAfterDepthPass& operator=(const FScopedStopAfterDepthPass&) = delete;

	private:
		IConsoleVariable* Optimization = nullptr;
	};

	// Makes a view with these settings have no primitive with a velocity of its own, so the depth pass draws
	// the moving ones too. Only for a view whose velocities nothing reads.
	TEMPOSENSORS_API void KeepMovingPrimitivesInDepthPass(FPostProcessSettings& Settings);

	// Render thread, after visibility and before the base pass. Marks a view being rendered as
	// having no custom depth primitives, so the renderer skips the view's custom depth pass and
	// binds its cleared fallback wherever the custom depth or stencil is sampled.
	TEMPOSENSORS_API void SkipCustomDepthPass(FSceneView& View);

	// Game thread. Makes ViewState's views use Owner's Lumen scene (surface cache, cards) instead of their
	// own, or their own again with a null Owner; ordered with the render commands that follow. A family's
	// Lumen scene update runs on its first view's scene only, while each view traces the scene its own
	// state resolves to, so the views of one family must all resolve to the first view's.
	TEMPOSENSORS_API void SetLumenSceneOwner(FSceneViewStateInterface* ViewState, FSceneViewStateInterface* Owner);

	// Game thread. Rescales the volumetric fog history blend for the renders issued while it lives.
	//
	// The engine blends each render's fog grid with the previous render's by a fixed weight
	// (r.VolumetricFog.HistoryWeight, 0.9 by default), which assumes a render every scene tick: the
	// history then decays over about ten ticks. A view that renders every N ticks blends once per N
	// ticks and so takes N times longer, in scene time, to converge; moving media trail behind their
	// emitters and a sensor reads a grid up to seconds old. Raising the weight to the Nth power gives
	// one blend the decay of N per-tick blends, so the grid converges per tick of scene time whatever
	// the view's rate, the same correction the motion vector rewarp applies to velocities.
	//
	// The variable is render-thread safe, so its changes are applied on the render thread in order
	// with the render commands enqueued between them: only the renders issued inside the scope see
	// the rescaled weight. Its set-by priority is kept, so scalability settings still own it; a
	// variable nothing has set yet is written at scalability priority, since the console manager
	// refuses to replace a constructor value implicitly. A factor of one or less, or a weight of
	// zero, changes nothing.
	class TEMPOSENSORS_API FScopedVolumetricFogHistoryRescale
	{
	public:
		explicit FScopedVolumetricFogHistoryRescale(float TicksSinceLastRender);
		// Scoped to the commands added to Builder while it lives instead: the weight is set and
		// restored by builder commands around them.
		FScopedVolumetricFogHistoryRescale(float TicksSinceLastRender, ISceneRenderBuilder* Builder);
		~FScopedVolumetricFogHistoryRescale();

		FScopedVolumetricFogHistoryRescale(const FScopedVolumetricFogHistoryRescale&) = delete;
		FScopedVolumetricFogHistoryRescale& operator=(const FScopedVolumetricFogHistoryRescale&) = delete;

	private:
		IConsoleVariable* HistoryWeight = nullptr;
		float OriginalWeight = 0.0f;
		ISceneRenderBuilder* Builder = nullptr;
		TSharedPtr<float> BuilderOriginalWeight;
	};
}
