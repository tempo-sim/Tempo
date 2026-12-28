// Copyright Tempo Simulation, LLC. All Rights Reserved

#include "TempoLensModels.h"

#include "Misc/AutomationTest.h"

// Pure, engine-object-free unit tests for the camera/lidar distortion math in TempoLensModels.
// All targets here are static functions or const methods with no engine dependencies, so they run
// headlessly (no world, no RHI). Run via Scripts/Test.sh, or from the editor console with
//   Automation RunTests Tempo.Sensors.LensModels

#if WITH_DEV_AUTOMATION_TESTS

namespace
{
	constexpr EAutomationTestFlags TempoLensTestFlags =
		EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter;

	// Newton-Raphson inverses in the lens code converge to ~1e-6; allow a slightly looser tolerance.
	constexpr double LensTol = 1e-4;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FTempoLensFactoryTest,
	"Tempo.Sensors.LensModels.Factory", TempoLensTestFlags)
bool FTempoLensFactoryTest::RunTest(const FString& Parameters)
{
	for (const ETempoLensModel Model : {
		ETempoLensModel::Pinhole, ETempoLensModel::BrownConrady, ETempoLensModel::Rational,
		ETempoLensModel::KannalaBrandt, ETempoLensModel::DoubleSphere })
	{
		FTempoLensParameters Params;
		Params.LensModel = Model;
		const TUniquePtr<FLensModel> Lens = CreateLensModel(Params, 0.0, 0.0);
		TestNotNull(*FString::Printf(TEXT("CreateLensModel(%d) returns a model"), static_cast<int32>(Model)), Lens.Get());
	}

	// Pinhole is implemented as a zero-coefficient Brown-Conrady: OutputToRender must be the identity.
	FTempoLensParameters Pinhole;
	Pinhole.LensModel = ETempoLensModel::Pinhole;
	const TUniquePtr<FLensModel> Lens = CreateLensModel(Pinhole, 0.0, 0.0);
	for (const FVector2D& P : { FVector2D(0.0, 0.0), FVector2D(0.3, -0.2), FVector2D(-0.5, 0.5) })
	{
		const FVector2D R = Lens->OutputToRender(P.X, P.Y);
		if (!R.Equals(P, LensTol))
		{
			AddError(FString::Printf(TEXT("Pinhole OutputToRender not identity at %s -> %s"), *P.ToString(), *R.ToString()));
		}
	}

	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FTempoLensBrownConradyTest,
	"Tempo.Sensors.LensModels.BrownConrady", TempoLensTestFlags)
bool FTempoLensBrownConradyTest::RunTest(const FString& Parameters)
{
	auto Near = [this](const TCHAR* What, double A, double B, double Tol = LensTol)
	{
		if (!FMath::IsNearlyEqual(A, B, Tol))
		{
			AddError(FString::Printf(TEXT("%s: expected %.8f, got %.8f"), What, B, A));
		}
	};

	// Zero coefficients => pass-through.
	Near(TEXT("BC Distort identity (K=0)"), FBrownConradyDistortion::SolveDistortion(0.5, 0.0, 0.0, 0.0), 0.5);
	Near(TEXT("BC Undistort identity (K=0)"), FBrownConradyDistortion::SolveInverseDistortion(0.5, 0.0, 0.0, 0.0), 0.5);

	// Forward/inverse are mutual inverses across a range of coefficients (barrel and pincushion).
	const double KSets[][3] = { {-0.2, 0.0, 0.0}, {0.15, 0.05, 0.0}, {-0.1, 0.02, -0.005} };
	for (const auto& K : KSets)
	{
		for (const double R : { 0.1, 0.3, 0.6, 0.8 })
		{
			const double Rd = FBrownConradyDistortion::SolveDistortion(R, K[0], K[1], K[2]);
			const double RBack = FBrownConradyDistortion::SolveInverseDistortion(Rd, K[0], K[1], K[2]);
			Near(*FString::Printf(TEXT("BC round trip K=(%.3f,%.3f,%.3f) R=%.2f"), K[0], K[1], K[2], R), RBack, R);
		}
	}

	// Barrel distortion (K1 < 0) has a finite maximum output radius; pincushion (K1 > 0) does not.
	TestTrue(TEXT("BC barrel has finite max output radius"),
		FBrownConradyDistortion::ComputeMaxOutputRadius(-0.2, 0.0, 0.0) > 0.0);
	TestEqual(TEXT("BC pincushion has no max output radius"),
		FBrownConradyDistortion::ComputeMaxOutputRadius(0.2, 0.0, 0.0), -1.0);

	// Pinhole focal length: FOutput = (W/2) / tan(HFOV/2). For HFOV=90, W=1000 => 500 / tan(45) = 500.
	const FBrownConradyDistortion PinholeModel(0.0, 0.0, 0.0);
	Near(TEXT("BC pinhole FOutput for 90deg/1000px"),
		PinholeModel.ComputeFOutputForFullImage(FIntPoint(1000, 500), 90.0), 500.0);

	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FTempoLensRationalTest,
	"Tempo.Sensors.LensModels.Rational", TempoLensTestFlags)
bool FTempoLensRationalTest::RunTest(const FString& Parameters)
{
	auto Near = [this](const TCHAR* What, double A, double B, double Tol = LensTol)
	{
		if (!FMath::IsNearlyEqual(A, B, Tol))
		{
			AddError(FString::Printf(TEXT("%s: expected %.8f, got %.8f"), What, B, A));
		}
	};

	// With zero denominator coefficients the Rational model reduces to Brown-Conrady.
	for (const double R : { 0.1, 0.3, 0.6, 0.8 })
	{
		const double Rational = FRationalDistortion::SolveDistortion(R, 0.15, 0.05, 0.0, 0.0, 0.0, 0.0);
		const double BrownConrady = FBrownConradyDistortion::SolveDistortion(R, 0.15, 0.05, 0.0);
		Near(*FString::Printf(TEXT("Rational reduces to BC at R=%.2f"), R), Rational, BrownConrady);
	}

	// Forward/inverse round trip with nonzero numerator and denominator coefficients.
	for (const double R : { 0.1, 0.3, 0.6, 0.8 })
	{
		const double Rd = FRationalDistortion::SolveDistortion(R, 0.2, 0.05, 0.0, 0.1, 0.01, 0.0);
		const double RBack = FRationalDistortion::SolveInverseDistortion(Rd, 0.2, 0.05, 0.0, 0.1, 0.01, 0.0);
		Near(*FString::Printf(TEXT("Rational round trip at R=%.2f"), R), RBack, R);
	}

	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FTempoLensKannalaBrandtTest,
	"Tempo.Sensors.LensModels.KannalaBrandt", TempoLensTestFlags)
bool FTempoLensKannalaBrandtTest::RunTest(const FString& Parameters)
{
	auto Near = [this](const TCHAR* What, double A, double B, double Tol = LensTol)
	{
		if (!FMath::IsNearlyEqual(A, B, Tol))
		{
			AddError(FString::Printf(TEXT("%s: expected %.8f, got %.8f"), What, B, A));
		}
	};

	// Pure equidistant fisheye (all K = 0): theta_d == theta.
	for (const double Theta : { 0.1, 0.5, 1.0, 1.5 })
	{
		Near(*FString::Printf(TEXT("KB equidistant theta_d==theta at %.2f"), Theta),
			FKannalaBrandtDistortion::SolveDistortion(Theta, 0.0, 0.0, 0.0, 0.0), Theta);
	}

	// Forward/inverse round trip with nonzero coefficients.
	double RoundTripThetaMax = 0.0, RoundTripThetaDMax = 0.0;
	FKannalaBrandtDistortion::ComputeMaxTheta(0.05, 0.01, 0.0, 0.0, RoundTripThetaMax, RoundTripThetaDMax);
	for (const double Theta : { 0.1, 0.5, 1.0, 1.5 })
	{
		const double ThetaD = FKannalaBrandtDistortion::SolveDistortion(Theta, 0.05, 0.01, 0.0, 0.0);
		double ThetaBack = 0.0;
		TestTrue(*FString::Printf(TEXT("KB inverse in domain at theta=%.2f"), Theta),
			FKannalaBrandtDistortion::SolveInverseDistortion(ThetaD, 0.05, 0.01, 0.0, 0.0, RoundTripThetaMax, RoundTripThetaDMax, ThetaBack));
		Near(*FString::Printf(TEXT("KB round trip at theta=%.2f"), Theta), ThetaBack, Theta);
	}

	// FOutput for a full equidistant image = (W/2) / (HFOV/2 in radians).
	// For W=1000, HFOV=180deg: 500 / (PI/2) ~= 318.3099.
	const FKannalaBrandtDistortion KB(0.0, 0.0, 0.0, 0.0, 0.0, 0.0);
	Near(TEXT("KB FOutput for 180deg/1000px"),
		KB.ComputeFOutputForFullImage(FIntPoint(1000, 1000), 180.0), 500.0 / (UE_PI / 2.0));

	return true;
}

namespace
{
	// A calibrated portrait fisheye whose polynomial peaks at theta 2.0081 rad (theta_d 1.6852), short
	// of the sensor corners (theta_d ~1.724).
	FTempoLensParameters MakeSeedFisheyeLens(const FVector2D& PrincipalPoint)
	{
		FTempoLensParameters Params;
		Params.LensModel = ETempoLensModel::KannalaBrandt;
		Params.K1 = 0.00585150048f;
		Params.K2 = -0.0050607579f;
		Params.K3 = -0.00198001581f;
		Params.K4 = 0.000104815609f;
		Params.PrincipalPoint = PrincipalPoint;
		return Params;
	}

	// A fisheye's tiles as UTempoCamera::SyncTiles lays them out for the given initial split.
	TArray<FFisheyeTileLayout> ComputeSplit(const FTempoLensParameters& Params, const FIntPoint& SizeXY,
		double FOutput, int32 Feather, bool bSplitHorizontal, bool bSplitVertical)
	{
		const TUniquePtr<FLensModel> Model = CreateLensModel(Params, 0.0, 0.0);
		FIntPoint AtlasSize;
		return ComputeFisheyeTileLayouts(*Model, FOutput, SizeXY, Params.GetClampedPrincipalPoint(), Feather,
			bSplitHorizontal, bSplitVertical, AtlasSize);
	}

	// Top/bottom tiles of a tall fisheye split vertically.
	TArray<FFisheyeTileLayout> ComputeVerticalSplit(const FTempoLensParameters& Params, const FIntPoint& SizeXY,
		double FOutput, int32 Feather)
	{
		return ComputeSplit(Params, SizeXY, FOutput, Feather, /*bSplitHorizontal=*/ false, /*bSplitVertical=*/ true);
	}

	FDistortionRenderConfig TileRenderConfig(const FTempoLensParameters& Params, const FFisheyeTileLayout& Layout, double FOutput)
	{
		const FFisheyeTileAim& Aim = Layout.Aim;
		const TUniquePtr<FLensModel> TileModel = CreateLensModel(Params, Aim.YawDeg, Aim.PitchDeg, Aim.AxisShiftXRd, Aim.AxisShiftYRd);
		return TileModel->ComputeRenderConfig(Layout.CoveredSizeXY, FOutput, FVector2D::ZeroVector);
	}

	double MaxTan(const FDistortionRenderConfig& Config)
	{
		return FMath::Max(FMath::Max(-Config.TanLeft, Config.TanRight), FMath::Max(-Config.TanTop, Config.TanBottom));
	}
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FTempoLensKannalaBrandtDomainTest,
	"Tempo.Sensors.LensModels.KannalaBrandtDomain", TempoLensTestFlags)
bool FTempoLensKannalaBrandtDomainTest::RunTest(const FString& Parameters)
{
	auto Near = [this](const TCHAR* What, double A, double B, double Tol = LensTol)
	{
		if (!FMath::IsNearlyEqual(A, B, Tol))
		{
			AddError(FString::Printf(TEXT("%s: expected %.8f, got %.8f"), What, B, A));
		}
	};

	const FTempoLensParameters Seed = MakeSeedFisheyeLens(FVector2D::ZeroVector);
	const double K1 = Seed.K1, K2 = Seed.K2, K3 = Seed.K3, K4 = Seed.K4;

	// A monotonic polynomial's branch runs to the PI cap.
	{
		double ThetaMax = 0.0, ThetaDMax = 0.0;
		FKannalaBrandtDistortion::ComputeMaxTheta(0.0, 0.0, 0.0, 0.0, ThetaMax, ThetaDMax);
		Near(TEXT("KB equidistant ThetaMax"), ThetaMax, UE_DOUBLE_PI);
		Near(TEXT("KB equidistant ThetaDMax"), ThetaDMax, UE_DOUBLE_PI);
	}

	// The seed's branch ends where its slope reaches zero.
	double ThetaMax = 0.0, ThetaDMax = 0.0;
	FKannalaBrandtDistortion::ComputeMaxTheta(K1, K2, K3, K4, ThetaMax, ThetaDMax);
	Near(TEXT("KB seed ThetaMax"), ThetaMax, 2.0081, 1e-3);
	Near(TEXT("KB seed ThetaDMax"), ThetaDMax, 1.6852, 1e-3);

	// Round trips hold all the way up the branch, including close to the peak where the slope vanishes.
	for (const double Theta : { 0.1, 1.0, 1.5, 1.9, 2.0 })
	{
		double ThetaBack = 0.0;
		const bool bOk = FKannalaBrandtDistortion::SolveInverseDistortion(
			FKannalaBrandtDistortion::SolveDistortion(Theta, K1, K2, K3, K4), K1, K2, K3, K4, ThetaMax, ThetaDMax, ThetaBack);
		TestTrue(*FString::Printf(TEXT("KB seed inverse in domain at theta=%.2f"), Theta), bOk);
		Near(*FString::Printf(TEXT("KB seed round trip at theta=%.2f"), Theta), ThetaBack, Theta, 1e-6);
	}

	// Beyond the peak there is no physical inverse: the solve reports it, and the distortion map gets
	// the sentinel instead of a spurious root's scene content.
	for (const double ThetaD : { ThetaDMax, 1.70, 1.7239, 2.5 })
	{
		double Theta = 0.0;
		TestFalse(*FString::Printf(TEXT("KB seed inverse rejects theta_d=%.4f"), ThetaD),
			FKannalaBrandtDistortion::SolveInverseDistortion(ThetaD, K1, K2, K3, K4, ThetaMax, ThetaDMax, Theta));
		const FKannalaBrandtDistortion KB(K1, K2, K3, K4, 0.0, 0.0);
		FVector2D Render;
		TestFalse(*FString::Printf(TEXT("KB seed TryOutputToRender rejects theta_d=%.4f"), ThetaD),
			KB.TryOutputToRender(ThetaD * 0.6, ThetaD * 0.8, Render));
		TestTrue(*FString::Printf(TEXT("KB seed OutputToRender sentinel at theta_d=%.4f"), ThetaD),
			KB.OutputToRender(ThetaD * 0.6, ThetaD * 0.8).Equals(FVector2D(1e6, 1e6)));
	}

	// The lens at quarter resolution: 540x960 at 1277.85 px/rad / 4, which the camera splits
	// top/bottom, with its default 16 px feather. Every covered-rect corner lies beyond the peak.
	const FIntPoint SizeXY(540, 960);
	const double FOutput = 1277.85 / 4.0;
	constexpr int32 Feather = 16;
	const double MaxTanBound = FMath::Tan(FMath::DegreesToRadians(85.0));
	const double PromotionTan = FMath::Tan(FMath::DegreesToRadians(MaxFisheyeTileFrustumHalfAngleDeg));

	// The top/bottom split keeps two tiles, each aimed straight up or down the image with a frustum
	// that opens ~66 degrees to its widest side.
	const TArray<FFisheyeTileLayout> Centered = ComputeVerticalSplit(Seed, SizeXY, FOutput, Feather);
	if (!TestEqual(TEXT("KB seed vertical split keeps two tiles"), Centered.Num(), 2))
	{
		return false;
	}
	TestEqual(TEXT("KB seed top tile covers from the image origin"), Centered[0].CoveredOffset, FIntPoint::ZeroValue);
	TestEqual(TEXT("KB seed bottom tile covers to the image corner"), Centered[1].CoveredOffset + Centered[1].CoveredSizeXY, SizeXY);
	Near(TEXT("KB seed top tile aims straight up the image"), Centered[0].Aim.YawDeg, 0.0, 1e-9);
	Near(TEXT("KB seed bottom tile aims straight down the image"), Centered[1].Aim.YawDeg, 0.0, 1e-9);
	Near(TEXT("KB seed top/bottom pitches mirror"), Centered[0].Aim.PitchDeg, -Centered[1].Aim.PitchDeg, 1e-9);
	Near(TEXT("KB seed top tile pitch"), Centered[0].Aim.PitchDeg, 52.5, 0.1);
	Near(TEXT("KB seed top tile frustum half-angle"), Centered[0].Aim.FrustumHalfAngleDeg, 65.7, 0.1);
	const FDistortionRenderConfig TopConfig = TileRenderConfig(Seed, Centered[0], FOutput);
	const FDistortionRenderConfig BottomConfig = TileRenderConfig(Seed, Centered[1], FOutput);
	Near(TEXT("KB seed top tile frustum is as wide as its aim reports"),
		MaxTan(TopConfig), FMath::Tan(FMath::DegreesToRadians(Centered[0].Aim.FrustumHalfAngleDeg)), 1e-6);
	Near(TEXT("KB seed top tile TanLeft == -TanRight"), TopConfig.TanLeft, -TopConfig.TanRight, 1e-9);
	Near(TEXT("KB seed top/bottom frustums mirror"), TopConfig.TanTop, -BottomConfig.TanBottom, 1e-9);

	// The aim does not depend on which way the image is turned: the same lens on a wide image splits
	// left/right into the transposed layout.
	{
		const FIntPoint WideSizeXY(SizeXY.Y, SizeXY.X);
		const TArray<FFisheyeTileLayout> Wide = ComputeSplit(Seed, WideSizeXY, FOutput, Feather,
			/*bSplitHorizontal=*/ true, /*bSplitVertical=*/ false);
		if (TestEqual(TEXT("KB seed horizontal split keeps two tiles"), Wide.Num(), 2))
		{
			Near(TEXT("KB seed left tile aim transposes the top tile's"), Wide[0].Aim.YawDeg, -Centered[0].Aim.PitchDeg, 1e-9);
			Near(TEXT("KB seed left tile stays level"), Wide[0].Aim.PitchDeg, 0.0, 1e-9);
			Near(TEXT("KB seed left tile frustum half-angle transposes"),
				Wide[0].Aim.FrustumHalfAngleDeg, Centered[0].Aim.FrustumHalfAngleDeg, 1e-9);
			const FDistortionRenderConfig LeftConfig = TileRenderConfig(Seed, Wide[0], FOutput);
			Near(TEXT("KB seed left tile TanLeft transposes the top tile's TanTop"), LeftConfig.TanLeft, TopConfig.TanTop, 1e-9);
			Near(TEXT("KB seed left tile TanRight transposes the top tile's TanBottom"), LeftConfig.TanRight, TopConfig.TanBottom, 1e-9);
			Near(TEXT("KB seed left tile TanBottom transposes the top tile's TanRight"), LeftConfig.TanBottom, TopConfig.TanRight, 1e-9);
		}
	}

	// A tile aimed where its outer corners fall behind its camera (here ~93 degrees from the aim) has
	// no frustum that covers the pixels approaching them, so those sides open to the cap.
	{
		const TUniquePtr<FLensModel> Model = CreateLensModel(Seed, 0.0, 0.0);
		constexpr double PoorPitchDeg = 24.8;
		double AxisDx = 0.0;
		double AxisDy = 0.0;
		Model->YawPitchDegToPixelOffset(0.0, PoorPitchDeg, FOutput, AxisDx, AxisDy);
		const int32 TopCoveredH = SizeXY.Y / 2 + Feather;
		const double TopPixelCenterDy = TopCoveredH * 0.5 - SizeXY.Y * 0.5;
		const TUniquePtr<FLensModel> TileModel = CreateLensModel(Seed, 0.0, PoorPitchDeg, AxisDx / FOutput, (AxisDy - TopPixelCenterDy) / FOutput);
		const FDistortionRenderConfig Config = TileModel->ComputeRenderConfig(FIntPoint(SizeXY.X, TopCoveredH), FOutput, FVector2D::ZeroVector);
		Near(TEXT("KB seed poorly aimed tile opens left to the cap"), Config.TanLeft, -MaxTanBound, 1e-9);
		Near(TEXT("KB seed poorly aimed tile opens right to the cap"), Config.TanRight, MaxTanBound, 1e-9);
		Near(TEXT("KB seed poorly aimed tile opens top to the cap"), Config.TanTop, -MaxTanBound, 1e-9);
		TestTrue(TEXT("KB seed poorly aimed tile bottom stays tight"), Config.TanBottom < 1.0);
	}

	// Quadrants of the same lens mirror each other.
	{
		const TArray<FFisheyeTileLayout> Quadrants = ComputeSplit(Seed, SizeXY, FOutput, Feather,
			/*bSplitHorizontal=*/ true, /*bSplitVertical=*/ true);
		if (!TestEqual(TEXT("KB seed quadrant split"), Quadrants.Num(), 4))
		{
			return false;
		}
		TestEqual(TEXT("KB seed TL quadrant covers from the image origin"), Quadrants[0].CoveredOffset, FIntPoint::ZeroValue);
		TestEqual(TEXT("KB seed BR quadrant covers to the image corner"), Quadrants[3].CoveredOffset + Quadrants[3].CoveredSizeXY, SizeXY);
		Near(TEXT("KB seed quadrant yaws mirror"), Quadrants[0].Aim.YawDeg, -Quadrants[1].Aim.YawDeg, 1e-9);
		Near(TEXT("KB seed quadrant pitches mirror"), Quadrants[0].Aim.PitchDeg, -Quadrants[2].Aim.PitchDeg, 1e-9);
		Near(TEXT("KB seed top quadrants share pitch"), Quadrants[0].Aim.PitchDeg, Quadrants[1].Aim.PitchDeg, 1e-9);
		TestTrue(TEXT("KB seed TL quadrant aims up and left"), Quadrants[0].Aim.PitchDeg > 10.0 && Quadrants[0].Aim.YawDeg < -10.0);
		TArray<FDistortionRenderConfig> Configs;
		for (const FFisheyeTileLayout& Layout : Quadrants)
		{
			const FDistortionRenderConfig& Config = Configs.Add_GetRef(TileRenderConfig(Seed, Layout, FOutput));
			TestTrue(TEXT("KB seed quadrant frustum is narrower than the half tiles'"), MaxTan(Config) < MaxTan(TopConfig));
		}
		Near(TEXT("KB seed TL/TR frustums mirror"), Configs[0].TanLeft, -Configs[1].TanRight, 1e-9);
		Near(TEXT("KB seed TL/BL frustums mirror"), Configs[0].TanTop, -Configs[2].TanBottom, 1e-9);
	}

	// A milder lens keeps the top/bottom split too: equidistant at 100 degrees HFOV on the same image
	// opens ~60 degrees.
	FTempoLensParameters Equidistant = MakeSeedFisheyeLens(FVector2D::ZeroVector);
	Equidistant.K1 = Equidistant.K2 = Equidistant.K3 = Equidistant.K4 = 0.0f;
	const auto EquidistantFOutput = [&SizeXY](double HFOVDeg)
	{
		return (SizeXY.X / 2.0) / FMath::DegreesToRadians(HFOVDeg / 2.0);
	};
	{
		const double MildFOutput = EquidistantFOutput(100.0);
		const TArray<FFisheyeTileLayout> Halves = ComputeVerticalSplit(Equidistant, SizeXY, MildFOutput, Feather);
		if (TestEqual(TEXT("KB mild vertical split keeps two tiles"), Halves.Num(), 2))
		{
			const FDistortionRenderConfig Config = TileRenderConfig(Equidistant, Halves[0], MildFOutput);
			Near(TEXT("KB mild top tile TanLeft == -TanRight"), Config.TanLeft, -Config.TanRight, 1e-9);
			TestTrue(TEXT("KB mild top tile frustum is narrower than the seed's"), MaxTan(Config) < MaxTan(TopConfig));
		}
	}

	// A wider one does not: at 130 degrees HFOV each half tile's frustum would open ~79 degrees, past
	// the promotion limit, so the layout becomes quadrants, each well inside it.
	{
		const double WideFOutput = EquidistantFOutput(130.0);
		const TUniquePtr<FLensModel> Model = CreateLensModel(Equidistant, 0.0, 0.0);
		const int32 TopCoveredH = SizeXY.Y / 2 + Feather;
		const FFisheyeTileAim HalfAim = ComputeFisheyeTileAim(*Model, WideFOutput,
			-SizeXY.X * 0.5, SizeXY.X * 0.5, -SizeXY.Y * 0.5, TopCoveredH - SizeXY.Y * 0.5, 0.0, TopCoveredH * 0.5 - SizeXY.Y * 0.5);
		TestTrue(TEXT("KB wide half tile is past the promotion limit"), HalfAim.FrustumHalfAngleDeg >= MaxFisheyeTileFrustumHalfAngleDeg);
		TestTrue(TEXT("KB wide half tile is still in front of its camera"), HalfAim.FrustumHalfAngleDeg < 85.0);

		const TArray<FFisheyeTileLayout> Promoted = ComputeVerticalSplit(Equidistant, SizeXY, WideFOutput, Feather);
		if (TestEqual(TEXT("KB wide vertical split promoted to quadrants"), Promoted.Num(), 4))
		{
			for (const FFisheyeTileLayout& Layout : Promoted)
			{
				TestTrue(TEXT("KB wide quadrant is inside the promotion limit"), Layout.Aim.FrustumHalfAngleDeg < MaxFisheyeTileFrustumHalfAngleDeg);
				TestTrue(TEXT("KB wide quadrant frustum is inside the promotion limit"), MaxTan(TileRenderConfig(Equidistant, Layout, WideFOutput)) < PromotionTan);
			}
			Near(TEXT("KB wide quadrant yaws mirror"), Promoted[0].Aim.YawDeg, -Promoted[1].Aim.YawDeg, 1e-9);
			Near(TEXT("KB wide quadrant pitches mirror"), Promoted[0].Aim.PitchDeg, -Promoted[2].Aim.PitchDeg, 1e-9);
		}
	}

	// A quadrant of a square image maps to itself when the image is transposed, so its aim lies on
	// the diagonal, and stays there under round-off in FOutput.
	{
		const FIntPoint SquareXY(800, 800);
		const double SquareFOutput = (SquareXY.X / 2.0) / FMath::DegreesToRadians(75.0);
		for (const double Scale : { 1.0, 1.0 + 1e-9, 1.0 - 1e-9 })
		{
			const TArray<FFisheyeTileLayout> Square = ComputeSplit(Equidistant, SquareXY, SquareFOutput * Scale, Feather,
				/*bSplitHorizontal=*/ true, /*bSplitVertical=*/ true);
			if (TestEqual(TEXT("KB square quadrant split"), Square.Num(), 4))
			{
				const double YawRad = FMath::DegreesToRadians(Square[0].Aim.YawDeg);
				const double PitchRad = FMath::DegreesToRadians(Square[0].Aim.PitchDeg);
				Near(*FString::Printf(TEXT("KB square TL quadrant aims along the diagonal (scale %.9f)"), Scale),
					FMath::Sin(YawRad) * FMath::Cos(PitchRad), -FMath::Sin(PitchRad), 1e-9);
				TestTrue(TEXT("KB square TL quadrant aims up and left"), Square[0].Aim.PitchDeg > 10.0 && Square[0].Aim.YawDeg < -10.0);
			}
		}
	}

	// The seed's real principal point; a 1e-9 relative change in FOutput (as float FOV round-off
	// produces) must barely move the aims. An unguarded Newton solve at these corners jumps between
	// spurious roots and moves the aims by tens of degrees. Corners just inside the peak, where the
	// inverse is steep, can still drift the aims smoothly (~1e-4 degrees per 1e-7 of FOutput) — far
	// below a jump.
	const FTempoLensParameters SeedOffCenter = MakeSeedFisheyeLens(
		FVector2D((1060.8 - 1080.0) / 2160.0, (1923.54 - 1920.0) / 3840.0));
	const TArray<FFisheyeTileLayout> Base = ComputeVerticalSplit(SeedOffCenter, SizeXY, FOutput, Feather);
	for (const double Scale : { 1.0 + 1e-9, 1.0 - 1e-9, 1.0 + 1e-7 })
	{
		const TArray<FFisheyeTileLayout> Perturbed = ComputeVerticalSplit(SeedOffCenter, SizeXY, FOutput * Scale, Feather);
		if (!TestEqual(*FString::Printf(TEXT("KB seed tile count stable (scale %.9f)"), Scale), Perturbed.Num(), Base.Num()))
		{
			continue;
		}
		for (int32 I = 0; I < Base.Num(); ++I)
		{
			Near(*FString::Printf(TEXT("KB seed tile %d yaw stable (scale %.9f)"), I, Scale), Perturbed[I].Aim.YawDeg, Base[I].Aim.YawDeg, 1e-2);
			Near(*FString::Printf(TEXT("KB seed tile %d pitch stable (scale %.9f)"), I, Scale), Perturbed[I].Aim.PitchDeg, Base[I].Aim.PitchDeg, 1e-2);
		}
	}
	if (TestEqual(TEXT("KB seed off-center split keeps two tiles"), Base.Num(), 2))
	{
		Near(TEXT("KB seed off-center pitches near mirror"), Base[0].Aim.PitchDeg, -Base[1].Aim.PitchDeg, 1.0);
		Near(TEXT("KB seed off-center yaws match"), Base[0].Aim.YawDeg, Base[1].Aim.YawDeg, 0.1);
	}

	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FTempoLensEquidistantTest,
	"Tempo.Sensors.LensModels.Equidistant", TempoLensTestFlags)
bool FTempoLensEquidistantTest::RunTest(const FString& Parameters)
{
	auto Near = [this](const TCHAR* What, double A, double B, double Tol = LensTol)
	{
		if (!FMath::IsNearlyEqual(A, B, Tol))
		{
			AddError(FString::Printf(TEXT("%s: expected %.8f, got %.8f"), What, B, A));
		}
	};

	const FEquidistantDistortion Eq;

	// Origin maps to origin.
	const FVector2D Origin = Eq.OutputToRender(0.0, 0.0);
	Near(TEXT("Equidistant origin X"), Origin.X, 0.0);
	Near(TEXT("Equidistant origin Y"), Origin.Y, 0.0);

	// Along the horizontal axis (elevation 0): RenderX = tan(azimuth), RenderY = 0.
	const FVector2D Horiz = Eq.OutputToRender(0.2, 0.0);
	Near(TEXT("Equidistant horiz X = tan(az)"), Horiz.X, FMath::Tan(0.2));
	Near(TEXT("Equidistant horiz Y = 0"), Horiz.Y, 0.0);

	// Along the vertical axis (azimuth 0): RenderY = tan(elevation) * sec(0) = tan(elevation).
	const FVector2D Vert = Eq.OutputToRender(0.0, 0.15);
	Near(TEXT("Equidistant vert X = 0"), Vert.X, 0.0);
	Near(TEXT("Equidistant vert Y = tan(el)"), Vert.Y, FMath::Tan(0.15));

	// The render frustum is symmetric about the optical axis.
	const FDistortionRenderConfig Config = Eq.ComputeRenderConfig(FIntPoint(800, 600), 300.0, FVector2D::ZeroVector);
	Near(TEXT("Equidistant TanLeft == -TanRight"), Config.TanLeft, -Config.TanRight);
	Near(TEXT("Equidistant TanTop == -TanBottom"), Config.TanTop, -Config.TanBottom);

	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FTempoLensDoubleSphereTest,
	"Tempo.Sensors.LensModels.DoubleSphere", TempoLensTestFlags)
bool FTempoLensDoubleSphereTest::RunTest(const FString& Parameters)
{
	auto Near = [this](const TCHAR* What, double A, double B, double Tol = LensTol)
	{
		if (!FMath::IsNearlyEqual(A, B, Tol))
		{
			AddError(FString::Printf(TEXT("%s: expected %.8f, got %.8f"), What, B, A));
		}
	};

	// Xi=0, Alpha=0 reduces Double Sphere to a pinhole projection: (x, y, z) -> (x/z, y/z).
	{
		double Mx = 0.0, My = 0.0;
		const bool bOk = FDoubleSphereDistortion::ProjectRay(0.3, 0.2, 1.0, 0.0, 0.0, Mx, My);
		TestTrue(TEXT("DS pinhole ProjectRay succeeds"), bOk);
		Near(TEXT("DS pinhole Mx = x/z"), Mx, 0.3);
		Near(TEXT("DS pinhole My = y/z"), My, 0.2);
	}

	// RadialProject(0) == 0 for any parameters.
	Near(TEXT("DS RadialProject(0) == 0"), FDoubleSphereDistortion::RadialProject(0.0, -0.2, 0.6), 0.0);

	// Project then unproject returns a ray parallel to the original (closed-form inverse).
	auto CheckRoundTrip = [&](double X, double Y, double Z, double Xi, double Alpha)
	{
		double Mx = 0.0, My = 0.0;
		if (!FDoubleSphereDistortion::ProjectRay(X, Y, Z, Xi, Alpha, Mx, My))
		{
			AddError(FString::Printf(TEXT("DS ProjectRay failed for ray (%.2f,%.2f,%.2f)"), X, Y, Z));
			return;
		}
		double Ux = 0.0, Uy = 0.0, Uz = 0.0;
		if (!FDoubleSphereDistortion::UnprojectPoint(Mx, My, Xi, Alpha, Ux, Uy, Uz))
		{
			AddError(FString::Printf(TEXT("DS UnprojectPoint failed for (%.4f,%.4f)"), Mx, My));
			return;
		}
		// Compare normalized directions.
		const FVector In = FVector(X, Y, Z).GetSafeNormal();
		const FVector Out = FVector(Ux, Uy, Uz).GetSafeNormal();
		if (!In.Equals(Out, LensTol))
		{
			AddError(FString::Printf(TEXT("DS round trip direction mismatch: in %s out %s (Xi=%.2f Alpha=%.2f)"),
				*In.ToString(), *Out.ToString(), Xi, Alpha));
		}
	};

	CheckRoundTrip(0.3, 0.2, 1.0, 0.0, 0.0);   // pinhole-equivalent
	CheckRoundTrip(0.3, 0.1, 1.0, -0.2, 0.6);  // genuine double sphere
	CheckRoundTrip(-0.25, 0.2, 1.0, 0.1, 0.4); // negative azimuth

	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FTempoLensSolveFOVTest,
	"Tempo.Sensors.LensModels.SolveFOVForFocalLength", TempoLensTestFlags)
bool FTempoLensSolveFOVTest::RunTest(const FString& Parameters)
{
	const FIntPoint SizeXY(1920, 1080);
	auto Lens = [](ETempoLensModel Model)
	{
		FTempoLensParameters Params;
		Params.LensModel = Model;
		return Params;
	};
	auto Focal = [&SizeXY](const FTempoLensParameters& Params, double FOV)
	{
		return CreateLensModel(Params, 0.0, 0.0)->ComputeFOutputForFullImage(SizeXY, FOV);
	};

	FTempoLensParameters BrownConrady = Lens(ETempoLensModel::BrownConrady);
	BrownConrady.K1 = -0.05f;
	BrownConrady.K2 = 0.01f;
	FTempoLensParameters Rational = Lens(ETempoLensModel::Rational);
	Rational.K1 = 0.1f;
	Rational.K4 = 0.05f;
	FTempoLensParameters KannalaBrandt = Lens(ETempoLensModel::KannalaBrandt);
	KannalaBrandt.K1 = 0.02f;
	KannalaBrandt.K2 = -0.005f;
	FTempoLensParameters DoubleSphere = Lens(ETempoLensModel::DoubleSphere);
	DoubleSphere.Xi = -0.2f;
	DoubleSphere.Alpha = 0.6f;
	FTempoLensParameters Barrel = Lens(ETempoLensModel::BrownConrady);
	Barrel.K1 = -0.3f;
	// A unit sphere: r_d = sin(theta), so the focal length falls to 180 degrees, then rises again.
	FTempoLensParameters UnitSphere = Lens(ETempoLensModel::DoubleSphere);
	UnitSphere.Xi = 0.0f;
	UnitSphere.Alpha = 1.0f;

	auto RendersExceptCorners = [&SizeXY](const FTempoLensParameters& Params, double FOV)
	{
		return !FindFOVProblems(Params, SizeXY, FOV).ContainsByPredicate([](const FTempoFOVProblem& Problem) { return !Problem.bCornersOnly; });
	};

	// Every solution realizes the focal length, renders (if not always its corners), and lies where the focal length still falls.
	auto CheckSolution = [&](const TCHAR* Name, const FTempoLensParameters& Params, double FocalLength, double FOV)
	{
		const double Solved = Focal(Params, FOV);
		if (!FMath::IsNearlyEqual(Solved, FocalLength, FocalLength * 1e-5))
		{
			AddError(FString::Printf(TEXT("%s: FOV %.6f gives focal %.6f, not %.6f"), Name, FOV, Solved, FocalLength));
		}
		if (!RendersExceptCorners(Params, FOV))
		{
			AddError(FString::Printf(TEXT("%s: FOV %.6f for focal %.6f doesn't render"), Name, FOV, FocalLength));
		}
		if (!(Focal(Params, FOV - 1e-3) > Solved))
		{
			AddError(FString::Printf(TEXT("%s: FOV %.6f for focal %.6f is past the physical branch"), Name, FOV, FocalLength));
		}
	};

	for (const TPair<const TCHAR*, FTempoLensParameters>& Case : TArray<TPair<const TCHAR*, FTempoLensParameters>>{
		{ TEXT("Pinhole"), Lens(ETempoLensModel::Pinhole) }, { TEXT("BrownConrady"), BrownConrady },
		{ TEXT("Rational"), Rational }, { TEXT("KannalaBrandt"), KannalaBrandt }, { TEXT("DoubleSphere"), DoubleSphere },
		{ TEXT("Barrel"), Barrel }, { TEXT("UnitSphere"), UnitSphere } })
	{
		// Round trip from FOVs every lens renders cleanly.
		for (const double FOV : { 30.0, 60.0 })
		{
			const double FocalLength = Focal(Case.Value, FOV);
			double Solved = 0.0;
			if (!SolveFOVForFocalLength(Case.Value, SizeXY, FocalLength, Solved))
			{
				AddError(FString::Printf(TEXT("%s: no FOV found for the focal length of FOV %.1f"), Case.Key, FOV));
				continue;
			}
			TestNearlyEqual(*FString::Printf(TEXT("%s FOV %.1f round trip"), Case.Key, FOV), Solved, FOV, 1e-3);
			CheckSolution(Case.Key, Case.Value, FocalLength, Solved);
		}
		// Any focal length the lens produces at any FOV, on or off its physical branch, either solves
		// onto the branch or is rejected.
		for (double FOV = 1.0; FOV < 240.0; FOV += 1.0)
		{
			const double FocalLength = Focal(Case.Value, FOV);
			double Solved = 0.0;
			if (FocalLength > 0.0 && SolveFOVForFocalLength(Case.Value, SizeXY, FocalLength, Solved))
			{
				CheckSolution(Case.Key, Case.Value, FocalLength, Solved);
			}
		}
	}

	double Solved = 0.0;
	// K1 = -0.3's focal length bottoms out near 93 degrees, where the lens folds back, and rises again
	// past it. It renders cleanly only to about 85; beyond that its corners can't be inverted.
	TestFalse(TEXT("Barrel: focal length below the branch's minimum"), SolveFOVForFocalLength(Barrel, SizeXY, 0.99 * Focal(Barrel, 93.0), Solved));
	TestTrue(TEXT("Barrel: focal length just past the fold solves"), SolveFOVForFocalLength(Barrel, SizeXY, Focal(Barrel, 95.0), Solved));
	TestTrue(TEXT("Barrel: focal length just past the fold solves before it"), Solved < 93.0);
	TestTrue(TEXT("Barrel: focal length reachable on both branches solves"), SolveFOVForFocalLength(Barrel, SizeXY, Focal(Barrel, 115.0), Solved));
	TestTrue(TEXT("Barrel: focal length reachable on both branches solves below the fold"), Solved < 85.0);
	// Between 85 and 93 degrees the image renders but its corners can't be inverted; the calibration is still realized.
	TestTrue(TEXT("Barrel: focal length with uninvertible corners solves"), SolveFOVForFocalLength(Barrel, SizeXY, Focal(Barrel, 89.0), Solved));
	TestNearlyEqual(TEXT("Barrel: focal length with uninvertible corners solves to its FOV"), Solved, 89.0, 1e-3);

	// The unit sphere's focal length at 240 degrees is also its focal length at 120, on the physical branch.
	TestTrue(TEXT("UnitSphere: focal length of 240 degrees solves"), SolveFOVForFocalLength(UnitSphere, SizeXY, Focal(UnitSphere, 240.0), Solved));
	TestNearlyEqual(TEXT("UnitSphere: focal length of 240 degrees solves to 120"), Solved, 120.0, 1e-3);
	TestFalse(TEXT("UnitSphere: focal length below its minimum"), SolveFOVForFocalLength(UnitSphere, SizeXY, 0.99 * Focal(UnitSphere, 180.0), Solved));

	// Double Sphere with alpha = 0 and xi = -0.5 has no projection at 60 degrees off axis: no focal length there.
	FTempoLensParameters Singular = Lens(ETempoLensModel::DoubleSphere);
	Singular.Xi = -0.5f;
	Singular.Alpha = 0.0f;
	TestTrue(TEXT("DoubleSphere: no focal length where the projection is singular"), Focal(Singular, 120.0) <= 0.0);

	// A portrait fisheye at quarter resolution: its K1-K4 peak at theta_d 1.685, inside the
	// image (the farthest corner is at 1.733). The corners render as out-of-domain; the calibration still holds.
	{
		const FIntPoint PortraitXY(540, 960);
		FTempoLensParameters Fisheye = Lens(ETempoLensModel::KannalaBrandt);
		Fisheye.K1 = 0.00585150048f;
		Fisheye.K2 = -0.0050607579f;
		Fisheye.K3 = -0.00198001581f;
		Fisheye.K4 = 0.000104815609f;
		Fisheye.PrincipalPoint = PrincipalPointFromPixels(PortraitXY, FVector2D(265.2, 480.885));
		const double FocalLength = 319.4625;
		TestTrue(TEXT("Fisheye with uninvertible corners solves"), SolveFOVForFocalLength(Fisheye, PortraitXY, FocalLength, Solved));
		TestNearlyEqual(TEXT("Fisheye with uninvertible corners keeps its focal length"),
			CreateLensModel(Fisheye, 0.0, 0.0)->ComputeFOutputForFullImage(PortraitXY, Solved), FocalLength, FocalLength * 1e-5);
		const TArray<FTempoFOVProblem> Problems = FindFOVProblems(Fisheye, PortraitXY, Solved);
		TestTrue(TEXT("Fisheye with uninvertible corners is reported"), Problems.Num() == 1 && Problems[0].bCornersOnly);
	}

	// The principal point must lie inside the image.
	FTempoLensParameters OffCenter = Lens(ETempoLensModel::Pinhole);
	OffCenter.PrincipalPoint = FVector2D(0.6, 0.0);
	TestFalse(TEXT("Principal point outside the image"), SolveFOVForFocalLength(OffCenter, SizeXY, Focal(OffCenter, 60.0), Solved));

	// OpenCV's pixel convention: a centered principal point is ((W-1)/2, (H-1)/2).
	TestTrue(TEXT("PrincipalPointToPixels centered"),
		PrincipalPointToPixels(SizeXY, FVector2D::ZeroVector).Equals(FVector2D(959.5, 539.5), 1e-9));
	TestTrue(TEXT("PrincipalPointFromPixels inverts PrincipalPointToPixels"),
		PrincipalPointFromPixels(SizeXY, PrincipalPointToPixels(SizeXY, FVector2D(0.1, -0.2))).Equals(FVector2D(0.1, -0.2), 1e-9));

	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FTempoLensTileFrustumFitTest,
	"Tempo.Sensors.LensModels.TileFrustumFit", TempoLensTestFlags)
bool FTempoLensTileFrustumFitTest::RunTest(const FString& Parameters)
{
	auto Near = [this](const TCHAR* What, double A, double B, double Tol = LensTol)
	{
		TestNearlyEqual(What, A, B, Tol);
	};

	struct FCase
	{
		const TCHAR* Name;
		ETempoLensModel Model;
		FIntPoint SizeXY;
		double FOV;
		FVector2D PrincipalPoint;
		bool bSplitVertical;
		// UpsamplingFactor needed relative to the unfitted frustum.
		double MaxRatio;
		float Alpha = 0.55f;
	};
	TestTrue(TEXT("One tile is not fitted"), GetTileFrustumFit(true, 1) == ETempoTileFrustumFit::Bounding);
	TestTrue(TEXT("Two tiles are aimed"), GetTileFrustumFit(true, 2) == ETempoTileFrustumFit::Aimed);
	TestTrue(TEXT("Four tiles are skewed"), GetTileFrustumFit(true, 4) == ETempoTileFrustumFit::Skewed);
	TestTrue(TEXT("Two tiles can opt out"), GetTileFrustumFit(false, 2) == ETempoTileFrustumFit::Bounding);
	TestTrue(TEXT("Four tiles can opt out"), GetTileFrustumFit(false, 4) == ETempoTileFrustumFit::Bounding);

	const FCase Cases[] = {
		{TEXT("KB 160"), ETempoLensModel::KannalaBrandt, FIntPoint(800, 600), 160.0, FVector2D::ZeroVector, false, 0.93},
		{TEXT("KB 180 wide"), ETempoLensModel::KannalaBrandt, FIntPoint(1920, 1080), 180.0, FVector2D::ZeroVector, false, 0.89},
		{TEXT("KB 180 1920x1200"), ETempoLensModel::KannalaBrandt, FIntPoint(1920, 1200), 180.0, FVector2D::ZeroVector, false, 0.90},
		{TEXT("KB 180"), ETempoLensModel::KannalaBrandt, FIntPoint(800, 600), 180.0, FVector2D::ZeroVector, true, 0.84},
		{TEXT("KB 200"), ETempoLensModel::KannalaBrandt, FIntPoint(1920, 1080), 200.0, FVector2D::ZeroVector, true, 0.85},
		{TEXT("KB 180 off-center"), ETempoLensModel::KannalaBrandt, FIntPoint(800, 600), 180.0, FVector2D(0.075, -0.067), true, 0.92},
		{TEXT("DS 180"), ETempoLensModel::DoubleSphere, FIntPoint(1920, 1080), 180.0, FVector2D::ZeroVector, true, 0.84},
		// The lens is undefined at the image's corners.
		{TEXT("DS 180 clipped"), ETempoLensModel::DoubleSphere, FIntPoint(800, 600), 180.0, FVector2D::ZeroVector, true, 0.5, 0.6f},
		{TEXT("DS 160 clipped"), ETempoLensModel::DoubleSphere, FIntPoint(800, 600), 160.0, FVector2D::ZeroVector, false, 0.5, 0.7f},
	};

	// The UpsamplingFactor a tile needs, measured on output pixels the fit did not sample.
	const auto RequiredUpsampling = [](const FLensModel& Model, const FDistortionRenderConfig& Config, const FIntPoint& Size)
	{
		double Required = 0.0;
		const auto ToRenderPixels = [&](double X, double Y)
		{
			FVector2D Point;
			if (!Model.TryOutputToRender((X - 0.5 * Size.X) / Config.FOutput, (Y - 0.5 * Size.Y) / Config.FOutput, Point)
				|| !Config.RenderPointToFrustum(Point, Point))
			{
				return FVector2D(NAN, NAN);
			}
			return Point * FVector2D(Size.X / (Config.TanRight - Config.TanLeft), Size.Y / (Config.TanBottom - Config.TanTop));
		};
		for (int32 J = 0; J <= 40; ++J)
		{
			for (int32 I = 0; I <= 40; ++I)
			{
				const double X = 0.5 + (Size.X - 1.0) * I / 40;
				const double Y = 0.5 + (Size.Y - 1.0) * J / 40;
				const FVector2D PerX = ToRenderPixels(X + 0.5, Y) - ToRenderPixels(X - 0.5, Y);
				const FVector2D PerY = ToRenderPixels(X, Y + 0.5) - ToRenderPixels(X, Y - 0.5);
				const double Sum = PerX.SizeSquared() + PerY.SizeSquared();
				const double Det = FVector2D::CrossProduct(PerX, PerY);
				if (FMath::IsFinite(Sum))
				{
					Required = FMath::Max(Required, 1.0 / FMath::Sqrt(0.5 * (Sum - FMath::Sqrt(FMath::Max(0.0, Sum * Sum - 4.0 * Det * Det)))));
				}
			}
		}
		return Required;
	};

	for (const FCase& Case : Cases)
	{
		FTempoLensParameters Params;
		Params.LensModel = Case.Model;
		Params.Xi = -0.2f;
		Params.Alpha = Case.Alpha;
		Params.PrincipalPoint = Case.PrincipalPoint;
		const TUniquePtr<FLensModel> FullModel = CreateLensModel(Params, 0.0, 0.0);
		const double FOutput = FullModel->ComputeFOutputForFullImage(Case.SizeXY, Case.FOV);
		FIntPoint AtlasSize;
		const TArray<FFisheyeTileLayout> Layouts = ComputeFisheyeTileLayouts(*FullModel, FOutput, Case.SizeXY, Case.PrincipalPoint, 16,
			/*bSplitHorizontal=*/ true, Case.bSplitVertical, AtlasSize);

		double UnfittedRequired = 0.0;
		double FittedRequired = 0.0;
		TArray<double> Skews;
		for (const FFisheyeTileLayout& Layout : Layouts)
		{
			const FFisheyeTileAim& Aim = Layout.Aim;
			const TUniquePtr<FLensModel> Model = CreateLensModel(Params, Aim.YawDeg, Aim.PitchDeg, Aim.AxisShiftXRd, Aim.AxisShiftYRd);
			const FIntPoint Size = Layout.CoveredSizeXY;
			FDistortionRenderConfig Config = Model->ComputeRenderConfig(Size, FOutput, FVector2D::ZeroVector);
			UnfittedRequired = FMath::Max(UnfittedRequired, RequiredUpsampling(*Model, Config, Size));
			const FString Name = Case.Name;
			const FDistortionRenderConfig Unfitted = Config;
			TestFalse(*(Name + TEXT(" can be left alone")), FitTileFrustum(*Model, Size, GetTileFrustumFit(false, Layouts.Num()), Config));
			TestTrue(*(Name + TEXT(" is left alone")), Config.RenderRotation == Unfitted.RenderRotation && Config.Skew == 0.0
				&& Config.TanLeft == Unfitted.TanLeft && Config.TanRight == Unfitted.TanRight
				&& Config.TanTop == Unfitted.TanTop && Config.TanBottom == Unfitted.TanBottom);
			TestTrue(*(Name + TEXT(" is fitted")), FitTileFrustum(*Model, Size, GetTileFrustumFit(true, Layouts.Num()), Config));
			FittedRequired = FMath::Max(FittedRequired, RequiredUpsampling(*Model, Config, Size));
			Skews.Add(Config.Skew);

			// The frustum holds every output pixel.
			double Outside = 0.0;
			for (int32 J = 0; J <= 100; ++J)
			{
				for (int32 I = 0; I <= 100; ++I)
				{
					const FVector2D Output = FVector2D((I / 100.0 - 0.5) * Size.X, (J / 100.0 - 0.5) * Size.Y) / FOutput;
					FVector2D Point;
					if (!Model->TryOutputToRender(Output.X, Output.Y, Point))
					{
						continue;
					}
					const FVector AimRay(Point.X, Point.Y, 1.0);
					TestTrue(*(Name + TEXT(" sees every pixel")), Config.RenderPointToFrustum(Point, Point));
					Outside = FMath::Max(Outside, FMath::Max(
						FMath::Max(Config.TanLeft - Point.X, Point.X - Config.TanRight) / (Config.TanRight - Config.TanLeft),
						FMath::Max(Config.TanTop - Point.Y, Point.Y - Config.TanBottom) / (Config.TanBottom - Config.TanTop)));

					// The camera turned in Unreal's axes sees the same ray.
					const FVector RayUE = Config.GetRenderRotationUE().UnrotateVector(FVector(AimRay.Z, AimRay.X, -AimRay.Y));
					Near(*(Name + TEXT(" Unreal rotation, vertical")), -RayUE.Z / RayUE.X, Point.Y, 1e-6);
					Near(*(Name + TEXT(" Unreal rotation, horizontal")), (RayUE.Y - Config.Skew * RayUE.Z) / RayUE.X, Point.X, 1e-6);
				}
			}
			TestTrue(*FString::Printf(TEXT("%s holds the tile (%f outside)"), *Name, Outside), Outside < 1e-3);
		}
		AddInfo(FString::Printf(TEXT("%s needs UpsamplingFactor %.3f unfitted, %.3f fitted"), Case.Name, UnfittedRequired, FittedRequired));
		TestTrue(*FString::Printf(TEXT("%s needs less upsampling (%.3f of %.3f)"), Case.Name, FittedRequired, UnfittedRequired), FittedRequired < Case.MaxRatio * UnfittedRequired);
		if (Layouts.Num() == 2)
		{
			for (const double Skew : Skews)
			{
				Near(*FString::Printf(TEXT("%s stays upright"), Case.Name), Skew, 0.0, 1e-9);
			}
		}
		if (Case.PrincipalPoint.IsZero() && Skews.Num() == 4)
		{
			TestTrue(*FString::Printf(TEXT("%s is skewed"), Case.Name), FMath::Abs(Skews[0]) > 0.05);
			Near(TEXT("Left and right tiles mirror"), Skews[0], -Skews[1], 1e-6);
			Near(TEXT("Top and bottom tiles mirror"), Skews[0], -Skews[2], 1e-6);
			Near(TEXT("Opposite tiles match"), Skews[0], Skews[3], 1e-6);
		}
	}
	return true;
}

#endif // WITH_DEV_AUTOMATION_TESTS
