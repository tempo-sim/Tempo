// Copyright Tempo Simulation, LLC. All Rights Reserved

#include "TempoLidar.h"
#include "TempoMultiViewCapture.h"

#include "HAL/IConsoleManager.h"
#include "Misc/AutomationTest.h"
#include "RenderingThread.h"

// Tests for the decode of a depth-only lidar read (FLidarPixelDepthOnly), which has no rendered normal,
// label or reflectivity to go by, and for the engine setting its capture needs. They need no RHI and no
// world.
// Run via Scripts/Test.sh Tempo.Sensors.LidarDepthOnly.

#if WITH_DEV_AUTOMATION_TESTS

namespace
{
	constexpr EAutomationTestFlags TempoLidarDepthOnlyTestFlags =
		EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter;

	constexpr double DepthOnlyStep = 1e-3;
	constexpr float DepthOnlyMaxDepth = 20000.0f;

	// One beam, half a pixel off the center of a 3x3 tile, over the scene depths DepthAt gives for the
	// pixel looking along (1, Y, Z).
	bool DecodeOneBeam(TFunctionRef<double(double Y, double Z)> DepthAt, const FVector& Beam, FTempoLidarSegment& Segment)
	{
		TArray<FTempoLidarBeamSample> Samples;
		FTempoLidarBeamSample& Sample = Samples.AddDefaulted_GetRef();
		Sample.PixelIndex = 4;
		Sample.RayDirectionUnit = FVector3f(Beam.GetSafeNormal());
		Sample.NearestDirectionUnit = FVector3f(1.0f, 0.0f, 0.0f);

		TTextureRead<FLidarPixelDepthOnly> Read(FIntPoint(3, 3), 1, 0.0, TEXT("Owner"), TEXT("Sensor"),
			FTransform::Identity, FTransform::Identity, /*HorizontalFOV=*/ 1.0, /*HorizontalBeams=*/ 1, /*VerticalBeams=*/ 1,
			/*MinOutputElevationDeg=*/ 0.0, /*MaxOutputElevationDeg=*/ 0.0, /*IntensitySaturationDistance=*/ 1000.0,
			/*MaxAngleOfIncidence=*/ 87.5, /*NumCaptureComponents=*/ 1, /*RelativeYaw=*/ 0.0,
			/*MinDepth=*/ 10.0f, DepthOnlyMaxDepth, /*MinDistance=*/ 10.0, /*MaxDistance=*/ 10000.0,
			MakeShared<const TArray<FTempoLidarBeamSample>>(MoveTemp(Samples)), FVector2D(DepthOnlyStep, DepthOnlyStep));
		for (int32 Row = 0; Row < 3; ++Row)
		{
			for (int32 Column = 0; Column < 3; ++Column)
			{
				const float Depth = static_cast<float>(DepthAt((Column - 1) * DepthOnlyStep, (1 - Row) * DepthOnlyStep));
				FMemory::Memcpy(&Read.Image[Row * 3 + Column], &Depth, sizeof(Depth));
			}
		}
		return Read.Decode(0.0f, Segment);
	}

	float FloatOf(const FTempoLidarSegment& Segment, ETempoLidarField Field)
	{
		const float* const Value = Segment.Get<float>(Field);
		return Value ? *Value : -1.0f;
	}

}

// A beam between pixel centers gets the range and the angle of the surface its neighbors' depths make,
// and nothing that would have come from a material.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FTempoLidarDepthOnlySurfaceTest,
	"Tempo.Sensors.LidarDepthOnly.SurfaceFromDepth", TempoLidarDepthOnlyTestFlags)
bool FTempoLidarDepthOnlySurfaceTest::RunTest(const FString& Parameters)
{
	const FVector Beam(1.0, 0.4 * DepthOnlyStep, -0.3 * DepthOnlyStep);
	float FacingIntensity = 0.0f;
	for (const double IncidenceDeg : { 0.0, 60.0 })
	{
		// The plane x = 5000 + y * tan(incidence): a pixel along (1, Y, Z) sees it at this depth.
		const double Slope = FMath::Tan(FMath::DegreesToRadians(IncidenceDeg));
		const auto DepthAt = [Slope](double Y, double) { return 5000.0 / (1.0 - Slope * Y); };

		const FString What = FString::Printf(TEXT("incidence %.0f"), IncidenceDeg);
		FTempoLidarSegment Segment;
		if (!TestTrue(*FString::Printf(TEXT("%s: decoded"), *What), DecodeOneBeam(DepthAt, Beam, Segment)))
		{
			return false;
		}
		const double ExpectedM = DepthAt(Beam.Y, Beam.Z) * Beam.Size() / 100.0;
		TestNearlyEqual(*FString::Printf(TEXT("%s: range"), *What), static_cast<double>(FloatOf(Segment, ETempoLidarField::Distances)), ExpectedM, 1e-4);

		const float Intensity = FloatOf(Segment, ETempoLidarField::Intensities);
		if (IncidenceDeg == 0.0)
		{
			FacingIntensity = Intensity;
			TestTrue(TEXT("a facing surface returns light"), Intensity > 0.0f);
		}
		else
		{
			TestNearlyEqual(TEXT("intensity follows the surface's angle"), Intensity / FacingIntensity,
				static_cast<float>(FMath::Cos(FMath::DegreesToRadians(IncidenceDeg))), 0.02f);
		}

		TestTrue(*FString::Printf(TEXT("%s: no reflectivity"), *What), Segment.Get<uint8>(ETempoLidarField::Reflectivities) && *Segment.Get<uint8>(ETempoLidarField::Reflectivities) == 0);
		TestTrue(*FString::Printf(TEXT("%s: no label"), *What), Segment.Get<uint32>(ETempoLidarField::Labels) && *Segment.Get<uint32>(ETempoLidarField::Labels) == 0);
	}
	return true;
}

// The sky, whose scene depth is far past the tile's, gives no return.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FTempoLidarDepthOnlySkyTest,
	"Tempo.Sensors.LidarDepthOnly.SkyHasNoReturn", TempoLidarDepthOnlyTestFlags)
bool FTempoLidarDepthOnlySkyTest::RunTest(const FString& Parameters)
{
	FTempoLidarSegment Segment;
	TestTrue(TEXT("decoded"), DecodeOneBeam([](double, double) { return 1e8; }, FVector::ForwardVector, Segment));
	TestEqual(TEXT("no return"), FloatOf(Segment, ETempoLidarField::Distances), 0.0f);
	return true;
}

// The engine setting that stops a scene depth capture after the depth pass is on for the render commands
// issued inside the scope and no others, or a project's own scene depth captures would lose moving objects.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FTempoLidarDepthOnlySettingScopeTest,
	"Tempo.Sensors.LidarDepthOnly.EngineSettingIsScoped", TempoLidarDepthOnlyTestFlags)
bool FTempoLidarDepthOnlySettingScopeTest::RunTest(const FString& Parameters)
{
	IConsoleVariable* Setting = IConsoleManager::Get().FindConsoleVariable(TEXT("r.SceneCapture.DepthPrepassOptimization"));
	if (!TestNotNull(TEXT("the engine has the setting"), Setting))
	{
		return false;
	}
	const auto SetBy = [Setting]() { return static_cast<uint32>(Setting->GetFlags() & ECVF_SetByMask); };
	const auto ReadOnRenderThread = [Setting](int32& Out)
	{
		ENQUEUE_RENDER_COMMAND(TempoReadDepthPrepassOptimization)([Setting, &Out](FRHICommandListImmediate&) { Out = Setting->GetInt(); });
	};
	const int32 Original = Setting->GetInt();

	for (const int32 ProjectValue : { 0, 1 })
	{
		Setting->SetWithCurrentPriority(ProjectValue, NAME_None, ECVF_SetByConsole, ECVF_SetByScalability);
		const uint32 ProjectSetBy = SetBy();
		int32 Before = -1, Inside = -1, Disabled = -1, After = -1;
		ReadOnRenderThread(Before);
		{
			TempoMultiViewCapture::FScopedStopAfterDepthPass Scope(true);
			ReadOnRenderThread(Inside);
		}
		{
			TempoMultiViewCapture::FScopedStopAfterDepthPass Scope(false);
			ReadOnRenderThread(Disabled);
		}
		ReadOnRenderThread(After);
		FlushRenderingCommands();

		const FString What = FString::Printf(TEXT("project value %d"), ProjectValue);
		TestEqual(*FString::Printf(TEXT("%s: before"), *What), Before, ProjectValue);
		TestEqual(*FString::Printf(TEXT("%s: inside"), *What), Inside, 1);
		TestEqual(*FString::Printf(TEXT("%s: in a disabled scope"), *What), Disabled, ProjectValue);
		TestEqual(*FString::Printf(TEXT("%s: after"), *What), After, ProjectValue);
		TestEqual(*FString::Printf(TEXT("%s: set-by priority"), *What), SetBy(), ProjectSetBy);
	}

	Setting->SetWithCurrentPriority(Original, NAME_None, ECVF_SetByConsole, ECVF_SetByScalability);
	return true;
}

#endif // WITH_DEV_AUTOMATION_TESTS
