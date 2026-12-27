// Copyright Tempo Simulation, LLC. All Rights Reserved

#include "TempoMultiViewCapture.h"

#include "Misc/AutomationTest.h"

#if WITH_DEV_AUTOMATION_TESTS

namespace
{
	// A tile's projection from the tangents of its bounds, as UTempoCamera builds it.
	FMatrix ProjectionFromTangents(double Left, double Right, double Bottom, double Top)
	{
		const double Near = 10.0;
		return FMatrix(
			FPlane(2.0 / (Right - Left), 0.0, 0.0, 0.0),
			FPlane(0.0, 2.0 / (Top - Bottom), 0.0, 0.0),
			FPlane(-(Right + Left) / (Right - Left), -(Top + Bottom) / (Top - Bottom), 0.0, 1.0),
			FPlane(0.0, 0.0, Near, 0.0));
	}
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FTempoScreenToViewSpaceOffsetTest, "Tempo.Sensors.MultiViewCapture.ScreenToViewSpaceOffset",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::ClientContext | EAutomationTestFlags::EngineFilter)
bool FTempoScreenToViewSpaceOffsetTest::RunTest(const FString& Parameters)
{
	TestTrue(TEXT("A symmetric projection needs no offset"),
		TempoMultiViewCapture::GetScreenToViewSpaceOffset(ProjectionFromTangents(-1.5, 1.5, -0.8, 0.8)).IsZero());

	// The engine's reconstruction (ScreenToViewPos) plus the offset must undo the projection.
	const FMatrix Projection = ProjectionFromTangents(-0.2, 1.4, -0.9, 0.3);
	const FVector2f Offset = TempoMultiViewCapture::GetScreenToViewSpaceOffset(Projection);
	for (const FVector& Point : { FVector(0.0, 0.0, 100.0), FVector(130.0, 25.0, 100.0), FVector(-50.0, -200.0, 250.0) })
	{
		const FVector4 Clip = Projection.TransformFVector4(FVector4(Point, 1.0));
		const double X = (Clip.X / Clip.W / Projection.M[0][0] + Offset.X) * Clip.W;
		const double Y = (Clip.Y / Clip.W / Projection.M[1][1] + Offset.Y) * Clip.W;
		TestNearlyEqual(TEXT("View space X"), X, Point.X, 1e-3);
		TestNearlyEqual(TEXT("View space Y"), Y, Point.Y, 1e-3);
	}

	// Skewed: a constant can only be exact halfway up the image.
	FMatrix Skewed = Projection;
	Skewed.M[1][0] = -0.2 * Projection.M[0][0];
	const FVector2f SkewedOffset = TempoMultiViewCapture::GetScreenToViewSpaceOffset(Skewed);
	const FVector4 Clip = Skewed.TransformFVector4(FVector4(130.0, 100.0 * SkewedOffset.Y, 100.0, 1.0));
	TestNearlyEqual(TEXT("Skewed view space X on the center row"), (Clip.X / Clip.W / Skewed.M[0][0] + SkewedOffset.X) * Clip.W, 130.0, 1e-3);
	return true;
}

#endif // WITH_DEV_AUTOMATION_TESTS
