// Copyright Tempo Simulation, LLC. All Rights Reserved

#include "CoreMinimal.h"
#include "Misc/AutomationTest.h"

#include "TempoCarlaConversions.h"
#include "TempoMeasurements.h"

#if WITH_DEV_AUTOMATION_TESTS

namespace
{
	constexpr EAutomationTestFlags TestFlags = EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter;

	// How CARLA's clients read a depth pixel (carla.ColorConverter.Depth), in meters.
	double DecodeDepth(const FColor& Pixel)
	{
		return (Pixel.R + Pixel.G * 256.0 + Pixel.B * 65536.0) / 16777215.0 * 1000.0;
	}

	// A segment with every beam returning at Distance, at NumBeams azimuths evenly from FirstYaw (Unreal's
	// yaw, in degrees) and with channels at the given elevations (positive up, in degrees).
	TUniquePtr<FTempoLidarSegment> MakeSegment(double FirstYaw, double YawStep, int32 NumBeams, const TArray<double>& Elevations, float Distance, int32 ScanCount)
	{
		TUniquePtr<FTempoLidarSegment> Segment = MakeUnique<FTempoLidarSegment>();
		Segment->ScanCount = ScanCount;
		Segment->HorizontalBeams = NumBeams;
		Segment->VerticalBeams = Elevations.Num();
		const int32 Num = NumBeams * Elevations.Num();
		float* const DistanceData = Segment->Allocate<float>(ETempoLidarField::Distances, Num);
		float* const IntensityData = Segment->Allocate<float>(ETempoLidarField::Intensities, Num);
		float* const AzimuthData = Segment->Allocate<float>(ETempoLidarField::Azimuths, Num);
		float* const ElevationData = Segment->Allocate<float>(ETempoLidarField::Elevations, Num);
		for (int32 Beam = 0; Beam < NumBeams; ++Beam)
		{
			for (int32 Channel = 0; Channel < Elevations.Num(); ++Channel)
			{
				const int32 Index = Beam * Elevations.Num() + Channel;
				DistanceData[Index] = Distance;
				IntensityData[Index] = 0.25f;
				AzimuthData[Index] = static_cast<float>(-FMath::DegreesToRadians(FirstYaw + Beam * YawStep));
				ElevationData[Index] = static_cast<float>(FMath::DegreesToRadians(Elevations[Channel]));
			}
		}
		return Segment;
	}

	double YawOf(const TempoCarlaBridge::FLidarPoint& Point)
	{
		return FMath::RadiansToDegrees(FMath::Atan2(static_cast<double>(Point.Y), static_cast<double>(Point.X)));
	}
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FTempoCarlaDepthTest, "Tempo.CarlaBridge.Conversions.Depth", TestFlags)
bool FTempoCarlaDepthTest::RunTest(const FString& Parameters)
{
	for (const float Depth : { 0.0f, 0.1f, 1.0f, 12.345f, 255.9f, 999.99f, 1000.0f })
	{
		TestTrue(TEXT("Depth survives the encoding"), FMath::Abs(DecodeDepth(TempoCarlaBridge::EncodeDepth(Depth)) - Depth) < 1e-4);
	}
	TestTrue(TEXT("Beyond the range is the range"), TempoCarlaBridge::EncodeDepth(5000.0f) == FColor(255, 255, 255, 255));

	const float Depths[] = { 0.0f, 1.0f, 2.0f, 3.0f, 4.0f, 5.0f };
	TArray<FColor> Pixels;
	TempoCarlaBridge::EncodeDepthImage(Depths, 3, 2, Pixels);
	TestEqual(TEXT("One pixel for each depth"), Pixels.Num(), 6);
	TestTrue(TEXT("In the same order"), Pixels[4] == TempoCarlaBridge::EncodeDepth(4.0f));
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FTempoCarlaSweepTest, "Tempo.CarlaBridge.Conversions.SweepsCoverARotationOnce", TestFlags)
bool FTempoCarlaSweepTest::RunTest(const FString& Parameters)
{
	// Tick rates that divide the rotation evenly, with beams on the boundaries, and one that does not.
	for (const double TicksPerRotation : { 1.0, 2.0, 3.0, 7.0, 20.0 })
	{
		constexpr int32 NumBeams = 840;
		TArray<int32> TimesFired;
		TimesFired.SetNumZeroed(NumBeams);
		TempoCarlaBridge::FLidarSweep Sweep;
		for (int32 Tick = 0; Tick < static_cast<int32>(TicksPerRotation) * 5; ++Tick)
		{
			Sweep = TempoCarlaBridge::FLidarSweep::Make(Sweep.GetEnd(), 10.0, 360.0, 0.1 / TicksPerRotation);
			for (int32 Beam = 0; Beam < NumBeams; ++Beam)
			{
				TimesFired[Beam] += Sweep.GetOffset(static_cast<float>(-180.0 + Beam * 360.0 / NumBeams)).IsSet() ? 1 : 0;
			}
		}
		for (const int32 Times : TimesFired)
		{
			if (Times != 5)
			{
				AddError(FString::Printf(TEXT("A beam fired %d times in 5 rotations of %.0f ticks"), Times, TicksPerRotation));
				break;
			}
		}
	}

	const TempoCarlaBridge::FLidarSweep Long = TempoCarlaBridge::FLidarSweep::Make(90.0, 10.0, 120.0, 0.35);
	TestTrue(TEXT("A tick longer than a rotation has every beam"), Long.GetOffset(-60.0).IsSet() && Long.GetOffset(0.0).IsSet() && Long.GetOffset(59.0).IsSet());
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FTempoCarlaPointsTest, "Tempo.CarlaBridge.Conversions.LidarPoints", TestFlags)
bool FTempoCarlaPointsTest::RunTest(const FString& Parameters)
{
	// Three segments of a full circle, added out of order. The sweep is a quarter turn that starts at
	// the left (yaw -90), across the front.
	const TArray<double> Elevations = { 10.0, -30.0 };
	TempoCarlaBridge::FLidarSweep Sweep;
	Sweep.Start = 90.0;
	Sweep.Size = 180.0;
	TempoCarlaBridge::FLidarEffects Effects;
	Effects.AtmosphereAttenuationRate = 0.004f;
	TempoCarlaBridge::FLidarSweepBuilder Builder(2, Sweep, Effects);
	TestFalse(TEXT("Not done after one segment"), Builder.AddSegment(*MakeSegment(60.0, 10.0, 12, Elevations, 20.0f, 3)));
	TestFalse(TEXT("Not done after two"), Builder.AddSegment(*MakeSegment(-180.0, 10.0, 12, Elevations, 20.0f, 3)));
	TestTrue(TEXT("Done after three"), Builder.AddSegment(*MakeSegment(-60.0, 10.0, 12, Elevations, 20.0f, 3)));

	const TArray<TArray<TempoCarlaBridge::FLidarPoint>> Points = Builder.Finish();
	TestEqual(TEXT("Channels"), Points.Num(), 2);
	for (int32 Channel = 0; Channel < Points.Num(); ++Channel)
	{
		TestEqual(TEXT("Only the sweep's points"), Points[Channel].Num(), 18);
		for (int32 Index = 0; Index < Points[Channel].Num(); ++Index)
		{
			const TempoCarlaBridge::FLidarPoint& Point = Points[Channel][Index];
			TestTrue(TEXT("In firing order, left to right"), FMath::Abs(YawOf(Point) - (-90.0 + Index * 10.0)) < 1e-3);
			TestTrue(TEXT("At the channel's height"), FMath::Abs(Point.Z - 20.0 * FMath::Sin(FMath::DegreesToRadians(Elevations[Channel]))) < 1e-4);
			TestTrue(TEXT("At the distance"), FMath::Abs(FMath::Sqrt(Point.X * Point.X + Point.Y * Point.Y + Point.Z * Point.Z) - 20.0f) < 1e-4f);
			TestTrue(TEXT("With CARLA's intensity"), FMath::Abs(Point.Intensity - FMath::Exp(-0.08f)) < 1e-5f);
		}
	}
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FTempoCarlaPointsReferenceTest, "Tempo.CarlaBridge.Conversions.LidarPointsMatchReference", TestFlags)
bool FTempoCarlaPointsReferenceTest::RunTest(const FString& Parameters)
{
	using namespace TempoCarlaBridge;
	// Segments with holes, beams in either direction, seams and wraps inside a segment, and beams that are
	// not in order at all, against converting and sorting every return by itself.
	const TSharedRef<FLidarBeamTables> Tables = MakeShared<FLidarBeamTables>();
	FRandomStream Random(1);
	for (int32 Case = 0; Case < 48; ++Case)
	{
		const bool bReverse = Case % 2 != 0;
		const bool bJitter = Case % 4 >= 2;
		constexpr int32 NumBeams = 40;
		constexpr int32 NumSegments = 3;
		const TArray<double> Elevations = { 12.0, 3.0, -7.0, -25.0, -31.0 };
		const FLidarSweep Sweep = FLidarSweep::Make(Random.FRandRange(0.0f, 359.0f), 10.0, 360.0, Case % 3 == 0 ? 0.1 : 0.03);
		FLidarEffects Effects;
		Effects.AtmosphereAttenuationRate = 0.004f;

		struct FExpected
		{
			double Offset;
			FVector Position;
			float Intensity;
		};
		TArray<TArray<FExpected>> Expected;
		Expected.SetNum(Elevations.Num());
		FLidarSweepBuilder Builder(Elevations.Num(), Sweep, Effects, Tables);
		bool bDone = false;
		// Repeat patterns, so that some tables are found again.
		FRandomStream Jitter(Case % 8);
		for (const int32 SegmentIndex : { 2, 0, 1 })
		{
			const double Step = 120.0 / NumBeams;
			const double FirstYaw = -180.0 + SegmentIndex * 120.0;
			TUniquePtr<FTempoLidarSegment> Segment = bReverse
				? MakeSegment(FirstYaw + 120.0 - Step, -Step, NumBeams, Elevations, 1.0f, NumSegments)
				: MakeSegment(FirstYaw, Step, NumBeams, Elevations, 1.0f, NumSegments);
			float* const Distances = const_cast<float*>(Segment->Get<float>(ETempoLidarField::Distances));
			float* const Azimuths = const_cast<float*>(Segment->Get<float>(ETempoLidarField::Azimuths));
			const float* const SegmentElevations = Segment->Get<float>(ETempoLidarField::Elevations);
			for (int32 Index = 0; Index < NumBeams * Elevations.Num(); ++Index)
			{
				Distances[Index] = Random.GetFraction() < 0.2f ? 0.0f : Random.FRandRange(1.0f, 100.0f);
				if (bJitter)
				{
					Azimuths[Index] += Jitter.FRandRange(-0.2f, 0.2f);
				}
				const double Azimuth = -static_cast<double>(Azimuths[Index]);
				const TOptional<double> Offset = Sweep.GetOffset(FMath::RadiansToDegrees(Azimuth));
				if (Distances[Index] > 0.0f && Offset.IsSet())
				{
					const double Elevation = SegmentElevations[Index];
					const double Horizontal = Distances[Index] * FMath::Cos(Elevation);
					Expected[Index % Elevations.Num()].Add({ Offset.GetValue(),
						FVector(Horizontal * FMath::Cos(Azimuth), Horizontal * FMath::Sin(Azimuth), Distances[Index] * FMath::Sin(Elevation)),
						FMath::Exp(-Effects.AtmosphereAttenuationRate * Distances[Index]) });
				}
			}
			bDone = Builder.AddSegment(*Segment);
		}
		TestTrue(TEXT("Done after every segment"), bDone);

		const TArray<TArray<FLidarPoint>> Points = Builder.Finish();
		for (int32 Channel = 0; Channel < Elevations.Num(); ++Channel)
		{
			TArray<FExpected>& Reference = Expected[Channel];
			Reference.StableSort([](const FExpected& A, const FExpected& B) { return A.Offset < B.Offset; });
			bool bSame = Points[Channel].Num() == Reference.Num();
			for (int32 Index = 0; bSame && Index < Reference.Num(); ++Index)
			{
				const FLidarPoint& Point = Points[Channel][Index];
				bSame = FVector(Point.X, Point.Y, Point.Z).Equals(Reference[Index].Position, 5e-5) && Point.Intensity == Reference[Index].Intensity;
			}
			if (!bSame)
			{
				AddError(FString::Printf(TEXT("Case %d, channel %d differs from the reference (%d points for %d)"), Case, Channel, Points[Channel].Num(), Reference.Num()));
			}
		}
	}
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FTempoCarlaEffectsTest, "Tempo.CarlaBridge.Conversions.LidarEffects", TestFlags)
bool FTempoCarlaEffectsTest::RunTest(const FString& Parameters)
{
	constexpr int32 NumBeams = 20000;
	auto Run = [](const TempoCarlaBridge::FLidarEffects& Effects, float Distance = 10.0f)
	{
		TempoCarlaBridge::FLidarSweep Sweep;
		Sweep.Size = 360.0;
		TempoCarlaBridge::FLidarSweepBuilder Builder(1, Sweep, Effects);
		Builder.AddSegment(*MakeSegment(-180.0, 360.0 / NumBeams, NumBeams, { 0.0 }, Distance, 1));
		return Builder.Finish()[0];
	};

	TempoCarlaBridge::FLidarEffects None;
	TestEqual(TEXT("Nothing is dropped by default"), Run(None).Num(), NumBeams);
	TestEqual(TEXT("No return is no point"), Run(None, 0.0f).Num(), 0);

	TempoCarlaBridge::FLidarEffects General;
	General.DropOffGeneralRate = 0.45f;
	TestTrue(TEXT("The general rate"), FMath::Abs(Run(General).Num() / static_cast<double>(NumBeams) - 0.55) < 0.02);

	// Tempo's own intensity, 0.25 here, halfway to the limit.
	TempoCarlaBridge::FLidarEffects ByIntensity;
	ByIntensity.bUseCarlaIntensity = false;
	ByIntensity.DropOffIntensityLimit = 0.5f;
	ByIntensity.DropOffAtZeroIntensity = 0.4f;
	const TArray<TempoCarlaBridge::FLidarPoint> Dropped = Run(ByIntensity);
	TestTrue(TEXT("The rate by intensity"), FMath::Abs(Dropped.Num() / static_cast<double>(NumBeams) - 0.8) < 0.02);
	TestTrue(TEXT("Tempo's intensity"), Dropped[0].Intensity == 0.25f);
	ByIntensity.DropOffIntensityLimit = 0.2f;
	TestEqual(TEXT("Nothing above the limit"), Run(ByIntensity).Num(), NumBeams);

	TempoCarlaBridge::FLidarEffects Noise;
	Noise.NoiseStdDev = 0.1f;
	double Sum = 0.0, SumSquares = 0.0;
	for (const TempoCarlaBridge::FLidarPoint& Point : Run(Noise))
	{
		const double Error = FMath::Sqrt(Point.X * Point.X + Point.Y * Point.Y + Point.Z * Point.Z) - 10.0;
		Sum += Error;
		SumSquares += Error * Error;
	}
	TestTrue(TEXT("Noise has no bias"), FMath::Abs(Sum / NumBeams) < 0.005);
	TestTrue(TEXT("Noise has its deviation"), FMath::Abs(FMath::Sqrt(SumSquares / NumBeams) - 0.1) < 0.005);
	TestTrue(TEXT("A seed repeats"), Run(Noise)[7].X == Run(Noise)[7].X);
	TempoCarlaBridge::FLidarEffects OtherSeed = Noise;
	OtherSeed.Seed = 1;
	TestTrue(TEXT("Another differs"), Run(Noise)[7].X != Run(OtherSeed)[7].X);
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FTempoCarlaLabelEncodingTest, "Tempo.CarlaBridge.Labels.Encoding", TestFlags)
bool FTempoCarlaLabelEncodingTest::RunTest(const FString& Parameters)
{
	const uint8 Labels[] = { 0, 14, 255, 7 };
	TStaticArray<uint8, 256> ClassOfLabel(InPlace, 0);
	ClassOfLabel[0] = 11;
	ClassOfLabel[14] = 14;
	ClassOfLabel[255] = 29;
	TArray<FColor> Pixels;
	TempoCarlaBridge::EncodeLabelImage(Labels, 2, 2, ClassOfLabel, Pixels);
	TestTrue(TEXT("the class in red, opaque"), Pixels == TArray<FColor>({ FColor(11, 0, 0), FColor(14, 0, 0), FColor(29, 0, 0), FColor(0, 0, 0) }));
	return true;
}

#endif
