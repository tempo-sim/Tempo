// Copyright Tempo Simulation, LLC. All Rights Reserved

#include "TempoCarlaComponents.h"
#include "TempoCarlaSensorFactory.h"
#include "TempoCarlaSensors.h"

#include "CoreMinimal.h"
#include "HAL/IConsoleManager.h"
#include "Misc/AutomationTest.h"

#if WITH_DEV_AUTOMATION_TESTS

namespace
{
	constexpr EAutomationTestFlags FisheyeTestFlags = EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter;

	// A CARLA fisheye as its attributes would set one up, with fov down the image.
	ASceneCaptureCamera_WideAngleLens* MakeCarlaFisheye(int32 Width, int32 Height, float FOV)
	{
		ASceneCaptureCamera_WideAngleLens* const Sensor = NewObject<ASceneCaptureCamera_WideAngleLens>(GetTransientPackage());
		Sensor->SetImageSize(Width, Height);
		Sensor->SetCameraModel(ECameraModel::Equidistant);
		Sensor->SetFOVAngle(FOV);
		return Sensor;
	}

	UTempoCarlaCameraComponent* MakeTempoCamera()
	{
		return NewObject<UTempoCarlaCameraComponent>(GetTransientPackage());
	}
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FTempoCarlaFisheyeLensTest, "Tempo.CarlaBridge.Fisheye.Lens", FisheyeTestFlags)
bool FTempoCarlaFisheyeLensTest::RunTest(const FString& Parameters)
{
	struct FCase
	{
		int32 Width;
		int32 Height;
		float FOV;
	};
	for (const FCase& Case : { FCase{ 600, 960, 170.0f }, FCase{ 960, 600, 100.0f }, FCase{ 800, 800, 180.0f }, FCase{ 640, 480, 60.0f } })
	{
		const ASceneCaptureCamera_WideAngleLens* const Sensor = MakeCarlaFisheye(Case.Width, Case.Height, Case.FOV);
		UTempoCarlaCameraComponent* const Camera = MakeTempoCamera();
		const TCHAR* const Problem = Camera->Configure(*Sensor);
		const FString Name = FString::Printf(TEXT("%dx%d, %.0f degrees: "), Case.Width, Case.Height, Case.FOV);
		if (!TestTrue(Name + TEXT("Tempo renders it") + (Problem ? FString(TEXT(", but ")) + Problem : FString()), Problem == nullptr))
		{
			continue;
		}
		TestTrue(Name + TEXT("is a fisheye"), Camera->GetLensParameters().IsFisheye());
		const FTempoCameraIntrinsics Intrinsics = Camera->GetIntrinsics();
		TestTrue(Name + TEXT("has its size"), FMath::IsNearlyEqual(Intrinsics.Cx, (Case.Width - 1) / 2.0, 1e-3) && FMath::IsNearlyEqual(Intrinsics.Cy, (Case.Height - 1) / 2.0, 1e-3));
		// CARLA's fov is down the image, Tempo's across it, and equidistant pixels are proportional to angle.
		TestNearlyEqual(Name + TEXT("has its field of view across"), Camera->FOVAngle, Case.FOV * Case.Width / Case.Height, 0.01f);
		// What decides where everything lands in the image.
		const double PixelsPerRadian = Case.Height / FMath::DegreesToRadians(static_cast<double>(Case.FOV));
		TestNearlyEqual(Name + TEXT("has its focal length"), Intrinsics.Fx, PixelsPerRadian, PixelsPerRadian * 1e-4);
	}

	// By focal_length, which CARLA applies after fov.
	ASceneCaptureCamera_WideAngleLens* const ByFocalLength = MakeCarlaFisheye(600, 960, 90.0f);
	ByFocalLength->SetFocalLength(300.0f);
	UTempoCarlaCameraComponent* const Camera = MakeTempoCamera();
	TestTrue(TEXT("Tempo renders one set by focal length"), Camera->Configure(*ByFocalLength) == nullptr);
	TestNearlyEqual(TEXT("Its field of view follows"), Camera->FOVAngle, FMath::RadiansToDegrees(2.0f), 0.01f);
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FTempoCarlaFisheyeLeftToCarlaTest, "Tempo.CarlaBridge.Fisheye.LeftToCarla", FisheyeTestFlags)
bool FTempoCarlaFisheyeLeftToCarlaTest::RunTest(const FString& Parameters)
{
	using FChange = TFunction<void(ASceneCaptureCamera_WideAngleLens&)>;
	const TPair<const TCHAR*, FChange> Changes[] =
	{
		{ TEXT("another camera model"), [](ASceneCaptureCamera_WideAngleLens& Sensor) { Sensor.SetCameraModel(ECameraModel::Equisolid); } },
		{ TEXT("explicit intrinsics"), [](ASceneCaptureCamera_WideAngleLens& Sensor) { Sensor.SetLensIntrinsics(0.5f, 0.5f, 0.5f, 0.5f); } },
		{ TEXT("the mask"), [](ASceneCaptureCamera_WideAngleLens& Sensor) { Sensor.SetFOVMaskEnable(true); } },
		{ TEXT("equirectangular"), [](ASceneCaptureCamera_WideAngleLens& Sensor) { Sensor.SetRenderEquirectangular(true); } },
		{ TEXT("perspective"), [](ASceneCaptureCamera_WideAngleLens& Sensor) { Sensor.SetRenderPerspective(true); } },
		{ TEXT("no focal length"), [](ASceneCaptureCamera_WideAngleLens& Sensor) { Sensor.SetFocalLength(0.0f); } },
		{ TEXT("too wide down the image"), [](ASceneCaptureCamera_WideAngleLens& Sensor) { Sensor.SetFOVAngle(250.0f); } },
		{ TEXT("too wide across the image"), [](ASceneCaptureCamera_WideAngleLens& Sensor) { Sensor.SetImageSize(1500, 960); } },
	};
	for (const TPair<const TCHAR*, FChange>& Change : Changes)
	{
		// The last of them widens the image at the same focal length, to 265 degrees across.
		ASceneCaptureCamera_WideAngleLens* const Sensor = MakeCarlaFisheye(600, 960, 170.0f);
		TestTrue(TEXT("Tempo renders it unchanged"), MakeTempoCamera()->Configure(*Sensor) == nullptr);
		Change.Value(*Sensor);
		TestTrue(FString::Printf(TEXT("CARLA renders one with %s"), Change.Key), MakeTempoCamera()->Configure(*Sensor) != nullptr);
	}
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FTempoCarlaFisheyeManualExposureTest, "Tempo.CarlaBridge.Fisheye.ManualExposure", FisheyeTestFlags)
bool FTempoCarlaFisheyeManualExposureTest::RunTest(const FString& Parameters)
{
	// What UE names f/4, 1/60 s, ISO 100.
	FPostProcessSettings Manual;
	Manual.bOverride_AutoExposureMethod = true;
	Manual.AutoExposureMethod = AEM_Manual;
	Manual.bOverride_AutoExposureApplyPhysicalCameraExposure = true;
	Manual.AutoExposureApplyPhysicalCameraExposure = true;
	Manual.bOverride_DepthOfFieldFstop = true;
	Manual.DepthOfFieldFstop = 4.0f;
	Manual.bOverride_CameraShutterSpeed = true;
	Manual.CameraShutterSpeed = 60.0f;
	Manual.bOverride_CameraISO = true;
	Manual.CameraISO = 100.0f;

	UTempoCarlaCameraComponent* const Fisheye = MakeTempoCamera();
	Fisheye->Configure(*MakeCarlaFisheye(600, 960, 170.0f));
	Fisheye->ApplyPostProcess(Manual);
	const FPostProcessSettings& Applied = Fisheye->PostProcessSettings;
	TestTrue(TEXT("A fisheye meters instead"), Applied.bOverride_AutoExposureMethod && Applied.AutoExposureMethod == AEM_Histogram);
	TestTrue(TEXT("with its range set"), Applied.bOverride_AutoExposureMinBrightness && Applied.bOverride_AutoExposureMaxBrightness);
	TestEqual(TEXT("to one brightness"), Applied.AutoExposureMinBrightness, Applied.AutoExposureMaxBrightness);
	// The range is in EV100 or in luminance, by project setting. 16 x 60 = 960 is the one, and its log2 the other.
	const IConsoleVariable* const Extended = IConsoleManager::Get().FindConsoleVariable(TEXT("r.DefaultFeature.AutoExposure.ExtendDefaultLuminanceRange"));
	const float Expected = Extended && Extended->GetInt() != 0 ? FMath::Log2(960.0f) : 960.0f;
	TestNearlyEqual(TEXT("the manual exposure's"), Applied.AutoExposureMinBrightness, Expected, Expected * 1e-4f);
	TestTrue(TEXT("and no bias curve"), Applied.bOverride_AutoExposureBiasCurve && Applied.AutoExposureBiasCurve != nullptr);

	UTempoCarlaCameraComponent* const Pinhole = MakeTempoCamera();
	Pinhole->ApplyPostProcess(Manual);
	TestTrue(TEXT("An ordinary camera keeps manual exposure"), Pinhole->PostProcessSettings.AutoExposureMethod == AEM_Manual);

	FPostProcessSettings Histogram = Manual;
	Histogram.AutoExposureMethod = AEM_Histogram;
	Histogram.bOverride_AutoExposureMinBrightness = true;
	Histogram.AutoExposureMinBrightness = 2.0f;
	Histogram.bOverride_AutoExposureMaxBrightness = true;
	Histogram.AutoExposureMaxBrightness = 5.0f;
	UTempoCarlaCameraComponent* const AutoExposed = MakeTempoCamera();
	AutoExposed->Configure(*MakeCarlaFisheye(600, 960, 170.0f));
	AutoExposed->ApplyPostProcess(Histogram);
	TestTrue(TEXT("A fisheye's auto exposure keeps its range"),
		AutoExposed->PostProcessSettings.AutoExposureMinBrightness == 2.0f && AutoExposed->PostProcessSettings.AutoExposureMaxBrightness == 5.0f);
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FTempoCarlaFisheyeSharingTest, "Tempo.CarlaBridge.Fisheye.Sharing", FisheyeTestFlags)
bool FTempoCarlaFisheyeSharingTest::RunTest(const FString& Parameters)
{
	const auto MakeFisheye = [](int32 Width, int32 Height, float FOV)
	{
		UTempoCarlaCameraComponent* const Camera = MakeTempoCamera();
		Camera->Configure(*MakeCarlaFisheye(Width, Height, FOV));
		return Camera;
	};
	const UTempoCarlaCameraComponent* const Fisheye = MakeFisheye(800, 800, 100.0f);
	TestTrue(TEXT("The same lens shares"), Fisheye->SeesSameAs(*MakeFisheye(800, 800, 100.0f)));
	TestFalse(TEXT("Another field of view does not"), Fisheye->SeesSameAs(*MakeFisheye(800, 800, 101.0f)));
	TestFalse(TEXT("Nor another size"), Fisheye->SeesSameAs(*MakeFisheye(800, 600, 100.0f)));

	// An ordinary camera with the same size and field of view.
	ASceneCaptureCamera* const Ordinary = NewObject<ASceneCaptureCamera>(GetTransientPackage());
	Ordinary->SetImageSize(800, 800);
	Ordinary->SetFOVAngle(100.0f);
	UTempoCarlaCameraComponent* const Pinhole = MakeTempoCamera();
	Pinhole->Configure(*Ordinary);
	TestEqual(TEXT("Both have the same field of view"), Pinhole->FOVAngle, Fisheye->FOVAngle);
	TestFalse(TEXT("Nor an ordinary camera"), Fisheye->SeesSameAs(*Pinhole));
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FTempoCarlaFisheyeDefinitionsTest, "Tempo.CarlaBridge.Fisheye.Definitions", FisheyeTestFlags)
bool FTempoCarlaFisheyeDefinitionsTest::RunTest(const FString& Parameters)
{
	const TArray<FActorDefinition> Definitions = NewObject<ATempoCarlaSensorFactory>(GetTransientPackage())->GetDefinitions();
	const TPair<const TCHAR*, UClass*> Expected[] =
	{
		{ TEXT("sensor.camera.tempo_rgb_fisheye"), ATempoCarlaFisheyeCamera::StaticClass() },
		{ TEXT("sensor.camera.tempo_depth_fisheye"), ATempoCarlaFisheyeDepthCamera::StaticClass() },
		{ TEXT("sensor.camera.tempo_semantic_segmentation_fisheye"), ATempoCarlaFisheyeSemanticSegmentationCamera::StaticClass() },
	};
	for (const TPair<const TCHAR*, UClass*>& Sensor : Expected)
	{
		const TArray<FActorDefinition> Found = Definitions.FilterByPredicate([&Sensor](const FActorDefinition& Definition) { return Definition.Id == Sensor.Key; });
		if (TestEqual(FString::Printf(TEXT("%s is there once"), Sensor.Key), Found.Num(), 1))
		{
			TestTrue(FString::Printf(TEXT("%s spawns Tempo's"), Sensor.Key), Found[0].Class == Sensor.Value);
			TestTrue(FString::Printf(TEXT("%s has the lens attributes"), Sensor.Key), Found[0].Variations.ContainsByPredicate([](const FActorVariation& Variation)
			{
				return Variation.Id == TEXT("camera_model");
			}));
		}
	}
	return true;
}

#endif
