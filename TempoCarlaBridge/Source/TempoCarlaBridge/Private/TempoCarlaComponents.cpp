// Copyright Tempo Simulation, LLC. All Rights Reserved

#include "TempoCarlaComponents.h"

#include "TempoCarlaBridge.h"
#include "TempoCarlaBridgeSettings.h"
#include "TempoSensorsSettings.h"

#include "TempoCarlaMacros.h"
#include "Carla/Sensor/LidarDescription.h"
#include "Carla/Sensor/SceneCaptureSensor.h"
#include "Carla/Sensor/UE4_Overridden/SceneCaptureComponent2D_CARLA.h"

#include "UObject/UnrealType.h"

namespace
{
	// Copies every setting From overrides to To. Neither the other settings nor the blendable materials
	// are copied: CARLA draws its lens distortion with one, and Tempo's cameras have materials of their own.
	void MergePostProcessOverrides(const FPostProcessSettings& From, FPostProcessSettings& To)
	{
		static const FString OverridePrefix(TEXT("bOverride_"));
		const UScriptStruct* const Struct = FPostProcessSettings::StaticStruct();
		for (TFieldIterator<FBoolProperty> It(Struct); It; ++It)
		{
			const FString Name = It->GetName();
			if (!Name.StartsWith(OverridePrefix) || !It->GetPropertyValue_InContainer(&From))
			{
				continue;
			}
			if (const FProperty* const Setting = Struct->FindPropertyByName(*Name.RightChop(OverridePrefix.Len())))
			{
				It->SetPropertyValue_InContainer(&To, true);
				Setting->CopyCompleteValue_InContainer(&To, &From);
			}
		}
	}
}

UTempoCarlaCameraComponent::UTempoCarlaCameraComponent()
{
	bCaptureOnTimer = false;
}

void UTempoCarlaCameraComponent::Configure(const ASceneCaptureSensor& Sensor)
{
	SizeXY = FIntPoint(static_cast<int32>(Sensor.GetImageWidth()), static_cast<int32>(Sensor.GetImageHeight()));
	FOVAngle = Sensor.GetFOVAngle();
}

void UTempoCarlaCameraComponent::ApplyPostProcess(const ASceneCaptureSensor& Sensor)
{
	const USceneCaptureComponent2D* const CarlaCapture = Sensor.GetCaptureComponent();
	if (CarlaCapture && Sensor.ArePostProcessingEffectsEnabled() && GetDefault<UTempoCarlaBridgeSettings>()->GetUseCarlaPostProcess())
	{
		MergePostProcessOverrides(CarlaCapture->PostProcessSettings, PostProcessSettings);
	}
}

UTempoCarlaLidarComponent::UTempoCarlaLidarComponent()
{
	bCaptureOnTimer = false;
}

void UTempoCarlaLidarComponent::Configure(const FLidarDescription& Description)
{
	const int32 Channels = FMath::Max(1, static_cast<int32>(Description.Channels));

	// CARLA's first channel is its highest, and TempoLidar takes elevations positive down.
	BeamCalibration.SetNum(Channels);
	for (int32 Channel = 0; Channel < Channels; ++Channel)
	{
		const float Fraction = Channels > 1 ? static_cast<float>(Channel) / (Channels - 1) : 0.0f;
		BeamCalibration[Channel].ElevationDeg = -FMath::Lerp(Description.UpperFovLimit, Description.LowerFovLimit, Fraction);
	}

	HorizontalFOV = FMath::Clamp(static_cast<double>(Description.HorizontalFov), 1.0, 360.0);
	// The beams each channel fires in one rotation.
	const double RotationFrequency = FMath::Max(static_cast<double>(Description.RotationFrequency), UE_DOUBLE_SMALL_NUMBER);
	HorizontalBeams = static_cast<int32>(FMath::Clamp(FMath::RoundToDouble(Description.PointsPerSecond / (RotationFrequency * Channels)), 2.0, 36000.0));
	BeamDivergence = GetDefault<UTempoCarlaBridgeSettings>()->GetLidarBeamDivergence();

	MaxDistance = Description.Range;
	const double MaxLidarDepth = GetDefault<UTempoSensorsSettings>()->GetMaxLidarDepth();
	if (MaxDistance >= MaxLidarDepth)
	{
		// Short of the whole depth, where open sky reads as a surface.
		MaxDistance = MaxLidarDepth - 1.0;
		UE_LOG(LogTempoCarlaBridge, Warning, TEXT("%s: range %.1f m is beyond TempoSensors' Max Lidar Depth setting; using %.1f m"),
			*GetNameSafe(GetOwner()), Description.Range / 100.0, MaxDistance / 100.0);
	}
}
