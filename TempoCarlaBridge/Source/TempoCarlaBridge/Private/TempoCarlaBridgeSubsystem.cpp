// Copyright Tempo Simulation, LLC. All Rights Reserved

#include "TempoCarlaBridgeSubsystem.h"

#include "TempoCarlaBridge.h"
#include "TempoCarlaSensorFactory.h"
#include "TempoCarlaBridgeSettings.h"
#include "TempoSensorServiceSubsystem.h"

#include "Carla/Game/CarlaEpisode.h"
#include "Carla/Game/CarlaGameModeBase.h"
#include "Carla/Sensor/Sensor.h"

#include "Engine/World.h"

void UTempoCarlaBridgeSubsystem::OnWorldBeginPlay(UWorld& InWorld)
{
	Super::OnWorldBeginPlay(InWorld);

	// This runs after CARLA's game mode has registered its own sensors, and before it opens the episode
	// to clients, so they never see a list without Tempo's.
	const ACarlaGameModeBase* const GameMode = InWorld.GetAuthGameMode<ACarlaGameModeBase>();
	if (!GameMode)
	{
		UE_LOG(LogTempoCarlaBridge, Log, TEXT("%s has no CARLA game mode; not adding Tempo's sensors"), *InWorld.GetName());
		return;
	}

	SensorFactory = InWorld.SpawnActor<ATempoCarlaSensorFactory>();
	if (!SensorFactory)
	{
		UE_LOG(LogTempoCarlaBridge, Error, TEXT("Failed to spawn the sensor factory; not adding Tempo's sensors"));
		return;
	}
	// The game mode only hands out a const episode. UCarlaStatics has a mutable one, but not until the
	// game mode begins play.
	const_cast<UCarlaEpisode&>(GameMode->GetCarlaEpisode()).RegisterActorFactory(*SensorFactory);
	UE_LOG(LogTempoCarlaBridge, Log, TEXT("Added Tempo's sensors to CARLA%s"),
		GetDefault<UTempoCarlaBridgeSettings>()->GetReplaceCarlaSensors() ? TEXT(", in place of its own rgb, depth and ray_cast") : TEXT(""));

	if (UTempoSensorServiceSubsystem* const Sensors = InWorld.GetSubsystem<UTempoSensorServiceSubsystem>())
	{
		Sensors->OnCapturesSubmitted.AddUObject(this, &UTempoCarlaBridgeSubsystem::OnCapturesSubmitted);
	}
}

void UTempoCarlaBridgeSubsystem::OnCaptureTriggered(const ASensor& Sensor)
{
	bFlushNextCaptures |= Sensor.GetEpisode().GetSettings().bSynchronousMode;
}

void UTempoCarlaBridgeSubsystem::OnCapturesSubmitted()
{
	if (!bFlushNextCaptures)
	{
		return;
	}
	bFlushNextCaptures = false;

	// A synchronous client waits for this tick's data before it sends the next tick, and CARLA holds the
	// game thread at the start of that tick until it does. Nothing would send the data meanwhile.
	GetWorld()->GetSubsystem<UTempoSensorServiceSubsystem>()->FlushMeasurements();
}
