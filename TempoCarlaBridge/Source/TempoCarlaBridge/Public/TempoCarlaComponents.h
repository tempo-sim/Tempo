// Copyright Tempo Simulation, LLC. All Rights Reserved

#pragma once

#include "TempoCamera.h"
#include "TempoLidar.h"

#include "CoreMinimal.h"

#include "TempoCarlaComponents.generated.h"

class ASceneCaptureSensor;
class ASceneCaptureSensor_WideAngleLens;
struct FLidarDescription;

// A TempoCamera that images what a CARLA camera would, when that camera ticks.
UCLASS(NotBlueprintable, ClassGroup=(Hidden))
class TEMPOCARLABRIDGE_API UTempoCarlaCameraComponent : public UTempoCamera
{
	GENERATED_BODY()

public:
	// Takes the CARLA camera's image size and field of view.
	void Configure(const ASceneCaptureSensor& Sensor);

	// As the other, and takes the lens. Returns why it cannot, or null if it can.
	const TCHAR* Configure(const ASceneCaptureSensor_WideAngleLens& Sensor);

	// Takes the post-process settings a CARLA camera overrides. Once it has begun play, when they are final.
	void ApplyPostProcess(const FPostProcessSettings& CarlaSettings);

	// Whether the two cameras' images would show the same thing, pixel for pixel, apart from their look.
	bool SeesSameAs(const UTempoCarlaCameraComponent& Other) const;

protected:
	// CARLA decides when this captures.
	virtual bool ShouldManageOwnTimer() const override { return false; }
};

// A TempoLidar with a CARLA lidar's beams. It scans the whole horizontal field of view every time.
UCLASS(NotBlueprintable, ClassGroup=(Hidden))
class TEMPOCARLABRIDGE_API UTempoCarlaLidarComponent : public UTempoLidar
{
	GENERATED_BODY()

public:
	void Configure(const FLidarDescription& Description);

	virtual void BeginPlay() override;

protected:
	// CARLA decides when this captures.
	virtual bool ShouldManageOwnTimer() const override { return false; }
};
