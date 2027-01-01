// Copyright Tempo Simulation, LLC. All Rights Reserved

#pragma once

#include "TempoServiceProvider.h"
#include "TempoServer.h"
#include "TempoSubsystems.h"

#include "CoreMinimal.h"

#include <atomic>

#include "TempoSensorServiceSubsystem.generated.h"

class FSceneInterface;
class FSceneViewStateInterface;
class ITempoSensorInterface;
class UTempoCamera;
class UTextureRenderTarget2D;
struct FTempoCameraPreparedCapture;

namespace TempoCore
{
	class Empty;
}

namespace TempoSensors
{
	class AvailableSensorsResponse;
	class ColorImageRequest;
	class DepthImageRequest;
	class LabelImageRequest;
	class BoundingBoxesRequest;
	class ColorImage;
	class DepthImage;
	class LabelImage;
	class BoundingBoxes;
	class LidarScanRequest;
	class LidarScanSegment;
	class VideoRequest;
	class VideoFrame;
	class SetPipelinedRenderingEnabledRequest;
	class SetMaxCamerasPerViewFamilyRequest;
	class SetMaxTiledCamerasPerViewFamilyRequest;
	class SetMaxGroupedCameraSeparationRequest;
}

UCLASS()
class TEMPOSENSORS_API UTempoSensorServiceSubsystem : public UTempoGameWorldSubsystem, public ITempoServiceProvider
{
	GENERATED_BODY()

public:
	virtual void RegisterServices(FTempoServer& Server) override;

	virtual void Initialize(FSubsystemCollectionBase& Collection) override;

	virtual void Deinitialize() override;

	virtual void OnWorldTickStart(UWorld* World, ELevelTick TickType, float DeltaSeconds);

	virtual void OnWorldTickEnd(UWorld* World, ELevelTick TickType, float DeltaSeconds);

	// Render thread, at the end of the frame: read back every sensor whose render fence has signalled.
	// Does nothing while a garbage collection runs, and never waits for one.
	static void PollReadbacks_RenderThread(TWeakObjectPtr<const UTempoSensorServiceSubsystem> WeakThis);

	void ForEachActiveSensor(const TFunction<void(class ITempoSensorInterface*)>& Callback) const;

	// What cameras must share to render in one view family: the actor at the top of the attachments
	// their owner hangs from, or the owner itself when it is attached to nothing. So the cameras of one
	// actor group, and so do cameras that are each an actor of their own attached to one vehicle.
	static const AActor* GetGroupRoot(const AActor* Owner);

	void GetAvailableSensors(const TempoCore::Empty& Request, const TResponseDelegate<TempoSensors::AvailableSensorsResponse>& ResponseContinuation) const;

	void StreamColorImages(const TempoSensors::ColorImageRequest& Request, const TResponseDelegate<TempoSensors::ColorImage>& ResponseContinuation) const;

	void StreamDepthImages(const TempoSensors::DepthImageRequest& Request, const TResponseDelegate<TempoSensors::DepthImage>& ResponseContinuation) const;

	void StreamLabelImages(const TempoSensors::LabelImageRequest& Request, const TResponseDelegate<TempoSensors::LabelImage>& ResponseContinuation) const;

	void StreamBoundingBoxes(const TempoSensors::BoundingBoxesRequest& Request, const TResponseDelegate<TempoSensors::BoundingBoxes>& ResponseContinuation) const;

	void StreamLidarScans(const TempoSensors::LidarScanRequest& Request, const TResponseDelegate<TempoSensors::LidarScanSegment>& ResponseContinuation) const;

	void StreamVideo(const TempoSensors::VideoRequest& Request, const TResponseDelegate<TempoSensors::VideoFrame>& ResponseContinuation) const;

	void SetPipelinedRenderingEnabled(const TempoSensors::SetPipelinedRenderingEnabledRequest& Request, const TResponseDelegate<TempoCore::Empty>& ResponseContinuation) const;

	void SetMaxCamerasPerViewFamily(const TempoSensors::SetMaxCamerasPerViewFamilyRequest& Request, const TResponseDelegate<TempoCore::Empty>& ResponseContinuation) const;

	void SetMaxTiledCamerasPerViewFamily(const TempoSensors::SetMaxTiledCamerasPerViewFamilyRequest& Request, const TResponseDelegate<TempoCore::Empty>& ResponseContinuation) const;

	void SetMaxGroupedCameraSeparation(const TempoSensors::SetMaxGroupedCameraSeparationRequest& Request, const TResponseDelegate<TempoCore::Empty>& ResponseContinuation) const;

	// Waits for every capture taken so far, reads it back and answers the requests waiting for it,
	// before returning. For a caller that needs a frame's measurements within that frame: call it from
	// OnCapturesSubmitted, having had the sensors capture in this tick. It holds the game thread for as
	// long as the GPU takes to render them.
	void FlushMeasurements();

	// Broadcast at the end of a world tick, once the tick's captures have been submitted to render.
	DECLARE_MULTICAST_DELEGATE(FOnCapturesSubmitted);
	FOnCapturesSubmitted OnCapturesSubmitted;

protected:
	// The component classes that implement ITempoSensorInterface themselves; the sensors are the
	// instances of these and of the classes derived from them. ForEachActiveSensor runs several times a
	// frame, and a large level has tens of thousands of components that are not sensors. Native classes,
	// so never collected; found once per world, so a sensor class in a module loaded later is only seen
	// by the next world.
	TArray<const UClass*> SensorClasses;

	void OnRenderFrameCompleted() const;

	// Renders the captures the sensors asked for during this tick.
	void SubmitCaptures(UWorld* World);

	// Sends every measurement whose readback has completed, waiting for the decode tasks.
	void SendCompletedMeasurements();

	// Decode tasks launched between frames, at most one per sensor, responding from worker threads
	// while the game thread goes on serving the client. The frame's send and shutdown wait for them.
	TArray<TPair<TWeakObjectPtr<UActorComponent>, TFuture<void>>> DecodesInFlight;
	void WaitForDecodesInFlight();

	// Polled between the steps a client advances between frames; see ATempoWorldSettings::OnBetweenFramesPoll.
	void OnBetweenFramesPoll(UWorld* World);

	// Queues a render command that reads back every sensor whose render fence has signalled. Non-blocking.
	void EnqueueReadbackPoll(TConstArrayView<class ITempoSensorInterface*> Sensors);

	// Readback polls queued on the render thread and not yet run, so OnBetweenFramesPoll (which runs far
	// more often than the render thread drains) never queues one behind another.
	TSharedRef<std::atomic<int32>> ReadbackPollsQueued = MakeShared<std::atomic<int32>>(0);

	FDelegateHandle BetweenFramesPollHandle;
	FDelegateHandle EndFrameRTHandle;

	// The active sensors, gathered once per engine frame: OnBetweenFramesPoll runs every millisecond or
	// so, too often for ForEachActiveSensor's search. The set can change between steps (spawn
	// and destroy RPCs run there), but a sensor spawned there has nothing to read back until a frame
	// ticks, and the weak pointers drop one that is destroyed.
	TArray<TWeakObjectPtr<UActorComponent>> BetweenFramesSensors;
	uint64 BetweenFramesSensorsFrame = MAX_uint64;

	template <typename RequestType, typename ResponseType>
	void RequestImages(const RequestType& Request, const TResponseDelegate<ResponseType>& ResponseContinuation) const;

	// Renders the fast-path cameras with one group root that sit within MaxSeparation of each other
	// (UTempoSensorsSettings::MaxGroupedCameraSeparation) as the views of shared view families of up
	// to MaxViews views (UTempoSensorsSettings::MaxCamerasPerViewFamily), each view copied back to
	// its camera's target, and its multi-tile cameras that sit as close together as families of up to
	// MaxTiledCameras cameras' tiles (MaxTiledCamerasPerViewFamily), each camera's tile atlas copied
	// back; every other capture renders as it always has.
	void RenderCapturesGrouped(FSceneInterface* Scene, TConstArrayView<ITempoSensorInterface*> Sensors, int32 MaxViews, int32 MaxTiledCameras, double MaxSeparation);
	// Renders the cameras as one family, or each alone when fewer than MinViews of them can share one.
	void RenderFamily(FSceneInterface* Scene, int32 GroupId, TConstArrayView<UTempoCamera*> Cameras, int32 MinViews, double MaxSeparation);
	// As RenderFamily, for multi-tile cameras: at least two of them, with enough views between them.
	void RenderTiledFamily(FSceneInterface* Scene, int32 GroupId, TConstArrayView<UTempoCamera*> Cameras, double MaxSeparation);
	UTextureRenderTarget2D* GetGroupAtlas(int32 GroupId, const UTextureRenderTarget2D* Like, const FIntPoint& Size);
	// Makes Camera's views trace Owner's Lumen scene (nullptr: their own).
	void SetLumenSceneOwner(UTempoCamera* Camera, FSceneViewStateInterface* Owner);
	void ResetLumenSceneOwners();
	// The view state whose Lumen scene the group's cameras trace, or nullptr while it has none: it
	// gets one when it first renders a family.
	FSceneViewStateInterface* GetGroupLumenOwner(int32 GroupId);
	void ResetCameraGroups();
	// Drops the slots of destroyed cameras and the groups left with none.
	void PruneCameraGroups();
	void ReleaseGroupSlot(UTempoCamera* Camera);
	// The slots of those of Cameras that have one, a bit each.
	uint32 GetSlotMask(TConstArrayView<UTempoCamera*> Cameras) const;
	// Logs what became of a group's cameras in a frame (a family, or none and why), the first time
	// the group comes to that outcome with those cameras (SlotMask) and that Detail.
	void LogGroupOutcome(int32 GroupId, uint8 Outcome, uint32 Detail, uint32 SlotMask, TFunctionRef<FString()> Describe);
	// The group's cameras, in slot order.
	TArray<UTempoCamera*> GetGroupCameras(int32 GroupId) const;

	struct FCameraGroup
	{
		// Its cameras' GetGroupRoot.
		TWeakObjectPtr<const AActor> Root;
		TWeakObjectPtr<UTempoCamera> First;
		TWeakObjectPtr<UTempoCamera> LumenOwner;
		// One bit per slot a camera holds.
		uint32 UsedSlots = 0;
		// A group of multi-tile cameras.
		bool bTiled = false;
		// See LogGroupOutcome.
		TSet<uint64> LoggedOutcomes;
	};
	// By group id. Ids are not reused, so a group's atlas is never taken for another's.
	TMap<int32, FCameraGroup> Groups;
	int32 NextGroupId = 0;

	struct FGroupSlot
	{
		int32 Group = INDEX_NONE;
		int32 Slot = 0;
	};
	TMap<TWeakObjectPtr<UTempoCamera>, FGroupSlot> GroupSlots;
	// The cameras a line was logged for saying why they are in no group.
	TSet<TWeakObjectPtr<UTempoCamera>> LoggedUngroupedCameras;
	int32 LastMaxViews = -1;
	int32 LastMaxTiledCameras = -1;
	double LastMaxSeparation = -1.0;

	UPROPERTY(Transient)
	TMap<int32, TObjectPtr<UTextureRenderTarget2D>> GroupAtlases;

	// The cameras whose views trace another view state's Lumen scene (see
	// TempoMultiViewCapture::SetLumenSceneOwner), with the view keys of that view state and of the
	// camera's own view states the redirect was set on.
	struct FLumenRedirect
	{
		uint32 OwnerKey = 0;
		TArray<uint32, TInlineAllocator<1>> ViewStateKeys;
	};
	TMap<TWeakObjectPtr<UTempoCamera>, FLumenRedirect> LumenSceneOwners;
};
