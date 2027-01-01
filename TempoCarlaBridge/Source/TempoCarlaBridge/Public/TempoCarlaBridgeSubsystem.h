// Copyright Tempo Simulation, LLC. All Rights Reserved

#pragma once

#include "TempoSubsystems.h"

#include "CoreMinimal.h"

#include "TempoCarlaBridgeSubsystem.generated.h"

class ASensor;
class ATempoCarlaSensorFactory;

// Registers Tempo's sensors with CARLA, and has them answer within the tick when CARLA is synchronous.
UCLASS()
class TEMPOCARLABRIDGE_API UTempoCarlaBridgeSubsystem : public UTempoGameWorldSubsystem
{
	GENERATED_BODY()

public:
	virtual void OnWorldBeginPlay(UWorld& InWorld) override;

	// Called as Sensor triggers a capture, which the end of this world tick takes.
	void OnCaptureTriggered(const ASensor& Sensor);

private:
	void OnCapturesSubmitted();

	UPROPERTY(Transient)
	TObjectPtr<ATempoCarlaSensorFactory> SensorFactory;

	bool bFlushNextCaptures = false;
};
