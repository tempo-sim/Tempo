// Copyright Tempo Simulation, LLC. All Rights Reserved

#pragma once

#include "CoreMinimal.h"

#include "Carla/Actor/CarlaActorFactory.h"

#include "TempoCarlaSensorFactory.generated.h"

// Tells CARLA of Tempo's sensors, and spawns them.
UCLASS()
class TEMPOCARLABRIDGE_API ATempoCarlaSensorFactory : public ACarlaActorFactory
{
	GENERATED_BODY()

public:
	ATempoCarlaSensorFactory(const FObjectInitializer& ObjectInitializer) : Super(ObjectInitializer) {}

	virtual TArray<FActorDefinition> GetDefinitions() override;

	virtual FActorSpawnResult SpawnActor(const FTransform& SpawnAtTransform, const FActorDescription& ActorDescription) override;

private:
	// CARLA's own, which spawns any class of sensor and gives it its stream.
	UPROPERTY(Transient)
	TObjectPtr<ACarlaActorFactory> CarlaSensorFactory;
};
