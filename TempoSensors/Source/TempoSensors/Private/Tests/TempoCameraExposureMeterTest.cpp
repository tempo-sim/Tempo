// Copyright Tempo Simulation, LLC. All Rights Reserved

#include "TempoCameraExposureMeter.h"

#include "Curves/CurveFloat.h"
#include "Misc/AutomationTest.h"
#include "UObject/Package.h"

// Pure unit tests for the camera light meter's reduction of a read-back histogram to the engine's
// average scene luminance (ComputeAverageLuminanceWithoutOutlier), the exposure compensation a
// bias curve gives that luminance, and the selection of the readings through a capture. No RHI;
// run via Scripts/Test.sh Tempo.Sensors.ExposureMeter.

#if WITH_DEV_AUTOMATION_TESTS

namespace
{
	// ClientContext too: nothing here needs the editor.
	constexpr EAutomationTestFlags TempoExposureMeterTestFlags =
		EAutomationTestFlags::EditorContext | EAutomationTestFlags::ClientContext | EAutomationTestFlags::EngineFilter;

	FTempoCameraExposureMeter::FSettings MakeSettings(float LowFraction, float HighFraction)
	{
		FTempoCameraExposureMeter::FSettings Settings;
		Settings.Histogram.HistogramLogMin = -8.0f;
		Settings.Histogram.HistogramLogMax = 4.0f;
		Settings.LowFraction = LowFraction;
		Settings.HighFraction = HighFraction;
		return Settings;
	}

	// The log2 luminance a bucket stands for: the range spread over the buckets' centres, ends included.
	double BucketLog(int32 Index)
	{
		return -8.0 + 12.0 * Index / (TempoExposureHistogramSize - 1);
	}
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FTempoExposureMeterAverageLuminanceTest,
	"Tempo.Sensors.ExposureMeter.AverageLuminance", TempoExposureMeterTestFlags)
bool FTempoExposureMeterAverageLuminanceTest::RunTest(const FString& Parameters)
{
	uint32 Histogram[TempoExposureHistogramSize] = {};
	float Luminance = 0.0f;

	// Nothing binned: no measurement.
	TestFalse(TEXT("empty histogram"), FTempoCameraExposureMeter::AverageLuminance(Histogram, MakeSettings(0.1f, 0.9f), Luminance));

	// Everything in one bucket: that bucket's luminance, whatever the band.
	Histogram[40] = 1000;
	TestTrue(TEXT("one bucket: valid"), FTempoCameraExposureMeter::AverageLuminance(Histogram, MakeSettings(0.75f, 0.85f), Luminance));
	TestNearlyEqual(TEXT("one bucket: its luminance"), Luminance, static_cast<float>(FMath::Exp2(BucketLog(40))), 1e-5f);

	// The band trims the lowest LowFraction and everything above HighFraction of the weight. Half at
	// each end of the range, band 10%..90%: 40 units of each remain, averaging to the range's middle.
	FMemory::Memzero(Histogram);
	Histogram[0] = 50;
	Histogram[TempoExposureHistogramSize - 1] = 50;
	TestTrue(TEXT("two ends: valid"), FTempoCameraExposureMeter::AverageLuminance(Histogram, MakeSettings(0.1f, 0.9f), Luminance));
	TestNearlyEqual(TEXT("two ends: geometric mean"), Luminance, 0.25f, 1e-5f);

	// A bright outlier above the band is ignored entirely: 99 units in bucket 30, 1 at the top.
	FMemory::Memzero(Histogram);
	Histogram[30] = 99;
	Histogram[TempoExposureHistogramSize - 1] = 1;
	TestTrue(TEXT("outlier: valid"), FTempoCameraExposureMeter::AverageLuminance(Histogram, MakeSettings(0.1f, 0.9f), Luminance));
	TestNearlyEqual(TEXT("outlier: ignored"), Luminance, static_cast<float>(FMath::Exp2(BucketLog(30))), 1e-5f);

	// The engine's special case: an empty band means a fixed average of one.
	TestTrue(TEXT("empty band: valid"), FTempoCameraExposureMeter::AverageLuminance(Histogram, MakeSettings(0.5f, 0.5f), Luminance));
	TestNearlyEqual(TEXT("empty band: one"), Luminance, 1.0f, 1e-6f);

	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FTempoExposureMeterCurveCompensationTest,
	"Tempo.Sensors.ExposureMeter.CurveCompensation", TempoExposureMeterTestFlags)
bool FTempoExposureMeterCurveCompensationTest::RunTest(const FString& Parameters)
{
	constexpr float LuminanceMax = 1.2f;
	constexpr int32 NumSamples = 64;
	constexpr float MinX = -10.0f;
	constexpr float MaxX = 20.0f;
	const float Delta = (MaxX - MinX) / (NumSamples - 1);
	const auto LuminanceAtEV = [&](float EV) { return 0.18f * LuminanceMax * FMath::Exp2(EV); };
	const auto CompensationWith = [&](const UCurveFloat* Curve, float EV, int32 Samples)
	{
		return FTempoCameraExposureMeter::ExposureCompensationFromCurve(Curve, LuminanceAtEV(EV), LuminanceMax, Samples, MinX, MaxX);
	};
	const auto Compensation = [&](const UCurveFloat* Curve, float EV) { return CompensationWith(Curve, EV, NumSamples); };

	// A curve with a kink, so that linear filtering of 2^curve differs from 2^(the curve).
	UCurveFloat* Curve = NewObject<UCurveFloat>(GetTransientPackage());
	Curve->FloatCurve.AddKey(-10.0f, -2.0f);
	Curve->FloatCurve.AddKey(0.0f, 0.0f);
	Curve->FloatCurve.AddKey(20.0f, 4.0f);

	TestEqual(TEXT("no curve"), Compensation(nullptr, 3.0f), 1.0f);
	TestEqual(TEXT("no luminance"), FTempoCameraExposureMeter::ExposureCompensationFromCurve(Curve, 0.0f, LuminanceMax, NumSamples, MinX, MaxX), 1.0f);

	// On a LUT sample: the curve's own value there.
	const float OnSample = MinX + Delta * 30;
	TestNearlyEqual(TEXT("on a sample"), Compensation(Curve, OnSample), FMath::Exp2(Curve->GetFloatValue(OnSample)), 1e-4f);

	// Between two: the mean of their gains, not the gain of the mean EV.
	const float Lower = FMath::Exp2(Curve->GetFloatValue(MinX + Delta * 20));
	const float Upper = FMath::Exp2(Curve->GetFloatValue(MinX + Delta * 21));
	TestNearlyEqual(TEXT("between samples"), Compensation(Curve, MinX + Delta * 20.5f), 0.5f * (Lower + Upper), 1e-4f);
	TestTrue(TEXT("between samples: not the curve at the EV"),
		FMath::Abs(Compensation(Curve, MinX + Delta * 20.5f) - FMath::Exp2(Curve->GetFloatValue(MinX + Delta * 20.5f))) > 1e-4f);

	// Outside the LUT: clamped to its ends.
	TestNearlyEqual(TEXT("below the LUT"), Compensation(Curve, MinX - 5.0f), FMath::Exp2(-2.0f), 1e-4f);
	TestNearlyEqual(TEXT("above the LUT"), Compensation(Curve, MaxX + 5.0f), FMath::Exp2(4.0f), 1e-4f);

	// No LUT: the curve itself.
	TestNearlyEqual(TEXT("direct"), CompensationWith(Curve, 7.3f, 0), FMath::Exp2(Curve->GetFloatValue(7.3f)), 1e-4f);
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FTempoExposureMeterNumThroughTest,
	"Tempo.Sensors.ExposureMeter.NumThrough", TempoExposureMeterTestFlags)
bool FTempoExposureMeterNumThroughTest::RunTest(const FString& Parameters)
{
	TArray<FTempoCameraExposureMeter::FMeasurement> Measurements;
	for (const int64 Id : { 3, 4, 6 })  // 5 had an empty histogram
	{
		Measurements.AddDefaulted_GetRef().CaptureId = Id;
	}
	TestEqual(TEXT("before the oldest"), FTempoCameraExposureMeter::NumThrough(Measurements, 2), 0);
	TestEqual(TEXT("inclusive"), FTempoCameraExposureMeter::NumThrough(Measurements, 4), 2);
	TestEqual(TEXT("a capture with no reading"), FTempoCameraExposureMeter::NumThrough(Measurements, 5), 2);
	TestEqual(TEXT("past the newest"), FTempoCameraExposureMeter::NumThrough(Measurements, 9), 3);
	TestEqual(TEXT("empty"), FTempoCameraExposureMeter::NumThrough({}, 9), 0);

	return true;
}

#endif // WITH_DEV_AUTOMATION_TESTS
