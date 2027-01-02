// Copyright Tempo Simulation, LLC. All Rights Reserved

#include "TempoCarlaComponents.h"

#include "TempoCarlaBridge.h"
#include "TempoCarlaBridgeSettings.h"
#include "TempoSensorsSettings.h"

#include "TempoCarlaMacros.h"
#include "Carla/Sensor/LidarDescription.h"
#include "Carla/Sensor/SceneCaptureSensor.h"
#include "Carla/Sensor/SceneCaptureSensor_WideAngleLens.h"

#include "Curves/CurveFloat.h"
#include "HAL/IConsoleManager.h"
#include "UObject/UnrealType.h"

namespace
{
	// The most a fisheye TempoCamera can take, in degrees.
	constexpr float MaxFisheyeFOV = 240.0f;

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

	// A camera that stitches several views meters them together as histogram auto exposure does, and has no
	// manual mode. A range of a single brightness, the one manual exposure would take for white, is the same.
	void ReplaceManualExposure(FPostProcessSettings& Settings)
	{
		if (!Settings.bOverride_AutoExposureMethod || Settings.AutoExposureMethod != AEM_Manual)
		{
			return;
		}
		// The engine's CalculateManualAutoExposure.
		const float EV100 = Settings.AutoExposureApplyPhysicalCameraExposure
			? FMath::Log2(FMath::Square(Settings.DepthOfFieldFstop) * Settings.CameraShutterSpeed * 100.0f / FMath::Max(1.0f, Settings.CameraISO)) : 0.0f;
		static const auto* const ExtendedRange = IConsoleManager::Get().FindTConsoleVariableDataInt(TEXT("r.DefaultFeature.AutoExposure.ExtendDefaultLuminanceRange"));
		const float Brightness = ExtendedRange && ExtendedRange->GetValueOnGameThread() != 0 ? EV100 : FMath::Exp2(EV100);
		Settings.AutoExposureMethod = AEM_Histogram;
		Settings.bOverride_AutoExposureMinBrightness = true;
		Settings.AutoExposureMinBrightness = Brightness;
		Settings.bOverride_AutoExposureMaxBrightness = true;
		Settings.AutoExposureMaxBrightness = Brightness;
		// The engine ignores bias curves in manual mode. One that is always zero does too, where none at all
		// would leave the level's in place.
		UCurveFloat* const NoBias = NewObject<UCurveFloat>(GetTransientPackage(), NAME_None, RF_Transient);
		NoBias->FloatCurve.AddKey(0.0f, 0.0f);
		Settings.bOverride_AutoExposureBiasCurve = true;
		Settings.AutoExposureBiasCurve = NoBias;
	}
}

void UTempoCarlaCameraComponent::Configure(const ASceneCaptureSensor& Sensor)
{
	SizeXY = FIntPoint(static_cast<int32>(Sensor.GetImageWidth()), static_cast<int32>(Sensor.GetImageHeight()));
	FOVAngle = Sensor.GetFOVAngle();
}

const TCHAR* UTempoCarlaCameraComponent::Configure(const ASceneCaptureSensor_WideAngleLens& Sensor)
{
	if (Sensor.GetCameraModel() != ECameraModel::Equidistant)
	{
		return TEXT("its camera_model is not equidistant");
	}
	if (Sensor.HasExplicitLensIntrinsics())
	{
		return TEXT("it sets fx");
	}
	if (Sensor.GetFOVMaskEnable())
	{
		return TEXT("it sets fov_mask");
	}
	if (Sensor.GetRenderEquirectangular() || Sensor.GetRenderPerspective())
	{
		return TEXT("it sets equirectangular or perspective");
	}
	// Pixels per radian. CARLA works it out from its fov attribute, which it takes as the angle down the image.
	const float FocalLength = Sensor.GetFocalLength();
	if (!(FocalLength > 0.0f))
	{
		return TEXT("it has no focal length");
	}
	SizeXY = FIntPoint(static_cast<int32>(Sensor.GetImageWidth()), static_cast<int32>(Sensor.GetImageHeight()));
	FOVAngle = FMath::RadiansToDegrees(SizeXY.X / FocalLength);
	if (FMath::Max(FOVAngle, FMath::RadiansToDegrees(SizeXY.Y / FocalLength)) > MaxFisheyeFOV)
	{
		return TEXT("its field of view is over 240 degrees");
	}
	// Equidistant, with the coefficients at zero.
	LensParameters = FTempoLensParameters();
	LensParameters.LensModel = ETempoLensModel::KannalaBrandt;
	return nullptr;
}

void UTempoCarlaCameraComponent::ApplyPostProcess(const FPostProcessSettings& CarlaSettings)
{
	if (GetDefault<UTempoCarlaBridgeSettings>()->GetUseCarlaPostProcess())
	{
		MergePostProcessOverrides(CarlaSettings, PostProcessSettings);
		// Tempo's cameras meter exposure from a brighter part of the image than Unreal's default, which is
		// what CARLA's use unless they say otherwise. Left as it is, the image comes out about a stop darker
		// than CARLA's with the same exposure settings.
		PostProcessSettings.bOverride_AutoExposureLowPercent = CarlaSettings.bOverride_AutoExposureLowPercent;
		PostProcessSettings.bOverride_AutoExposureHighPercent = CarlaSettings.bOverride_AutoExposureHighPercent;
		if (LensParameters.IsFisheye())
		{
			ReplaceManualExposure(PostProcessSettings);
		}
	}
}

bool UTempoCarlaCameraComponent::SeesSameAs(const UTempoCarlaCameraComponent& Other) const
{
	if (this == &Other)
	{
		return true;
	}
	// Sensors attached in the same place to the same actor differ by rounding alone.
	constexpr double MaxDistance = 0.01;
	constexpr double MaxAngle = 1e-5;
	const FTransform& Transform = GetComponentTransform();
	const FTransform& OtherTransform = Other.GetComponentTransform();
	return SizeXY == Other.SizeXY && FOVAngle == Other.FOVAngle && LensParameters.LensModel == Other.LensParameters.LensModel
		&& Transform.GetLocation().Equals(OtherTransform.GetLocation(), MaxDistance)
		&& Transform.GetRotation().AngularDistance(OtherTransform.GetRotation()) < MaxAngle;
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
	bSimulateParticipatingMedia = GetDefault<UTempoCarlaBridgeSettings>()->GetSimulateLidarParticipatingMedia();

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

void UTempoCarlaLidarComponent::BeginPlay()
{
	Super::BeginPlay();

	// Now, not after the first scans, as the lidar otherwise would: the change costs a scan, which a
	// synchronous client would wait for.
	if (GetDefault<UTempoCarlaBridgeSettings>()->GetUseCarlaIntensity() && CanRenderDepthOnly())
	{
		SetDepthOnly(true);
	}
}
