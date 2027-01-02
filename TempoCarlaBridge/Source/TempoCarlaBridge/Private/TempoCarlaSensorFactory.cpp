// Copyright Tempo Simulation, LLC. All Rights Reserved

#include "TempoCarlaSensorFactory.h"

#include "TempoCarlaSensors.h"
#include "TempoCarlaBridgeSettings.h"

#include "TempoCarlaMacros.h"
#include "Carla/Sensor/SensorFactory.h"

#include "Engine/World.h"

namespace
{
	// The definition of a CARLA sensor (sensor.camera.rgb) as one of Tempo's (sensor.camera.tempo_rgb).
	FActorDefinition MakeTempoDefinition(FActorDefinition Definition, const TCHAR* TempoId)
	{
		const FString CarlaId = Definition.Id;
		Definition.Id = TempoId;
		// Clients find sensors by these ("sensor,camera,rgb") as well as by name.
		Definition.Tags = Definition.Id.Replace(TEXT("."), TEXT(","));
		for (FActorVariation& Variation : Definition.Variations)
		{
			// Some attributes, such as ros_name, default to the sensor's name.
			for (FString& Value : Variation.RecommendedValues)
			{
				if (Value == CarlaId)
				{
					Value = Definition.Id;
				}
			}
		}
		return Definition;
	}
}

TArray<FActorDefinition> ATempoCarlaSensorFactory::GetDefinitions()
{
	const bool bReplaceCarlaSensors = GetDefault<UTempoCarlaBridgeSettings>()->GetReplaceCarlaSensors();
	TArray<FActorDefinition> Definitions;
	auto AddSensor = [&Definitions, bReplaceCarlaSensors](FActorDefinition Definition, const TCHAR* TempoId, UClass* Class)
	{
		Definition.Class = Class;
		Definitions.Add(MakeTempoDefinition(Definition, TempoId));
		if (bReplaceCarlaSensors)
		{
			// CARLA keeps the class to spawn by name, so the last to give a name decides, whichever of
			// the two definitions a client then uses.
			Definitions.Add(MoveTemp(Definition));
		}
	};
	AddSensor(ASceneCaptureCamera::GetSensorDefinition(), TEXT("sensor.camera.tempo_rgb"), ATempoCarlaCamera::StaticClass());
	AddSensor(ADepthCamera::GetSensorDefinition(), TEXT("sensor.camera.tempo_depth"), ATempoCarlaDepthCamera::StaticClass());
	AddSensor(ASemanticSegmentationCamera::GetSensorDefinition(), TEXT("sensor.camera.tempo_semantic_segmentation"), ATempoCarlaSemanticSegmentationCamera::StaticClass());
	AddSensor(ASceneCaptureCamera_WideAngleLens::GetSensorDefinition(), TEXT("sensor.camera.tempo_rgb_fisheye"), ATempoCarlaFisheyeCamera::StaticClass());
	AddSensor(ADepthCamera_WideAngleLens::GetSensorDefinition(), TEXT("sensor.camera.tempo_depth_fisheye"), ATempoCarlaFisheyeDepthCamera::StaticClass());
	AddSensor(ASemanticSegmentationCamera_WideAngleLens::GetSensorDefinition(), TEXT("sensor.camera.tempo_semantic_segmentation_fisheye"), ATempoCarlaFisheyeSemanticSegmentationCamera::StaticClass());
	AddSensor(ARayCastLidar::GetSensorDefinition(), TEXT("sensor.lidar.tempo"), ATempoCarlaLidar::StaticClass());
	return Definitions;
}

FActorSpawnResult ATempoCarlaSensorFactory::SpawnActor(const FTransform& SpawnAtTransform, const FActorDescription& ActorDescription)
{
	if (!CarlaSensorFactory)
	{
		CarlaSensorFactory = GetWorld()->SpawnActor<ASensorFactory>();
	}
	return CarlaSensorFactory ? CarlaSensorFactory->SpawnActor(SpawnAtTransform, ActorDescription) : FActorSpawnResult();
}
