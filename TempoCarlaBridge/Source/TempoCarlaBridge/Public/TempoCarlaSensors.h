// Copyright Tempo Simulation, LLC. All Rights Reserved

#pragma once

#include "CoreMinimal.h"
#include "Misc/ScopeLock.h"

#include "TempoCarlaMacros.h"

#include "Carla/Sensor/DepthCamera.h"
#include "Carla/Sensor/DepthCamera_WideAngleLens.h"
#include "Carla/Sensor/RayCastLidar.h"
#include "Carla/Sensor/SceneCaptureCamera.h"
#include "Carla/Sensor/SceneCaptureCamera_WideAngleLens.h"
#include "Carla/Sensor/SemanticSegmentationCamera.h"
#include "Carla/Sensor/SemanticSegmentationCamera_WideAngleLens.h"

#include "TempoCarlaSensors.generated.h"

class UTempoCarlaCameraComponent;
class UTempoCarlaLidarComponent;

// Passes a sensor what it asked for while it is in play. A camera's answers can come from another
// sensor's camera (see UTempoCarlaBridgeSubsystem::GetCameraToShare), which does not wait for them when
// this sensor ends play, on any thread.
class FTempoCarlaReceiver
{
public:
	template <typename FunctionType>
	void Receive(FunctionType&& Function)
	{
		FScopeLock Lock(&Mutex);
		if (bOpen)
		{
			Function();
		}
	}

	// Waits for one being received.
	void Close()
	{
		FScopeLock Lock(&Mutex);
		bOpen = false;
	}

private:
	FCriticalSection Mutex;
	bool bOpen = true;
};

namespace TempoCarlaBridge
{
	class FLidarBeamTables;
}

// CARLA's sensors with Tempo's doing the work. Each derives from the sensor it stands in for: CARLA
// tells a client how to read a message by the sensor's C++ class, from a list fixed when CARLA is
// compiled, and these send as the class they derive from. So a client gets the same type of data, from
// a sensor with the same attributes.

// sensor.camera.tempo_rgb
UCLASS()
class TEMPOCARLABRIDGE_API ATempoCarlaCamera : public ASceneCaptureCamera
{
	GENERATED_BODY()

public:
	ATempoCarlaCamera(const FObjectInitializer& ObjectInitializer);

	virtual void Set(const FActorDescription& ActorDescription) override;

protected:
	virtual void BeginPlay() override;
	virtual void EndPlay(const EEndPlayReason::Type EndPlayReason) override;
	virtual void PostPhysTick(UWorld* World, ELevelTick TickType, float DeltaSeconds) override;

	UPROPERTY(VisibleAnywhere, Category="Tempo")
	TObjectPtr<UTempoCarlaCameraComponent> TempoCamera;

	TSharedRef<FTempoCarlaReceiver> Receiver = MakeShared<FTempoCarlaReceiver>();
};

// sensor.camera.tempo_depth
UCLASS()
class TEMPOCARLABRIDGE_API ATempoCarlaDepthCamera : public ADepthCamera
{
	GENERATED_BODY()

public:
	ATempoCarlaDepthCamera(const FObjectInitializer& ObjectInitializer);

	virtual void Set(const FActorDescription& ActorDescription) override;

protected:
	virtual void BeginPlay() override;
	virtual void EndPlay(const EEndPlayReason::Type EndPlayReason) override;
	virtual void PostPhysTick(UWorld* World, ELevelTick TickType, float DeltaSeconds) override;

	UPROPERTY(VisibleAnywhere, Category="Tempo")
	TObjectPtr<UTempoCarlaCameraComponent> TempoCamera;

	TSharedRef<FTempoCarlaReceiver> Receiver = MakeShared<FTempoCarlaReceiver>();

	// The encoded image, kept to avoid allocating one each tick. Only touched inside Receiver->Receive.
	TArray<FColor> Pixels;
};

// sensor.camera.tempo_semantic_segmentation
UCLASS()
class TEMPOCARLABRIDGE_API ATempoCarlaSemanticSegmentationCamera : public ASemanticSegmentationCamera
{
	GENERATED_BODY()

public:
	ATempoCarlaSemanticSegmentationCamera(const FObjectInitializer& ObjectInitializer);

	virtual void Set(const FActorDescription& ActorDescription) override;

protected:
	virtual void BeginPlay() override;
	virtual void EndPlay(const EEndPlayReason::Type EndPlayReason) override;
	virtual void PostPhysTick(UWorld* World, ELevelTick TickType, float DeltaSeconds) override;

	UPROPERTY(VisibleAnywhere, Category="Tempo")
	TObjectPtr<UTempoCarlaCameraComponent> TempoCamera;

	TSharedRef<FTempoCarlaReceiver> Receiver = MakeShared<FTempoCarlaReceiver>();

	// The encoded image, kept to avoid allocating one each tick. Only touched inside Receiver->Receive.
	TArray<FColor> Pixels;
};

// sensor.camera.tempo_rgb_fisheye
UCLASS()
class TEMPOCARLABRIDGE_API ATempoCarlaFisheyeCamera : public ASceneCaptureCamera_WideAngleLens
{
	GENERATED_BODY()

public:
	ATempoCarlaFisheyeCamera(const FObjectInitializer& ObjectInitializer);

	virtual void Set(const FActorDescription& ActorDescription) override;

protected:
	virtual void BeginPlay() override;
	virtual void EndPlay(const EEndPlayReason::Type EndPlayReason) override;
	virtual void PostPhysTick(UWorld* World, ELevelTick TickType, float DeltaSeconds) override;

	UPROPERTY(VisibleAnywhere, Category="Tempo")
	TObjectPtr<UTempoCarlaCameraComponent> TempoCamera;

	// Whether its lens is one that Tempo has. If not, CARLA renders it, as if this were CARLA's sensor.
	bool bTempoRenders = false;

	TSharedRef<FTempoCarlaReceiver> Receiver = MakeShared<FTempoCarlaReceiver>();
};

// sensor.camera.tempo_depth_fisheye
UCLASS()
class TEMPOCARLABRIDGE_API ATempoCarlaFisheyeDepthCamera : public ADepthCamera_WideAngleLens
{
	GENERATED_BODY()

public:
	ATempoCarlaFisheyeDepthCamera(const FObjectInitializer& ObjectInitializer);

	virtual void Set(const FActorDescription& ActorDescription) override;

protected:
	virtual void BeginPlay() override;
	virtual void EndPlay(const EEndPlayReason::Type EndPlayReason) override;
	virtual void PostPhysTick(UWorld* World, ELevelTick TickType, float DeltaSeconds) override;

	UPROPERTY(VisibleAnywhere, Category="Tempo")
	TObjectPtr<UTempoCarlaCameraComponent> TempoCamera;

	// Whether its lens is one that Tempo has. If not, CARLA renders it, as if this were CARLA's sensor.
	bool bTempoRenders = false;

	TSharedRef<FTempoCarlaReceiver> Receiver = MakeShared<FTempoCarlaReceiver>();

	// The encoded image, kept to avoid allocating one each tick. Only touched inside Receiver->Receive.
	TArray<FColor> Pixels;
};

// sensor.camera.tempo_semantic_segmentation_fisheye
UCLASS()
class TEMPOCARLABRIDGE_API ATempoCarlaFisheyeSemanticSegmentationCamera : public ASemanticSegmentationCamera_WideAngleLens
{
	GENERATED_BODY()

public:
	ATempoCarlaFisheyeSemanticSegmentationCamera(const FObjectInitializer& ObjectInitializer);

	virtual void Set(const FActorDescription& ActorDescription) override;

protected:
	virtual void BeginPlay() override;
	virtual void EndPlay(const EEndPlayReason::Type EndPlayReason) override;
	virtual void PostPhysTick(UWorld* World, ELevelTick TickType, float DeltaSeconds) override;

	UPROPERTY(VisibleAnywhere, Category="Tempo")
	TObjectPtr<UTempoCarlaCameraComponent> TempoCamera;

	// Whether its lens is one that Tempo has. If not, CARLA renders it, as if this were CARLA's sensor.
	bool bTempoRenders = false;

	TSharedRef<FTempoCarlaReceiver> Receiver = MakeShared<FTempoCarlaReceiver>();

	// The encoded image, kept to avoid allocating one each tick. Only touched inside Receiver->Receive.
	TArray<FColor> Pixels;
};

// sensor.lidar.tempo
UCLASS()
class TEMPOCARLABRIDGE_API ATempoCarlaLidar : public ARayCastLidar
{
	GENERATED_BODY()

public:
	ATempoCarlaLidar(const FObjectInitializer& ObjectInitializer);

	virtual void Set(const FActorDescription& ActorDescription) override;
	virtual void Set(const FLidarDescription& LidarDescription) override;

	// CARLA calls these for each tick of the sensor: SimulateLidar on a worker thread, then SendData on
	// the game thread, or SkipSimulation alone when no one is listening. There is nothing to trace, and
	// SendData requests the scan, which is sent once it has rendered.
	virtual void SimulateLidar(const float DeltaTime, bool bLockPhysics = true) override {}
	virtual void SendData(const float DeltaTime) override;
	virtual void SkipSimulation(const float DeltaTime) override;

protected:
	// Degrees into the horizontal field of view.
	double SweepStart = 0.0;

	TSharedPtr<TempoCarlaBridge::FLidarBeamTables> BeamTables;

	UPROPERTY(VisibleAnywhere, Category="Tempo")
	TObjectPtr<UTempoCarlaLidarComponent> TempoLidar;
};
