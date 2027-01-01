// Copyright Tempo Simulation, LLC. All Rights Reserved

#pragma once

#include "TempoSubsystems.h"

#include "CoreMinimal.h"
#include "Containers/StaticArray.h"

#include "TempoCarlaBridgeSubsystem.generated.h"

class ASceneCaptureSensor;
class ASensor;
class ATempoCarlaSensorFactory;
class UTempoCarlaCameraComponent;

// Registers Tempo's sensors with CARLA, has them answer within the tick when CARLA is synchronous, and
// lets cameras that see the same thing share a render.
UCLASS()
class TEMPOCARLABRIDGE_API UTempoCarlaBridgeSubsystem : public UTempoGameWorldSubsystem
{
	GENERATED_BODY()

public:
	virtual void OnWorldBeginPlay(UWorld& InWorld) override;

	// Called as Sensor triggers a capture, which the end of this world tick takes.
	void OnCaptureTriggered(const ASensor& Sensor);

	// A camera is here from when it begins play until it ends play.
	void AddCamera(ASceneCaptureSensor& Sensor, UTempoCarlaCameraComponent& Camera, bool bColor);
	void RemoveCamera(const ASceneCaptureSensor& Sensor);

	// The camera whose render has what Camera, of a sensor that does not read color, would see in this
	// tick: Camera itself if no other does.
	UTempoCarlaCameraComponent& GetCameraToShare(UTempoCarlaCameraComponent& Camera) const;

	// Has Tempo label the world with CARLA's classes, from the tags CARLA gives every mesh.
	void UseCarlaLabels();

	// What a semantic segmentation camera sends for each value in Tempo's label images.
	TStaticArray<uint8, 256> GetClassOfLabel() const;

	// Labels what has spawned since the last call. CARLA tags an actor only once it has spawned, after
	// Tempo has labeled it.
	void LabelNewActors();

private:
	struct FCamera
	{
		TWeakObjectPtr<ASceneCaptureSensor> Sensor;
		TWeakObjectPtr<UTempoCarlaCameraComponent> Component;
		bool bColor = false;
	};

	void OnCapturesSubmitted();

	UPROPERTY(Transient)
	TObjectPtr<ATempoCarlaSensorFactory> SensorFactory;

	TArray<FCamera> Cameras;

	bool bUsesCarlaLabels = false;
	TArray<TWeakObjectPtr<AActor>> NewActors;

	bool bFlushNextCaptures = false;
};
