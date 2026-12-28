// Copyright Tempo Simulation, LLC. All Rights Reserved

#include "TempoLensModels.h"

#include "TempoSensors.h"

#include <cmath>

namespace
{
	// Unit view direction (X=right, Y=down, Z=forward) for a (yaw, pitch_UE) aim, in the convention
	// PixelOffsetToYawPitchDeg uses: R_Y(yaw) * R_X(-pitch_UE) * (0, 0, 1).
	FVector YawPitchDegToDirection(double YawDeg, double PitchDeg)
	{
		const double YawRad = FMath::DegreesToRadians(YawDeg);
		const double PitchRad = FMath::DegreesToRadians(PitchDeg);
		return FVector(FMath::Sin(YawRad) * FMath::Cos(PitchRad), -FMath::Sin(PitchRad), FMath::Cos(YawRad) * FMath::Cos(PitchRad));
	}

	void DirectionToYawPitchDeg(const FVector& Direction, double& OutYawDeg, double& OutPitchDeg)
	{
		OutYawDeg = FMath::RadiansToDegrees(FMath::Atan2(Direction.X, Direction.Z));
		OutPitchDeg = FMath::RadiansToDegrees(FMath::Atan2(-Direction.Y, FMath::Sqrt(Direction.X * Direction.X + Direction.Z * Direction.Z)));
	}

	using FTileBoundaryDirections = TArray<FVector, TInlineAllocator<8>>;

	// View directions of a tile's covered-rect corners and edge midpoints, the samples a fisheye
	// model's ComputeRenderConfig bounds the tile's frustum with. Edges are signed pixel offsets
	// from the full image's optical center.
	FTileBoundaryDirections ComputeTileBoundaryDirections(const FLensModel& Model, double FOutput,
		double LDx, double RDx, double TDy, double BDy)
	{
		const double CDx = 0.5 * (LDx + RDx);
		const double CDy = 0.5 * (TDy + BDy);
		const double Dx[] = { LDx, RDx, LDx, RDx, CDx, CDx, LDx, RDx };
		const double Dy[] = { TDy, TDy, BDy, BDy, TDy, BDy, CDy, CDy };
		FTileBoundaryDirections Directions;
		for (int32 I = 0; I < 8; ++I)
		{
			double YawDeg = 0.0;
			double PitchDeg = 0.0;
			Model.PixelOffsetToYawPitchDeg(Dx[I], Dy[I], FOutput, YawDeg, PitchDeg);
			Directions.Add(YawPitchDegToDirection(YawDeg, PitchDeg));
		}
		return Directions;
	}

	// How far a perspective frustum aimed at (yaw, pitch) must open to its widest side to hold a set
	// of unit directions: the angle whose tangent is the largest |x/z| or |y/z| among them in the
	// aimed camera's frame. 90 when a direction lies on or behind the camera's horizon, which no
	// frustum reaches.
	double ComputeFrustumHalfAngleDeg(double YawDeg, double PitchDeg, TConstArrayView<FVector> Directions)
	{
		const double YawRad = FMath::DegreesToRadians(YawDeg);
		const FVector Forward = YawPitchDegToDirection(YawDeg, PitchDeg);
		const FVector Right(FMath::Cos(YawRad), 0.0, -FMath::Sin(YawRad));
		const FVector Down = Forward ^ Right;
		double MaxTan = 0.0;
		for (const FVector& Direction : Directions)
		{
			const double Z = Direction | Forward;
			if (Z <= UE_DOUBLE_SMALL_NUMBER)
			{
				return 90.0;
			}
			MaxTan = FMath::Max3(MaxTan, FMath::Abs(Direction | Right) / Z, FMath::Abs(Direction | Down) / Z);
		}
		return FMath::RadiansToDegrees(FMath::Atan(MaxTan));
	}

	// Axis of the narrowest cone that holds every one of a set of unit directions.
	//
	// The smallest ball enclosing points on the unit sphere meets the sphere in the smallest cap
	// holding them, so the cone's axis runs through that ball's center. The ball is unique and
	// moves continuously with the points, which is what keeps the axis from jumping; it is found
	// exactly, as the smallest ball through two or three of the points that holds the rest, so
	// mirrored point sets get mirrored axes. Directions that fit no cone narrower than a hemisphere
	// leave the ball centered on the origin, and the axis falls back to their mean.
	FVector ComputeBoundingConeAxis(TConstArrayView<FVector> Directions)
	{
		constexpr double Tolerance = 1e-12;
		FVector BestCenter = FVector::ZeroVector;
		double BestRadiusSquared = TNumericLimits<double>::Max();
		const auto Consider = [&](const FVector& Center, double RadiusSquared)
		{
			if (RadiusSquared >= BestRadiusSquared)
			{
				return;
			}
			for (const FVector& Direction : Directions)
			{
				if (FVector::DistSquared(Direction, Center) > RadiusSquared + Tolerance)
				{
					return;
				}
			}
			BestCenter = Center;
			BestRadiusSquared = RadiusSquared;
		};

		for (int32 I = 0; I < Directions.Num(); ++I)
		{
			const FVector& A = Directions[I];
			for (int32 J = I + 1; J < Directions.Num(); ++J)
			{
				const FVector AB = Directions[J] - A;
				Consider(A + 0.5 * AB, 0.25 * AB.SizeSquared());
				for (int32 K = J + 1; K < Directions.Num(); ++K)
				{
					const FVector AC = Directions[K] - A;
					const FVector Normal = AB ^ AC;
					const double NormalSizeSquared = Normal.SizeSquared();
					if (NormalSizeSquared < Tolerance)
					{
						continue;
					}
					const FVector ToCircumcenter =
						(AC.SizeSquared() * (Normal ^ AB) + AB.SizeSquared() * (AC ^ Normal)) / (2.0 * NormalSizeSquared);
					Consider(A + ToCircumcenter, ToCircumcenter.SizeSquared());
				}
			}
		}

		FVector Axis = BestCenter;
		if (BestRadiusSquared == TNumericLimits<double>::Max() || Axis.SizeSquared() < 1e-6)
		{
			Axis = FVector::ZeroVector;
			for (const FVector& Direction : Directions)
			{
				Axis += Direction;
			}
		}
		return Axis.GetSafeNormal(UE_DOUBLE_SMALL_NUMBER, FVector(0.0, 0.0, 1.0));
	}
}

TUniquePtr<FLensModel> CreateLensModel(const FTempoLensParameters& LensParameters, double YawDegrees, double PitchDegrees,
	double AxisShiftXRd, double AxisShiftYRd)
{
	if (LensParameters.LensModel == ETempoLensModel::Pinhole)
	{
		// Pinhole = no distortion. Brown-Conrady with all coefficients zero is a pure pass-through
		// (Distort(R) = R, OutputToRender is identity), giving the desired behavior with no extra type.
		return MakeUnique<FBrownConradyDistortion>(0.0, 0.0, 0.0);
	}
	else if (LensParameters.LensModel == ETempoLensModel::BrownConrady)
	{
		return MakeUnique<FBrownConradyDistortion>(
			LensParameters.K1,
			LensParameters.K2,
			LensParameters.K3);
	}
	else if (LensParameters.LensModel == ETempoLensModel::Rational)
	{
		return MakeUnique<FRationalDistortion>(
			LensParameters.K1,
			LensParameters.K2,
			LensParameters.K3,
			LensParameters.K4,
			LensParameters.K5,
			LensParameters.K6);
	}
	else if (LensParameters.LensModel == ETempoLensModel::DoubleSphere)
	{
		// Negate pitch: UE positive pitch = up, but image-plane positive Y = down.
		const double AzOffset = FMath::DegreesToRadians(YawDegrees);
		const double ElOffset = -FMath::DegreesToRadians(PitchDegrees);
		return MakeUnique<FDoubleSphereDistortion>(
			LensParameters.Xi,
			LensParameters.Alpha,
			AzOffset, ElOffset,
			AxisShiftXRd, AxisShiftYRd);
	}
	else // KannalaBrandt (Equidistant fisheye; K=0 = pure equidistant)
	{
		// Negate pitch: UE positive pitch = up, but image-plane positive Y = down.
		const double AzOffset = FMath::DegreesToRadians(YawDegrees);
		const double ElOffset = -FMath::DegreesToRadians(PitchDegrees);
		return MakeUnique<FKannalaBrandtDistortion>(
			LensParameters.K1,
			LensParameters.K2,
			LensParameters.K3,
			LensParameters.K4,
			AzOffset, ElOffset,
			AxisShiftXRd, AxisShiftYRd);
	}
}

// Root-Finding Solver (Newton-Raphson)
static double Solve(const TFunction<double(double)>& Objective, const TFunction<double(double)>& Derivative, const double InitialGuess, const int32 MaxIter, const double Threshold)
{
	double X = InitialGuess;
	for (int I = 0; I < MaxIter; ++I)
	{
		const double FVal = Objective(X);
		if (FMath::Abs(FVal) < Threshold)
		{
			break;
		}
		double Deriv = Derivative(X);
		if (FMath::Abs(Deriv) < 0.001)
		{
			Deriv = (Deriv < 0) ? -0.001 : 0.001;
		}
		X -= FVal / Deriv;
	}
	return X;
}

double FBrownConradyDistortion::SolveInverseDistortion(double OutputRadius, double K1, double K2, double K3)
{
	if (OutputRadius < 1e-6)
	{
		return OutputRadius;
	}

	return Solve(
		[K1, K2, K3, OutputRadius](double R) {
			double R2 = R * R;
			double R4 = R2 * R2;
			double R6 = R4 * R2;
			return (R * (1.0 + K1*R2 + K2*R4 + K3*R6)) - OutputRadius;
		},
		[K1, K2, K3](double R) {
			double R2 = R * R;
			double R4 = R2 * R2;
			double R6 = R4 * R2;
			return 1.0 + 3.0*K1*R2 + 5.0*K2*R4 + 7.0*K3*R6;
		},
		OutputRadius,
		40,
		1e-6
	);
}

FVector2D FBrownConradyDistortion::OutputToRender(double OutputX, double OutputY) const
{
	const double OutputRadius = FMath::Sqrt(OutputX * OutputX + OutputY * OutputY);
	const double RenderRadius = SolveInverseDistortion(OutputRadius, K1, K2, K3);
	const double Scale = (OutputRadius > 1e-6) ? (RenderRadius / OutputRadius) : 1.0;
	return FVector2D(OutputX * Scale, OutputY * Scale);
}

double FBrownConradyDistortion::SolveDistortion(double RenderRadius, double K1, double K2, double K3)
{
	double R2 = RenderRadius * RenderRadius;
	double R4 = R2 * R2;
	double R6 = R4 * R2;
	return RenderRadius * (1.0 + K1*R2 + K2*R4 + K3*R6);
}

double FBrownConradyDistortion::ComputeMaxRenderRadius(double K1, double K2, double K3)
{
	if (K1 >= 0.0)
	{
		return -1.0;
	}

	if (FMath::IsNearlyZero(K2) && FMath::IsNearlyZero(K3))
	{
		return FMath::Sqrt(-1.0 / (3.0 * K1));
	}

	// Find the critical radius where the derivative of the distortion function is zero.
	return Solve(
		[K1, K2, K3](double R) {
			double R2 = R * R;
			double R4 = R2 * R2;
			double R6 = R4 * R2;
			return 1.0 + 3.0*K1*R2 + 5.0*K2*R4 + 7.0*K3*R6;
		},
		[K1, K2, K3](double R) {
			double R2 = R * R;
			double R3 = R2 * R;
			double R5 = R3 * R2;
			return 6.0*K1*R + 20.0*K2*R3 + 42.0*K3*R5;
		},
		0.5, 40, 1e-6
	);
}

double FBrownConradyDistortion::ComputeMaxOutputRadius(double K1, double K2, double K3)
{
	const double RCrit = ComputeMaxRenderRadius(K1, K2, K3);
	if (RCrit <= 0.0)
	{
		return -1.0;
	}
	return SolveDistortion(RCrit, K1, K2, K3);
}

double FRadialDistortionBase::ComputeFOutputForFullImage(const FIntPoint& FullImageSizeXY, double FullImageHFOVDeg) const
{
	if (FullImageSizeXY.X <= 0 || FullImageHFOVDeg <= 0.0)
	{
		return -1.0;
	}
	const double HalfHFOVRad = FMath::DegreesToRadians(FullImageHFOVDeg / 2.0);
	const double OutputHorizRadius = Distort(FMath::Tan(HalfHFOVRad));
	if (OutputHorizRadius <= 0.0)
	{
		return -1.0;
	}
	return (FullImageSizeXY.X / 2.0) / OutputHorizRadius;
}

FDistortionRenderConfig FRadialDistortionBase::ComputeRenderConfig(const FIntPoint& OutputSizeXY, double FOutput,
	const FVector2D& PrincipalPoint) const
{
	FDistortionRenderConfig Config;
	Config.RenderSizeXY = OutputSizeXY;
	Config.FOutput = FOutput;

	// Tile-local r_d half-extent at the horizontal edge.
	const double OutputHorizRadius = (OutputSizeXY.X / 2.0) / FOutput;
	const double AspectRatio = static_cast<double>(OutputSizeXY.X) / static_cast<double>(OutputSizeXY.Y);

	// Feasibility check: warn if the requested FOV exceeds what the barrel distortion can represent.
	const double MaxOutputRad = GetMaxOutputRadius();
	if (MaxOutputRad > 0.0 && OutputHorizRadius > MaxOutputRad)
	{
		const double RequestedHFOVDeg = FMath::RadiansToDegrees(FMath::Atan(OutputHorizRadius)) * 2.0;
		const double MaxPossibleFOV = FMath::RadiansToDegrees(FMath::Atan(MaxOutputRad)) * 2.0;
		UE_LOG(LogTempoSensors, Warning, TEXT("HorizontalFOV %.2f exceeds limit %.2f for %s model. Artifacts expected."), RequestedHFOVDeg, MaxPossibleFOV, GetModelName());
	}

	double RenderHorizRadius = 0.0;
	if (IsBarrel()) // Barrel - diagonal is the limiting factor
	{
		const double OutputVertRadius = OutputHorizRadius / AspectRatio;
		const double OutputDiagRadius = FMath::Sqrt(OutputHorizRadius * OutputHorizRadius + OutputVertRadius * OutputVertRadius);
		const double RenderDiagRadius = Undistort(OutputDiagRadius);
		RenderHorizRadius = RenderDiagRadius / FMath::Sqrt(1.0 + 1.0 / (AspectRatio * AspectRatio));
	}
	else // Pincushion - horizontal/vertical is the limiting factor
	{
		RenderHorizRadius = OutputHorizRadius;
	}
	const double RenderVertRadius = RenderHorizRadius / AspectRatio;

	Config.RenderFOVAngle = 2.0 * FMath::RadiansToDegrees(FMath::Atan(RenderHorizRadius));

	if (PrincipalPoint.IsNearlyZero())
	{
		// Centered optical axis: the frustum is symmetric — TanLeft = -TanRight, TanTop = -TanBottom.
		Config.TanLeft = -RenderHorizRadius;
		Config.TanRight = RenderHorizRadius;
		Config.TanTop = -RenderVertRadius;
		Config.TanBottom = RenderVertRadius;
		return Config;
	}

	// Off-center principal point: the output rectangle is no longer symmetric about the optical
	// axis, so the render frustum must be sized asymmetrically to enclose it. The optical axis sits
	// at pixel ((0.5 + ppx) * W, (0.5 + ppy) * H); the rect's signed half-extents about that axis,
	// in output (r_d) units, are therefore unequal on each side. We undistort the rect boundary
	// (OutputToRender is radial about the optical axis) and take the min/max render-plane extent.
	// Boundary sampling — rather than just the 4 corners — is needed because barrel distortion can
	// push the extreme render coordinate to an edge's axis-crossing rather than a corner.
	const double HalfW = OutputSizeXY.X / 2.0;
	const double HalfH = OutputSizeXY.Y / 2.0;
	const double OffX = PrincipalPoint.X * OutputSizeXY.X;
	const double OffY = PrincipalPoint.Y * OutputSizeXY.Y;
	// Expand the sampled rect by half an output pixel on every side so the discrete distortion map
	// (which samples pixel centers) never maps just outside the render frustum and reads black at the
	// image edges. The pad is applied here in OUTPUT (r_d) units, before the undistort, so it passes
	// through the same radial output->render magnification as the rest of the boundary. Adding it
	// directly to the render-space Tan bounds would ignore that magnification (far from 1 for a strong
	// barrel lens at the edge) and mis-size the margin.
	const double HalfPixel = 0.5 / FOutput;
	const double OutLeft   = (-HalfW - OffX) / FOutput - HalfPixel;
	const double OutRight  = ( HalfW - OffX) / FOutput + HalfPixel;
	const double OutTop    = (-HalfH - OffY) / FOutput - HalfPixel;
	const double OutBottom = ( HalfH - OffY) / FOutput + HalfPixel;

	double TanLeft = TNumericLimits<double>::Max();
	double TanRight = TNumericLimits<double>::Lowest();
	double TanTop = TNumericLimits<double>::Max();
	double TanBottom = TNumericLimits<double>::Lowest();
	auto Accumulate = [&](double OutX, double OutY)
	{
		const FVector2D Render = OutputToRender(OutX, OutY);
		TanLeft = FMath::Min(TanLeft, Render.X);
		TanRight = FMath::Max(TanRight, Render.X);
		TanTop = FMath::Min(TanTop, Render.Y);
		TanBottom = FMath::Max(TanBottom, Render.Y);
	};
	// Sample all four edges (corners included as endpoints) plus each edge's axis-crossing.
	const int32 NumSamples = 64;
	for (int32 I = 0; I <= NumSamples; ++I)
	{
		const double T = static_cast<double>(I) / NumSamples;
		const double X = FMath::Lerp(OutLeft, OutRight, T);
		const double Y = FMath::Lerp(OutTop, OutBottom, T);
		Accumulate(OutLeft, Y);
		Accumulate(OutRight, Y);
		Accumulate(X, OutTop);
		Accumulate(X, OutBottom);
	}
	// The optical axis (output coord 0) falls inside the rect; its edge crossings are the barrel
	// extremes, so sample them explicitly in case the uniform grid above stepped past them.
	Accumulate(OutLeft, 0.0);
	Accumulate(OutRight, 0.0);
	Accumulate(0.0, OutTop);
	Accumulate(0.0, OutBottom);

	// The sampled rect already includes the half-output-pixel safety margin (folded into OutLeft..
	// OutBottom above), so the accumulated render-space extents are the final frustum bounds.
	Config.TanLeft = TanLeft;
	Config.TanRight = TanRight;
	Config.TanTop = TanTop;
	Config.TanBottom = TanBottom;

	// Legacy symmetric best-fit FOV for metadata consumers: the widest symmetric frustum bounding
	// the (now off-center) horizontal extent.
	const double MaxHorizExtent = FMath::Max(FMath::Abs(Config.TanLeft), FMath::Abs(Config.TanRight));
	Config.RenderFOVAngle = 2.0 * FMath::RadiansToDegrees(FMath::Atan(MaxHorizExtent));

	return Config;
}

FDistortionRenderConfig FEquidistantDistortion::ComputeRenderConfig(const FIntPoint& OutputSizeXY, double FOutput,
	const FVector2D& /*PrincipalPoint*/) const
{
	// FOutput here is pixels per radian of physical angle (axis-separable equidistant).
	FDistortionRenderConfig Config;
	Config.RenderSizeXY = OutputSizeXY;
	Config.FOutput = FOutput;
	const double HFOVRad = OutputSizeXY.X / FOutput;
	Config.RenderFOVAngle = FMath::Clamp(static_cast<float>(FMath::RadiansToDegrees(HFOVRad)), 1.0f, 170.0f);
	const double TanHalfHFOV = FMath::Tan(FMath::DegreesToRadians(Config.RenderFOVAngle) / 2.0);
	const double AspectRatio = static_cast<double>(OutputSizeXY.X) / static_cast<double>(OutputSizeXY.Y);
	Config.TanLeft = -TanHalfHFOV;
	Config.TanRight = TanHalfHFOV;
	Config.TanTop = -TanHalfHFOV / AspectRatio;
	Config.TanBottom = TanHalfHFOV / AspectRatio;
	return Config;
}

FVector2D FEquidistantDistortion::OutputToRender(double OutputX, double OutputY) const
{
	// OutputX = azimuth in radians, OutputY = elevation in radians
	// (when normalized by equidistant focal length, pixel position is linear in angle)
	//
	// Maps to perspective render coordinates:
	//   RenderX = tan(azimuth)
	//   RenderY = tan(elevation) * sec(azimuth)
	//
	// This accounts for the coupling between azimuth and elevation in perspective projection:
	// a point at (azimuth, elevation) projects to the render image plane at
	// (tan(azimuth), tan(elevation) * sqrt(tan(azimuth)^2 + 1)).
	const double TanAzimuth = FMath::Tan(OutputX);
	const double TanElevation = FMath::Tan(OutputY);
	return FVector2D(TanAzimuth, TanElevation * FMath::Sqrt(TanAzimuth * TanAzimuth + 1.0));
}

double FKannalaBrandtDistortion::SolveDistortion(double Theta, double K1, double K2, double K3, double K4)
{
	const double T2 = Theta * Theta;
	const double T4 = T2 * T2;
	const double T6 = T4 * T2;
	const double T8 = T4 * T4;
	return Theta * (1.0 + K1*T2 + K2*T4 + K3*T6 + K4*T8);
}

// d(theta_d)/d(theta) as a function of U = theta^2.
static double KannalaBrandtSlope(double U, double K1, double K2, double K3, double K4)
{
	return 1.0 + U * (3.0*K1 + U * (5.0*K2 + U * (7.0*K3 + U * 9.0*K4)));
}

void FKannalaBrandtDistortion::ComputeMaxTheta(double K1, double K2, double K3, double K4, double& OutThetaMax, double& OutThetaDMax)
{
	// The slope is 1 at theta = 0, so the physical branch ends at the first U in (0, PI^2] where it
	// reaches zero. Bracket that root on a fine grid, then bisect it to full precision. The grid can
	// only miss a dip below zero narrower than one step (PI^2 / 1024 in U), which no calibrated lens has.
	constexpr int32 NumSteps = 1024;
	const double UMax = UE_DOUBLE_PI * UE_DOUBLE_PI;
	double ULo = 0.0;
	double UHi = -1.0;
	for (int32 I = 1; I <= NumSteps; ++I)
	{
		const double U = UMax * I / NumSteps;
		if (KannalaBrandtSlope(U, K1, K2, K3, K4) <= 0.0)
		{
			UHi = U;
			break;
		}
		ULo = U;
	}

	if (UHi < 0.0)
	{
		OutThetaMax = UE_DOUBLE_PI;
	}
	else
	{
		for (int32 I = 0; I < 100 && UHi - ULo > 1e-15; ++I)
		{
			const double UMid = 0.5 * (ULo + UHi);
			if (KannalaBrandtSlope(UMid, K1, K2, K3, K4) > 0.0)
			{
				ULo = UMid;
			}
			else
			{
				UHi = UMid;
			}
		}
		// ULo is the last point known to be on the rising branch.
		OutThetaMax = FMath::Sqrt(ULo);
	}
	OutThetaDMax = SolveDistortion(OutThetaMax, K1, K2, K3, K4);
}

bool FKannalaBrandtDistortion::SolveInverseDistortion(double ThetaD, double K1, double K2, double K3, double K4,
	double ThetaMax, double ThetaDMax, double& OutTheta)
{
	if (ThetaD >= ThetaDMax)
	{
		OutTheta = ThetaMax;
		return false;
	}
	if (ThetaD < 1e-12)
	{
		OutTheta = FMath::Max(ThetaD, 0.0);
		return true;
	}

	// The polynomial rises monotonically on [0, ThetaMax] from 0 to ThetaDMax > ThetaD, so the root
	// is unique and stays bracketed. Take the Newton step when it lands inside the bracket and
	// bisect otherwise; either way the bracket shrinks, so this always converges.
	double Lo = 0.0;
	double Hi = ThetaMax;
	double Theta = FMath::Min(ThetaD, ThetaMax);
	for (int32 I = 0; I < 100; ++I)
	{
		const double Residual = SolveDistortion(Theta, K1, K2, K3, K4) - ThetaD;
		if (FMath::Abs(Residual) < 1e-12)
		{
			break;
		}
		if (Residual < 0.0)
		{
			Lo = Theta;
		}
		else
		{
			Hi = Theta;
		}
		if (Hi - Lo < 1e-14)
		{
			break;
		}
		const double Slope = KannalaBrandtSlope(Theta * Theta, K1, K2, K3, K4);
		const double NewtonTheta = (Slope > 0.0) ? Theta - Residual / Slope : -1.0;
		Theta = (NewtonTheta > Lo && NewtonTheta < Hi) ? NewtonTheta : 0.5 * (Lo + Hi);
	}
	OutTheta = Theta;
	return true;
}

double FKannalaBrandtDistortion::ComputeFOutputForFullImage(const FIntPoint& FullImageSizeXY, double FullImageHFOVDeg) const
{
	// FOutput = pixels per radian of theta_d. The full image's theta_d at the right edge equals
	// FullImageHFOVDeg/2 (in radians) — by the convention that the full-image HFOV specifies
	// theta_d at the edge (equals physical FOV when K1=K2=K3=K4=0).
	if (FullImageSizeXY.X <= 0 || FullImageHFOVDeg <= 0.0)
	{
		return -1.0;
	}
	const double HalfHFOVRad = FMath::DegreesToRadians(FullImageHFOVDeg / 2.0);
	return (FullImageSizeXY.X / 2.0) / HalfHFOVRad;
}

void FKannalaBrandtDistortion::PixelOffsetToYawPitchDeg(double DxPixels, double DyPixels, double FOutput,
	double& OutYawDeg, double& OutPitchDeg) const
{
	OutYawDeg = 0.0;
	OutPitchDeg = 0.0;
	if (FOutput <= 0.0)
	{
		return;
	}
	// Joint 2D unprojection through the actual K-B model: theta_d (radians) is the pixel offset /
	// FOutput; invert the K-B polynomial to recover the physical angle theta, build the 3D ray, then
	// decompose into (yaw, pitch_UE). This is distortion-aware (consults K1-K4) — the old
	// axis-separable form (yaw = theta_d directly) only holds for K1=K2=K3=K4=0 and mis-aims off-axis
	// tiles when distortion is present, defeating the re-aim optimization. Doing it 1D-per-axis would
	// also break diagonal tiles, matching the rationale in FDoubleSphereDistortion's version.
	const double Mx = DxPixels / FOutput;   // theta_d x-component
	const double My = DyPixels / FOutput;   // theta_d y-component (image Y grows downward)
	const double ThetaD = FMath::Sqrt(Mx * Mx + My * My);
	if (ThetaD < 1e-12)
	{
		return; // ray along the optical axis -> yaw = pitch = 0
	}
	// A corner beyond the physical branch (ThetaD >= ThetaDMax) has no true direction. Clamp it
	// radially to the branch's edge, which the solve leaves in Theta when it fails, so tile aims
	// stay deterministic and symmetric; an unguarded Newton solve there lands on a spurious root
	// that changes with the last bits of FOutput.
	double Theta = 0.0;
	SolveInverseDistortion(ThetaD, K1, K2, K3, K4, ThetaMax, ThetaDMax, Theta);
	const double SinTheta = FMath::Sin(Theta);
	// 3D ray in the optical frame (X=right, Y=down, Z=forward).
	const double X = SinTheta * Mx / ThetaD;
	const double Y = SinTheta * My / ThetaD;
	const double Z = FMath::Cos(Theta);
	// (X, Y, Z) = R_Y(yaw) * R_X(-pitch_UE) * (0, 0, 1)
	//           = (sin(yaw)*cos(pitch_UE), -sin(pitch_UE), cos(yaw)*cos(pitch_UE)).
	// Image-Y grows downward, so positive Y (down) maps to NEGATIVE UE pitch.
	const double CosPitchUE = FMath::Sqrt(X * X + Z * Z);
	OutPitchDeg = FMath::RadiansToDegrees(FMath::Atan2(-Y, CosPitchUE));
	OutYawDeg = FMath::RadiansToDegrees(FMath::Atan2(X, Z));
}

void FKannalaBrandtDistortion::YawPitchDegToPixelOffset(double YawDeg, double PitchDeg, double FOutput,
	double& OutDxPixels, double& OutDyPixels) const
{
	OutDxPixels = 0.0;
	OutDyPixels = 0.0;
	if (FOutput <= 0.0)
	{
		return;
	}
	// Inverse of PixelOffsetToYawPitchDeg: build the 3D ray for (yaw, pitch_UE), measure its physical
	// angle theta from the optical axis, forward-distort to theta_d via the K-B polynomial, then lay
	// theta_d along the ray's azimuthal direction in the output plane.
	const double YawRad = FMath::DegreesToRadians(YawDeg);
	const double PitchUERad = FMath::DegreesToRadians(PitchDeg);
	const double CosPitch = FMath::Cos(PitchUERad);
	// dir = R_Y(yaw) * R_X(-pitch_UE) * (0,0,1), the same composition used in OutputToRender.
	const double X = FMath::Sin(YawRad) * CosPitch;
	const double Y = -FMath::Sin(PitchUERad);
	const double Z = FMath::Cos(YawRad) * CosPitch;
	const double SinTheta = FMath::Sqrt(X * X + Y * Y);
	if (SinTheta < 1e-12)
	{
		return; // ray along the optical axis -> zero offset
	}
	const double Theta = FMath::Atan2(SinTheta, Z);                 // physical angle from the axis
	const double ThetaD = SolveDistortion(Theta, K1, K2, K3, K4);   // distorted angle (output unit)
	OutDxPixels = ThetaD * X / SinTheta * FOutput;
	OutDyPixels = ThetaD * Y / SinTheta * FOutput;
}

FVector2D FKannalaBrandtDistortion::OutputToRender(double OutputX, double OutputY) const
{
	FVector2D Render;
	return TryOutputToRender(OutputX, OutputY, Render) ? Render : FVector2D(1e6, 1e6);
}

bool FKannalaBrandtDistortion::TryOutputToRender(double OutputX, double OutputY, FVector2D& OutRender) const
{
	FVector Ray;
	if (!OutputToChildRay(OutputX, OutputY, /*bClampToDomain=*/ false, Ray) || Ray.Z <= 1e-10)
	{
		return false;
	}
	OutRender = FVector2D(Ray.X / Ray.Z, Ray.Y / Ray.Z);
	return true;
}

bool FKannalaBrandtDistortion::OutputToChildRay(double OutputX, double OutputY, bool bClampToDomain, FVector& OutRay) const
{
	// OutputX/OutputY are tile-local coordinates in distorted-angle (theta_d) units, measured
	// from the tile's pixel-rect center. To get the parent-frame output coords we add the
	// tile-pixel-center's r_d position in parent space, which equals the optical-axis r_d
	// position MINUS the axis re-aim shift. With AxisShift=0 (no re-aim) this collapses to
	// "tile pixel center == optical axis projection" — the original contract.
	//
	// AxisCenterXRd/YRd is the child optical axis's position in the parent's distorted output plane.
	// It is constant for the tile (depends only on the angular offsets and K1-K4), so it is computed
	// once in the constructor via the exact forward projection — which matches YawPitchDegToPixelOffset
	// and the Double Sphere path, and (unlike the first-order sqrt(Az^2+El^2) form) correctly registers
	// diagonal tiles when K != 0. For single-axis tiles (El==0 or Az==0) it reduces to that form exactly.
	const double ParentOutputX = AxisCenterXRd - AxisShiftXRd + OutputX;
	const double ParentOutputY = AxisCenterYRd - AxisShiftYRd + OutputY;

	// Invert K-B to recover the physical radial angle from the parent's optical axis. Beyond the
	// physical branch there is no such angle, unless the caller asked to clamp to the branch's
	// edge (Theta is left at ThetaMax on failure).
	const double ThetaD = FMath::Sqrt(ParentOutputX * ParentOutputX + ParentOutputY * ParentOutputY);
	double Theta = 0.0;
	if (!SolveInverseDistortion(ThetaD, K1, K2, K3, K4, ThetaMax, ThetaDMax, Theta) && !bClampToDomain)
	{
		return false;
	}

	// Compute 3D ray direction in parent frame.
	// Coordinate system: X=right, Y=down, Z=forward.
	double RayX, RayY, RayZ;
	if (ThetaD < 1e-10)
	{
		RayX = 0.0;
		RayY = 0.0;
		RayZ = 1.0;
	}
	else
	{
		const double SinTheta = FMath::Sin(Theta);
		RayX = SinTheta * ParentOutputX / ThetaD;
		RayY = SinTheta * ParentOutputY / ThetaD;
		RayZ = FMath::Cos(Theta);
	}

	// Rotate from parent frame to child frame: R_X(ElevationOffset) * R_Y(-AzimuthOffset).
	const double CosAz = FMath::Cos(AzimuthOffset);
	const double SinAz = FMath::Sin(AzimuthOffset);
	const double CosEl = FMath::Cos(ElevationOffset);
	const double SinEl = FMath::Sin(ElevationOffset);

	// Apply R_Y(-AzimuthOffset):
	const double Rx1 = CosAz * RayX - SinAz * RayZ;
	const double Ry1 = RayY;
	const double Rz1 = SinAz * RayX + CosAz * RayZ;

	// Apply R_X(ElevationOffset):
	OutRay.X = Rx1;
	OutRay.Y = CosEl * Ry1 - SinEl * Rz1;
	OutRay.Z = SinEl * Ry1 + CosEl * Rz1;
	return true;
}

double FRationalDistortion::SolveDistortion(double R, double K1, double K2, double K3, double K4, double K5, double K6)
{
	const double R2 = R * R;
	const double R4 = R2 * R2;
	const double R6 = R4 * R2;
	const double Num = 1.0 + K1*R2 + K2*R4 + K3*R6;
	const double Den = 1.0 + K4*R2 + K5*R4 + K6*R6;
	return R * Num / Den;
}

double FRationalDistortion::SolveInverseDistortion(double Rd, double K1, double K2, double K3, double K4, double K5, double K6)
{
	if (Rd < 1e-6)
	{
		return Rd;
	}

	return Solve(
		[K1, K2, K3, K4, K5, K6, Rd](double R) {
			const double R2 = R * R;
			const double R4 = R2 * R2;
			const double R6 = R4 * R2;
			const double Num = 1.0 + K1*R2 + K2*R4 + K3*R6;
			const double Den = 1.0 + K4*R2 + K5*R4 + K6*R6;
			return R * Num / Den - Rd;
		},
		[K1, K2, K3, K4, K5, K6](double R) {
			const double R2 = R * R;
			const double R4 = R2 * R2;
			const double R6 = R4 * R2;
			const double Num  = 1.0 + K1*R2  + K2*R4  + K3*R6;
			const double Den  = 1.0 + K4*R2  + K5*R4  + K6*R6;
			const double DNum = 2.0*R*(K1 + 2.0*K2*R2 + 3.0*K3*R4); // d(Num)/dR
			const double DDen = 2.0*R*(K4 + 2.0*K5*R2 + 3.0*K6*R4); // d(Den)/dR
			// Quotient rule: d/dR [R*Num/Den] = (Num*Den + R*DNum*Den - R*Num*DDen) / Den^2
			return (Num*Den + R*DNum*Den - R*Num*DDen) / (Den * Den);
		},
		Rd,
		40,
		1e-6
	);
}

double FRationalDistortion::ComputeMaxRenderRadius(double K1, double K2, double K3, double K4, double K5, double K6)
{
	// Only barrel-like models (K1-K4 < 0) have a finite maximum source radius.
	if ((K1 - K4) >= 0.0)
	{
		return -1.0;
	}

	// Find the critical radius where d(r_d)/dR = 0:
	//   Num*Den + R*DNum*Den - R*Num*DDen = 0
	// Use Newton-Raphson on the derivative expression, starting near 0.5.
	return Solve(
		[K1, K2, K3, K4, K5, K6](double R) {
			const double R2 = R * R;
			const double R4 = R2 * R2;
			const double R6 = R4 * R2;
			const double Num  = 1.0 + K1*R2  + K2*R4  + K3*R6;
			const double Den  = 1.0 + K4*R2  + K5*R4  + K6*R6;
			const double DNum = 2.0*R*(K1 + 2.0*K2*R2 + 3.0*K3*R4);
			const double DDen = 2.0*R*(K4 + 2.0*K5*R2 + 3.0*K6*R4);
			return Num*Den + R*DNum*Den - R*Num*DDen;
		},
		[K1, K2, K3, K4, K5, K6](double R) {
			const double R2 = R * R;
			const double R4 = R2 * R2;
			const double R6 = R4 * R2;
			const double Num   = 1.0 + K1*R2  + K2*R4  + K3*R6;
			const double Den   = 1.0 + K4*R2  + K5*R4  + K6*R6;
			const double DNum  = 2.0*R*(K1 + 2.0*K2*R2 + 3.0*K3*R4);
			const double DDen  = 2.0*R*(K4 + 2.0*K5*R2 + 3.0*K6*R4);
			const double D2Num = 2.0*(K1 + 6.0*K2*R2 + 15.0*K3*R4);  // d^2(Num)/dR^2 / (noting chain rule absorbed)
			const double D2Den = 2.0*(K4 + 6.0*K5*R2 + 15.0*K6*R4);
			// d/dR [Num*Den + R*DNum*Den - R*Num*DDen]
			return DNum*Den + Num*DDen
				 + Den*(DNum + R*D2Num) + R*DNum*DDen
				 - DDen*(Num + R*DNum) - R*Num*D2Den;
		},
		0.5,
		40,
		1e-6
	);
}

double FRationalDistortion::ComputeMaxOutputRadius(double K1, double K2, double K3, double K4, double K5, double K6)
{
	const double RCrit = ComputeMaxRenderRadius(K1, K2, K3, K4, K5, K6);
	if (RCrit <= 0.0)
	{
		return -1.0;
	}
	return SolveDistortion(RCrit, K1, K2, K3, K4, K5, K6);
}

FVector2D FRationalDistortion::OutputToRender(double OutputX, double OutputY) const
{
	const double OutputRadius = FMath::Sqrt(OutputX * OutputX + OutputY * OutputY);
	const double RenderRadius = SolveInverseDistortion(OutputRadius, K1, K2, K3, K4, K5, K6);
	const double Scale = (OutputRadius > 1e-6) ? (RenderRadius / OutputRadius) : 1.0;
	return FVector2D(OutputX * Scale, OutputY * Scale);
}

FDistortionRenderConfig FKannalaBrandtDistortion::ComputeRenderConfig(const FIntPoint& OutputSizeXY, double FOutput,
	const FVector2D& /*PrincipalPoint*/) const
{
	FDistortionRenderConfig Config;
	Config.RenderSizeXY = OutputSizeXY;
	Config.FOutput = FOutput;

	// For K-B output, "radius" is a distorted angle (theta_d, radians):
	// pixel position = FOutput * theta_d. The tile's horizontal/vertical theta_d half-extents
	// are derived from its pixel size and the global FOutput.
	const double AspectRatio = static_cast<double>(OutputSizeXY.X) / static_cast<double>(OutputSizeXY.Y);
	const double OutputHorizRadius = (OutputSizeXY.X / 2.0) / FOutput;
	const double OutputVertRadius = (OutputSizeXY.Y / 2.0) / FOutput;

	// Sample tile corners and edge midpoints in tile-pixel-centered output coords. With
	// re-aim (AxisShift != 0) OutputToRender already accounts for the axis shift internally,
	// so the render samples it returns are in the child frame's tan-space relative to the
	// re-aimed optical axis — exactly what the projection matrix bounds need. Samples beyond the
	// physical branch are clamped radially to its edge, as in PixelOffsetToYawPitchDeg, so the
	// frustum stays deterministic; those output pixels themselves map to the sentinel.
	//
	// A sample at or behind the tile's horizon still has in-domain pixels between it and the tile
	// center whose tan grows without bound in the sample's direction, so it is counted at that
	// limit: its side of the frustum opens to the cap below. ComputeFisheyeTileLayouts splits into
	// quadrants well before a tile reaches that far, so this is a fallback for quadrants that still do.
	double MinRenderX = +TNumericLimits<double>::Max();
	double MaxRenderX = -TNumericLimits<double>::Max();
	double MinRenderY = +TNumericLimits<double>::Max();
	double MaxRenderY = -TNumericLimits<double>::Max();
	const double SX[] = {-OutputHorizRadius, OutputHorizRadius, -OutputHorizRadius, OutputHorizRadius, 0.0, 0.0, -OutputHorizRadius, OutputHorizRadius};
	const double SY[] = {-OutputVertRadius, -OutputVertRadius, OutputVertRadius, OutputVertRadius, -OutputVertRadius, OutputVertRadius, 0.0, 0.0};
	for (int32 I = 0; I < 8; ++I)
	{
		FVector Ray;
		OutputToChildRay(SX[I], SY[I], /*bClampToDomain=*/ true, Ray);
		const double Z = FMath::Max(Ray.Z, 1e-10);
		MinRenderX = FMath::Min(MinRenderX, Ray.X / Z);
		MaxRenderX = FMath::Max(MaxRenderX, Ray.X / Z);
		MinRenderY = FMath::Min(MinRenderY, Ray.Y / Z);
		MaxRenderY = FMath::Max(MaxRenderY, Ray.Y / Z);
	}

	// Tightly bound the actually-used render quadrant. For symmetric (centered) tiles this
	// reproduces the old behavior up to a sign — Min == -Max. For corner / off-axis tiles the
	// frustum collapses around the active quadrant, recovering the rasterizer pixels that were
	// previously wasted on empty regions of the symmetric frustum.
	//
	// Clamp each bound to tan(85°): samples near or past the tile's horizon project to huge tan
	// values, which would otherwise propagate into a degenerate projection matrix and a
	// single-point UV map. The 85° cap matches the legacy clamp on RenderFOVAngle (max 170° → tan(85°) frustum half-extent).
	const double MaxTanBound = FMath::Tan(FMath::DegreesToRadians(85.0));
	Config.TanLeft = FMath::Clamp(MinRenderX, -MaxTanBound, MaxTanBound);
	Config.TanRight = FMath::Clamp(MaxRenderX, -MaxTanBound, MaxTanBound);
	Config.TanTop = FMath::Clamp(MinRenderY, -MaxTanBound, MaxTanBound);
	Config.TanBottom = FMath::Clamp(MaxRenderY, -MaxTanBound, MaxTanBound);

	// Legacy RenderFOVAngle: tightest symmetric horizontal half-FOV that bounds the content,
	// constrained by aspect on the vertical axis. Kept for metadata consumers (Tile.FOVAngle,
	// ViewInitOptions.FOV); the actual projection uses the signed Tan bounds above.
	const double RequiredRenderHorizRadius = FMath::Max(
		FMath::Max(FMath::Abs(Config.TanLeft), FMath::Abs(Config.TanRight)),
		FMath::Max(FMath::Abs(Config.TanTop), FMath::Abs(Config.TanBottom)) * AspectRatio);
	Config.RenderFOVAngle = FMath::Clamp(FMath::RadiansToDegrees(FMath::Atan(RequiredRenderHorizRadius)) * 2.0, 1.0, 170.0);

	return Config;
}

FFisheyeTileAim ComputeFisheyeTileAim(const FLensModel& Model, double FOutput,
	double LDx, double RDx, double TDy, double BDy, double PixelCenterDx, double PixelCenterDy)
{
	FFisheyeTileAim Aim;
	if (FOutput <= 0.0)
	{
		return Aim;
	}

	const FTileBoundaryDirections Boundary = ComputeTileBoundaryDirections(Model, FOutput, LDx, RDx, TDy, BDy);
	DirectionToYawPitchDeg(ComputeBoundingConeAxis(Boundary), Aim.YawDeg, Aim.PitchDeg);
	Aim.FrustumHalfAngleDeg = ComputeFrustumHalfAngleDeg(Aim.YawDeg, Aim.PitchDeg, Boundary);

	// Forward-project the aim back to a pixel offset to recover the axis position in the
	// parent image plane, then express its displacement from the tile's pixel center in r_d units
	// (FOutput is pixels/r_d for the model's output unit).
	double DxAxis = 0.0;
	double DyAxis = 0.0;
	Model.YawPitchDegToPixelOffset(Aim.YawDeg, Aim.PitchDeg, FOutput, DxAxis, DyAxis);
	Aim.AxisShiftXRd = (DxAxis - PixelCenterDx) / FOutput;
	Aim.AxisShiftYRd = (DyAxis - PixelCenterDy) / FOutput;
	return Aim;
}

TArray<FFisheyeTileLayout> ComputeFisheyeTileLayouts(const FLensModel& Model, double FOutput,
	const FIntPoint& SizeXY, const FVector2D& PrincipalPoint, int32 FeatherPixels,
	bool bSplitHorizontal, bool bSplitVertical, FIntPoint& OutAtlasSize)
{
	// Feather is only meaningful where two tiles share an edge. With a single tile (no splits)
	// there are no seams, so F=0.
	const int32 F = (bSplitHorizontal || bSplitVertical) ? FMath::Max(0, FeatherPixels) : 0;

	// Per axis: each split half owns exactly its half of the image (the halves sum to the full
	// size) and covers F pixels more across the seam. An unsplit axis is one span covering it all.
	struct FSpan
	{
		int32 Owned;
		int32 OwnedOffset;
		int32 Covered;
	};
	const auto Spans = [F](int32 Size, bool bSplit)
	{
		TArray<FSpan, TInlineAllocator<2>> Result;
		if (!bSplit)
		{
			Result.Add({Size, 0, Size});
			return Result;
		}
		const int32 Low = FMath::CeilToInt32(Size / 2.0);
		Result.Add({Low, 0, Low + F});
		Result.Add({Size - Low, Low, Size - Low + F});
		return Result;
	};
	const TArray<FSpan, TInlineAllocator<2>> Columns = Spans(SizeXY.X, bSplitHorizontal);
	const TArray<FSpan, TInlineAllocator<2>> Rows = Spans(SizeXY.Y, bSplitVertical);

	// Optical-axis position within the output image. A non-zero principal point shifts it off the
	// geometric center; all aim geometry is measured from this point so off-axis rays land at the
	// right output pixels.
	const FVector2D OpticalCenter = OpticalCenterPixels(SizeXY, PrincipalPoint);

	// Covered spans sit flush against the image edge on their outer side and extend past the seam on
	// their inner side, so the first span's covered rect starts at 0 and the second's ends at Size.
	// Returns the span's [Low, High] edges as signed offsets from the optical center.
	const auto CoveredEdges = [](const FSpan& Span, int32 Index, int32 Size, double Center)
	{
		const double Low = (Index == 0) ? 0.0 : Size - Span.Covered;
		return TPair<double, double>(Low - Center, Low + Span.Covered - Center);
	};

	TArray<FFisheyeTileLayout> Layouts;
	bool bTileTooWide = false;
	int32 AtlasX = 0;
	int32 AtlasY = 0;
	for (int32 RowIndex = 0; RowIndex < Rows.Num(); ++RowIndex)
	{
		const FSpan& Row = Rows[RowIndex];
		const TPair<double, double> RowEdges = CoveredEdges(Row, RowIndex, SizeXY.Y, OpticalCenter.Y);
		AtlasX = 0;
		for (int32 ColumnIndex = 0; ColumnIndex < Columns.Num(); ++ColumnIndex)
		{
			const FSpan& Column = Columns[ColumnIndex];
			const TPair<double, double> ColumnEdges = CoveredEdges(Column, ColumnIndex, SizeXY.X, OpticalCenter.X);

			FFisheyeTileLayout& Layout = Layouts.AddDefaulted_GetRef();
			Layout.CoveredSizeXY = FIntPoint(Column.Covered, Row.Covered);
			Layout.AtlasOffset = FIntPoint(AtlasX, AtlasY);
			Layout.CoveredOffset = FIntPoint(ColumnIndex == 0 ? 0 : SizeXY.X - Column.Covered, RowIndex == 0 ? 0 : SizeXY.Y - Row.Covered);
			Layout.OwnedOffset = FIntPoint(Column.OwnedOffset, Row.OwnedOffset);
			Layout.OwnedSize = FIntPoint(Column.Owned, Row.Owned);

			// A single tile on a centered optical axis aims straight ahead with no re-aim. Otherwise
			// aim down the axis of the narrowest cone holding the covered rect (see ComputeFisheyeTileAim).
			if (bSplitHorizontal || bSplitVertical || !PrincipalPoint.IsNearlyZero())
			{
				Layout.Aim = ComputeFisheyeTileAim(Model, FOutput,
					ColumnEdges.Key, ColumnEdges.Value, RowEdges.Key, RowEdges.Value,
					0.5 * (ColumnEdges.Key + ColumnEdges.Value), 0.5 * (RowEdges.Key + RowEdges.Value));
			}
			else
			{
				Layout.Aim.FrustumHalfAngleDeg = ComputeFrustumHalfAngleDeg(0.0, 0.0, ComputeTileBoundaryDirections(Model, FOutput,
					ColumnEdges.Key, ColumnEdges.Value, RowEdges.Key, RowEdges.Value));
			}
			bTileTooWide |= Layout.Aim.FrustumHalfAngleDeg >= MaxFisheyeTileFrustumHalfAngleDeg;
			AtlasX += Column.Covered;
		}
		AtlasY += Row.Covered;
	}
	// A frustum opened that wide spends most of its pixels on its rim, and one that would have to
	// reach 90 degrees cannot cover its content at all. Quadrants are narrower, so they sample the
	// same image more densely.
	if (bTileTooWide && !(bSplitHorizontal && bSplitVertical))
	{
		return ComputeFisheyeTileLayouts(Model, FOutput, SizeXY, PrincipalPoint, FeatherPixels,
			/*bSplitHorizontal=*/ true, /*bSplitVertical=*/ true, OutAtlasSize);
	}

	OutAtlasSize = FIntPoint(AtlasX, AtlasY);
	return Layouts;
}

// ----------------------------------------------------------------------------------------
// Tile frustum fitting
// ----------------------------------------------------------------------------------------

bool FDistortionRenderConfig::RenderPointToFrustum(const FVector2D& RenderPoint, FVector2D& OutPoint) const
{
	if (RenderRotation.IsIdentity(0.0) && Skew == 0.0)
	{
		OutPoint = RenderPoint;
		return true;
	}
	const FVector Ray = RenderRotation.UnrotateVector(FVector(RenderPoint.X, RenderPoint.Y, 1.0));
	if (Ray.Z <= UE_DOUBLE_SMALL_NUMBER)
	{
		return false;
	}
	OutPoint = FVector2D((Ray.X + Skew * Ray.Y) / Ray.Z, Ray.Y / Ray.Z);
	return true;
}

FQuat FDistortionRenderConfig::GetRenderRotationUE() const
{
	// Optical (right, down, forward) to Unreal (forward, right, up). The axes change handedness, which
	// turns the sense of every rotation around: the vector part maps like an axis, then negates.
	return FQuat(-RenderRotation.Z, -RenderRotation.X, RenderRotation.Y, RenderRotation.W);
}

namespace
{
	// A frustum as a tile fit searches it, in the tile's aim frame. Forward leans by the tangents
	// (LeanX, LeanY); RasterX and RasterY are how far the render's horizontal and vertical directions
	// turn from level in the plane facing the camera. Equal angles are a roll, their difference a skew.
	struct FFrustumFitParams
	{
		double Values[4] = {0.0, 0.0, 0.0, 0.0};
	};

	struct FFrustumFitPose
	{
		FVector Forward;
		FVector RasterX;
		FVector RasterY;

		explicit FFrustumFitPose(const FFrustumFitParams& Params)
		{
			Forward = FVector(FMath::Tan(Params.Values[0]), FMath::Tan(Params.Values[1]), 1.0).GetSafeNormal();
			const FVector Right = FVector(Forward.Z, 0.0, -Forward.X).GetSafeNormal();
			const FVector Down = FVector::CrossProduct(Forward, Right);
			RasterX = FMath::Cos(Params.Values[2]) * Right + FMath::Sin(Params.Values[2]) * Down;
			RasterY = -FMath::Sin(Params.Values[3]) * Right + FMath::Cos(Params.Values[3]) * Down;
		}
	};

	// The rays a tile fit scores: the covered rect's outline, which its frustum must hold, and a grid
	// of output pixels with their ray's change per output pixel, which set how densely it must sample.
	struct FFrustumFitSamples
	{
		struct FPixel
		{
			FVector Ray;
			FVector RayPerX;
			FVector RayPerY;
		};
		TArray<FVector> Outline;
		TArray<FPixel> Pixels;
		FIntPoint SizeXY = FIntPoint::ZeroValue;
		// Whether part of the tile lies outside the lens's domain and shows nothing.
		bool bClipped = false;

		// Samples outside the lens's domain are dropped, and the outline follows the domain's edge
		// there instead, so the frustum still holds every pixel that shows something. Returns false
		// if the tile's center has no render point.
		bool Init(const FLensModel& Model, const FIntPoint& InSizeXY, double FOutput)
		{
			SizeXY = InSizeXY;
			const auto GetRay = [&](double X, double Y, FVector& OutRay)
			{
				FVector2D Render;
				if (!Model.TryOutputToRender((X - 0.5 * SizeXY.X) / FOutput, (Y - 0.5 * SizeXY.Y) / FOutput, Render))
				{
					return false;
				}
				OutRay = FVector(Render.X, Render.Y, 1.0);
				return true;
			};

			const FVector2D Center = 0.5 * FVector2D(SizeXY);
			FVector CenterRay;
			if (!GetRay(Center.X, Center.Y, CenterRay))
			{
				return false;
			}

			constexpr int32 NumPerEdge = 33;
			for (int32 I = 0; I < NumPerEdge; ++I)
			{
				const double Alpha = static_cast<double>(I) / (NumPerEdge - 1);
				for (const FVector2D& Point : { FVector2D(Alpha, 0.0), FVector2D(Alpha, 1.0), FVector2D(0.0, Alpha), FVector2D(1.0, Alpha) })
				{
					const FVector2D Edge = Point * FVector2D(SizeXY);
					FVector Ray;
					if (!GetRay(Edge.X, Edge.Y, Ray))
					{
						bClipped = true;
						Ray = CenterRay;
						double Inside = 0.0;
						double Beyond = 1.0;
						for (int32 Iteration = 0; Iteration < 30; ++Iteration)
						{
							const double Middle = 0.5 * (Inside + Beyond);
							const FVector2D Position = FMath::Lerp(Center, Edge, Middle);
							FVector MiddleRay;
							if (GetRay(Position.X, Position.Y, MiddleRay))
							{
								Inside = Middle;
								Ray = MiddleRay;
							}
							else
							{
								Beyond = Middle;
							}
						}
					}
					Outline.Add(Ray);
				}
			}

			constexpr int32 NumPerAxis = 17;
			constexpr double Step = 0.25;
			for (int32 J = 0; J < NumPerAxis; ++J)
			{
				const double Y = 0.5 + (SizeXY.Y - 1.0) * J / (NumPerAxis - 1);
				for (int32 I = 0; I < NumPerAxis; ++I)
				{
					const double X = 0.5 + (SizeXY.X - 1.0) * I / (NumPerAxis - 1);
					FPixel Pixel;
					FVector XPlus, XMinus, YPlus, YMinus;
					if (!GetRay(X, Y, Pixel.Ray) || !GetRay(X + Step, Y, XPlus) || !GetRay(X - Step, Y, XMinus)
						|| !GetRay(X, Y + Step, YPlus) || !GetRay(X, Y - Step, YMinus))
					{
						continue;
					}
					Pixel.RayPerX = (XPlus - XMinus) / (2.0 * Step);
					Pixel.RayPerY = (YPlus - YMinus) / (2.0 * Step);
					Pixels.Add(Pixel);
				}
			}
			return !Pixels.IsEmpty();
		}
	};

	// The frustum's bounds in the plane facing the camera, along its raster directions. Returns false
	// if it would have to open past 85 degrees, as ComputeRenderConfig never does.
	bool ComputeFitBounds(const FFrustumFitSamples& Samples, const FFrustumFitPose& Pose, FBox2D& OutBounds)
	{
		static const double MinForward = FMath::Cos(FMath::DegreesToRadians(85.0));
		OutBounds.Init();
		for (const FVector& Ray : Samples.Outline)
		{
			const double Forward = Ray | Pose.Forward;
			if (Forward < MinForward * Ray.Size())
			{
				return false;
			}
			OutBounds += FVector2D(Ray | Pose.RasterX, Ray | Pose.RasterY) / Forward;
		}
		return true;
	}

	// The UpsamplingFactor the frustum needs for one render pixel per output pixel, in the sparsest
	// direction at the sparsest pixel. See ComputeSamplingSigmas in TempoCamera.cpp.
	double ComputeFitRequiredUpsampling(const FFrustumFitSamples& Samples, const FFrustumFitParams& Params)
	{
		const FFrustumFitPose Pose(Params);
		FBox2D Bounds;
		if (!ComputeFitBounds(Samples, Pose, Bounds))
		{
			return TNumericLimits<double>::Max();
		}
		const FVector2D PixelsPerTan = FVector2D(Samples.SizeXY) / Bounds.GetSize();
		double MinSigmaSquared = TNumericLimits<double>::Max();
		for (const FFrustumFitSamples::FPixel& Pixel : Samples.Pixels)
		{
			const double InvForward = 1.0 / (Pixel.Ray | Pose.Forward);
			const FVector2D Point = FVector2D(Pixel.Ray | Pose.RasterX, Pixel.Ray | Pose.RasterY) * InvForward;
			const auto PixelsPer = [&](const FVector& RayPer)
			{
				return (FVector2D(RayPer | Pose.RasterX, RayPer | Pose.RasterY) - Point * (RayPer | Pose.Forward)) * InvForward * PixelsPerTan;
			};
			const FVector2D PerX = PixelsPer(Pixel.RayPerX);
			const FVector2D PerY = PixelsPer(Pixel.RayPerY);
			const double SumSquares = PerX.SizeSquared() + PerY.SizeSquared();
			const double Det = FVector2D::CrossProduct(PerX, PerY);
			MinSigmaSquared = FMath::Min(MinSigmaSquared,
				0.5 * (SumSquares - FMath::Sqrt(FMath::Max(0.0, SumSquares * SumSquares - 4.0 * Det * Det))));
		}
		return MinSigmaSquared > 0.0 ? 1.0 / FMath::Sqrt(MinSigmaSquared) : TNumericLimits<double>::Max();
	}

	// Steepest descent from Params over single parameters and pairs, halving the step whenever nothing
	// improves. Every move is tried both ways and the best taken, so a mirrored tile takes the mirrored
	// path. Leaves the best parameters in Params and returns the UpsamplingFactor they need.
	double SearchFrustumFit(const FFrustumFitSamples& Samples, bool bAllowSkew, FFrustumFitParams& Params)
	{
		constexpr double MoveDirections[][4] = {
			{1, 0, 0, 0}, {0, 1, 0, 0}, {0, 0, 1, 0}, {0, 0, 0, 1}, {0, 0, 1, 1}, {0, 0, 1, -1}, {1, 1, 0, 0}, {1, -1, 0, 0} };
		constexpr double MinImprovement = 1e-4;
		// The search takes a few dozen steps; this only bounds it.
		constexpr int32 MaxSteps = 200;

		double BestRequired = ComputeFitRequiredUpsampling(Samples, Params);
		double StepRadians = FMath::DegreesToRadians(8.0);
		for (int32 StepIndex = 0; StepIndex < MaxSteps && StepRadians > FMath::DegreesToRadians(0.2); ++StepIndex)
		{
			FFrustumFitParams StepBest;
			double StepRequired = TNumericLimits<double>::Max();
			for (const double (&Move)[4] : MoveDirections)
			{
				if (!bAllowSkew && Move[2] != Move[3])
				{
					continue;
				}
				for (const double Sign : {1.0, -1.0})
				{
					FFrustumFitParams Candidate = Params;
					for (int32 I = 0; I < 4; ++I)
					{
						Candidate.Values[I] += Sign * StepRadians * Move[I];
					}
					const double Required = ComputeFitRequiredUpsampling(Samples, Candidate);
					if (Required < StepRequired)
					{
						StepRequired = Required;
						StepBest = Candidate;
					}
				}
			}
			if (StepRequired < BestRequired * (1.0 - MinImprovement))
			{
				Params = StepBest;
				BestRequired = StepRequired;
			}
			else
			{
				StepRadians *= 0.5;
			}
		}
		return BestRequired;
	}
}

ETempoTileFrustumFit GetTileFrustumFit(bool bOptimize, int32 NumTiles)
{
	if (!bOptimize || NumTiles < 2)
	{
		return ETempoTileFrustumFit::Bounding;
	}
	return NumTiles == 2 ? ETempoTileFrustumFit::Aimed : ETempoTileFrustumFit::Skewed;
}

bool FitTileFrustum(const FLensModel& Model, const FIntPoint& OutputSizeXY, ETempoTileFrustumFit Fit, FDistortionRenderConfig& Config)
{
	if (Fit == ETempoTileFrustumFit::Bounding || OutputSizeXY.X <= 0 || OutputSizeXY.Y <= 0 || Config.FOutput <= 0.0)
	{
		return false;
	}
	FFrustumFitSamples Samples;
	if (!Samples.Init(Model, OutputSizeXY, Config.FOutput))
	{
		return false;
	}

	FFrustumFitParams Best;
	const double StartRequired = ComputeFitRequiredUpsampling(Samples, Best);
	const double BestRequired = SearchFrustumFit(Samples, /*bAllowSkew=*/ Fit == ETempoTileFrustumFit::Skewed, Best);
	// Config's own frustum opens as far as it can when part of the tile is outside the lens's domain,
	// so any fit improves on it.
	if (BestRequired == TNumericLimits<double>::Max() || (!Samples.bClipped && BestRequired > 0.99 * StartRequired))
	{
		return false;
	}

	const FFrustumFitPose Pose(Best);
	FBox2D Bounds;
	verify(ComputeFitBounds(Samples, Pose, Bounds));
	// A level image has its rows across the camera, so the camera's down is RasterY and its right is
	// perpendicular to it. What is left of RasterX along down is the skew.
	const FVector Down = Pose.RasterY;
	const FVector Right = FVector::CrossProduct(Down, Pose.Forward);
	const double RasterXAlongRight = Pose.RasterX | Right;
	Config.Skew = (Pose.RasterX | Down) / RasterXAlongRight;
	Config.RenderRotation = FQuat(FMatrix(Right, Down, Pose.Forward, FVector::ZeroVector));
	Config.TanLeft = Bounds.Min.X / RasterXAlongRight;
	Config.TanRight = Bounds.Max.X / RasterXAlongRight;
	Config.TanTop = Bounds.Min.Y;
	Config.TanBottom = Bounds.Max.Y;
	return true;
}

// ----------------------------------------------------------------------------------------
// Double Sphere
// ----------------------------------------------------------------------------------------

double FDoubleSphereDistortion::RadialProject(double Theta, double Xi, double Alpha)
{
	const double SinT = FMath::Sin(Theta);
	const double CosT = FMath::Cos(Theta);
	const double D2 = FMath::Sqrt(1.0 + 2.0 * Xi * CosT + Xi * Xi);
	const double Denom = Alpha * D2 + (1.0 - Alpha) * (Xi + CosT);
	if (FMath::Abs(Denom) < 1e-12)
	{
		return -1.0;
	}
	return SinT / Denom;
}

bool FDoubleSphereDistortion::ProjectRay(double X, double Y, double Z, double Xi, double Alpha, double& OutMx, double& OutMy)
{
	const double D1 = FMath::Sqrt(X*X + Y*Y + Z*Z);
	if (D1 < 1e-12)
	{
		OutMx = 0.0;
		OutMy = 0.0;
		return false;
	}
	const double Inner = Xi * D1 + Z;
	const double D2 = FMath::Sqrt(X*X + Y*Y + Inner * Inner);
	const double Denom = Alpha * D2 + (1.0 - Alpha) * Inner;
	if (Denom <= 1e-12)
	{
		// Outside the forward-projection validity region (point behind/beyond the model's horizon).
		OutMx = 0.0;
		OutMy = 0.0;
		return false;
	}
	OutMx = X / Denom;
	OutMy = Y / Denom;
	return true;
}

bool FDoubleSphereDistortion::UnprojectPoint(double Mx, double My, double Xi, double Alpha,
	double& OutX, double& OutY, double& OutZ)
{
	const double R2 = Mx * Mx + My * My;

	// When Alpha > 0.5, unprojection is only defined for r^2 <= 1 / (2*Alpha - 1).
	if (Alpha > 0.5)
	{
		const double MaxR2 = 1.0 / (2.0 * Alpha - 1.0);
		if (R2 > MaxR2)
		{
			OutX = 0.0; OutY = 0.0; OutZ = 1.0;
			return false;
		}
	}

	const double Inner = 1.0 - (2.0 * Alpha - 1.0) * R2;
	if (Inner < 0.0)
	{
		OutX = 0.0; OutY = 0.0; OutZ = 1.0;
		return false;
	}
	const double SqrtInner = FMath::Sqrt(Inner);
	const double DenomMz = Alpha * SqrtInner + (1.0 - Alpha);
	if (FMath::Abs(DenomMz) < 1e-12)
	{
		OutX = 0.0; OutY = 0.0; OutZ = 1.0;
		return false;
	}
	const double Mz = (1.0 - Alpha * Alpha * R2) / DenomMz;

	const double InnerBeta = Mz * Mz + (1.0 - Xi * Xi) * R2;
	if (InnerBeta < 0.0)
	{
		OutX = 0.0; OutY = 0.0; OutZ = 1.0;
		return false;
	}
	const double DenomBeta = Mz * Mz + R2;
	if (DenomBeta < 1e-20)
	{
		// Optical axis (Mx=My=0): the ray is straight along Z (+1 in our convention).
		OutX = 0.0; OutY = 0.0; OutZ = 1.0;
		return true;
	}
	const double Beta = (Mz * Xi + FMath::Sqrt(InnerBeta)) / DenomBeta;

	OutX = Beta * Mx;
	OutY = Beta * My;
	OutZ = Beta * Mz - Xi;
	return true;
}

double FDoubleSphereDistortion::ComputeFOutputForFullImage(const FIntPoint& FullImageSizeXY, double FullImageHFOVDeg) const
{
	if (FullImageSizeXY.X <= 0 || FullImageHFOVDeg <= 0.0)
	{
		return -1.0;
	}
	const double HalfHFOVRad = FMath::DegreesToRadians(FullImageHFOVDeg / 2.0);
	const double Rd = RadialProject(HalfHFOVRad, Xi, Alpha);
	if (Rd <= 0.0)
	{
		return -1.0;
	}
	return (FullImageSizeXY.X / 2.0) / Rd;
}

void FDoubleSphereDistortion::PixelOffsetToYawPitchDeg(double DxPixels, double DyPixels, double FOutput,
	double& OutYawDeg, double& OutPitchDeg) const
{
	OutYawDeg = 0.0;
	OutPitchDeg = 0.0;
	if (FOutput <= 0.0)
	{
		return;
	}
	// Joint 2D unprojection: find the single 3D ray that DS forward-projects to (Mx, My), then
	// decompose into (yaw, pitch_UE). Doing this 1D-per-axis (treating Dy=0 for yaw and Dx=0 for
	// pitch) yields independent angles whose combined 3D direction projects to a different point
	// than (Mx, My), leaving multi-degree gaps at diagonal tile seams.
	const double Mx = DxPixels / FOutput;
	const double My = DyPixels / FOutput;
	double X, Y, Z;
	if (!UnprojectPoint(Mx, My, Xi, Alpha, X, Y, Z))
	{
		return;
	}
	// (X, Y, Z) = R_Y(yaw) * R_X(-pitch_UE) * (0, 0, 1)
	//           = (sin(yaw)*cos(pitch_UE), -sin(pitch_UE), cos(yaw)*cos(pitch_UE))
	const double CosPitchUE = FMath::Sqrt(X * X + Z * Z);
	OutPitchDeg = FMath::RadiansToDegrees(FMath::Atan2(-Y, CosPitchUE));
	OutYawDeg = FMath::RadiansToDegrees(FMath::Atan2(X, Z));
}

void FDoubleSphereDistortion::YawPitchDegToPixelOffset(double YawDeg, double PitchDeg, double FOutput,
	double& OutDxPixels, double& OutDyPixels) const
{
	OutDxPixels = 0.0;
	OutDyPixels = 0.0;
	if (FOutput <= 0.0)
	{
		return;
	}
	// Inverse of PixelOffsetToYawPitchDeg: build the 3D ray for (yaw, pitch_UE) then forward-
	// project through DS to get (Mx, My).
	const double YawRad = FMath::DegreesToRadians(YawDeg);
	const double PitchUERad = FMath::DegreesToRadians(PitchDeg);
	const double CosYaw = FMath::Cos(YawRad);
	const double SinYaw = FMath::Sin(YawRad);
	const double CosPitch = FMath::Cos(PitchUERad);
	const double SinPitch = FMath::Sin(PitchUERad);
	// Same composition as in OutputToRender: dir = R_Y(yaw) * R_X(-pitch_UE) * (0,0,1).
	const double X = SinYaw * CosPitch;
	const double Y = -SinPitch;
	const double Z = CosYaw * CosPitch;
	double Mx = 0.0, My = 0.0;
	if (!ProjectRay(X, Y, Z, Xi, Alpha, Mx, My))
	{
		return;
	}
	OutDxPixels = Mx * FOutput;
	OutDyPixels = My * FOutput;
}

FVector2D FDoubleSphereDistortion::OutputToRender(double OutputX, double OutputY) const
{
	FVector2D Render;
	return TryOutputToRender(OutputX, OutputY, Render) ? Render : FVector2D(1e6, 1e6);
}

bool FDoubleSphereDistortion::TryOutputToRender(double OutputX, double OutputY, FVector2D& OutRender) const
{
	// OutputX/Y are tile-local r_d coords measured from the tile's pixel-rect center. To get
	// parent-frame coords we shift by the tile-pixel-center's r_d position in parent space,
	// which equals (axis projection) - (axis re-aim shift). With AxisShift=0 this reduces to
	// "tile pixel center == optical axis projection" (the original contract).
	//
	// The optical axis in the PARENT frame is R_Y(Az) * R_X(-El) (child→parent) applied to
	// (0, 0, 1). Forward-project that 3D direction through the parent's DS to find its r_d.
	double AxisCenterX = 0.0;
	double AxisCenterY = 0.0;
	if (FMath::Abs(AzimuthOffset) > 1e-10 || FMath::Abs(ElevationOffset) > 1e-10)
	{
		const double CosAz = FMath::Cos(AzimuthOffset);
		const double SinAz = FMath::Sin(AzimuthOffset);
		const double CosEl = FMath::Cos(ElevationOffset);
		const double SinEl = FMath::Sin(ElevationOffset);
		const double AxisX = SinAz * CosEl;
		const double AxisY = SinEl;
		const double AxisZ = CosAz * CosEl;
		if (!ProjectRay(AxisX, AxisY, AxisZ, Xi, Alpha, AxisCenterX, AxisCenterY))
		{
			AxisCenterX = 0.0;
			AxisCenterY = 0.0;
		}
	}

	const double ParentMx = AxisCenterX - AxisShiftXRd + OutputX;
	const double ParentMy = AxisCenterY - AxisShiftYRd + OutputY;

	// Closed-form unprojection to a 3D ray in parent frame.
	double RayX, RayY, RayZ;
	if (!UnprojectPoint(ParentMx, ParentMy, Xi, Alpha, RayX, RayY, RayZ))
	{
		return false;
	}

	// Rotate from parent frame to child frame: R_X(ElevationOffset) * R_Y(-AzimuthOffset).
	const double CosAz = FMath::Cos(AzimuthOffset);
	const double SinAz = FMath::Sin(AzimuthOffset);
	const double CosEl = FMath::Cos(ElevationOffset);
	const double SinEl = FMath::Sin(ElevationOffset);

	const double Rx1 = CosAz * RayX - SinAz * RayZ;
	const double Ry1 = RayY;
	const double Rz1 = SinAz * RayX + CosAz * RayZ;

	const double ChildX = Rx1;
	const double ChildY = CosEl * Ry1 - SinEl * Rz1;
	const double ChildZ = SinEl * Ry1 + CosEl * Rz1;

	if (ChildZ <= 1e-10)
	{
		return false;
	}

	OutRender = FVector2D(ChildX / ChildZ, ChildY / ChildZ);
	return true;
}

FDistortionRenderConfig FDoubleSphereDistortion::ComputeRenderConfig(const FIntPoint& OutputSizeXY, double FOutput,
	const FVector2D& /*PrincipalPoint*/) const
{
	FDistortionRenderConfig Config;
	Config.RenderSizeXY = OutputSizeXY;
	Config.FOutput = FOutput;

	// Tile-local r_d half-extents.
	const double AspectRatio = static_cast<double>(OutputSizeXY.X) / static_cast<double>(OutputSizeXY.Y);
	const double OutputHorizRadius = (OutputSizeXY.X / 2.0) / FOutput;
	const double OutputVertRadius = (OutputSizeXY.Y / 2.0) / FOutput;

	// Sample tile corners + edge midpoints. With re-aim, OutputToRender absorbs the axis shift
	// internally, so the returned render coords are already in the child frame's tan-space
	// relative to the re-aimed optical axis.
	double MinRenderX = +TNumericLimits<double>::Max();
	double MaxRenderX = -TNumericLimits<double>::Max();
	double MinRenderY = +TNumericLimits<double>::Max();
	double MaxRenderY = -TNumericLimits<double>::Max();
	const double SX[] = {-OutputHorizRadius, OutputHorizRadius, -OutputHorizRadius, OutputHorizRadius, 0.0, 0.0, -OutputHorizRadius, OutputHorizRadius};
	const double SY[] = {-OutputVertRadius, -OutputVertRadius, OutputVertRadius, OutputVertRadius, -OutputVertRadius, OutputVertRadius, 0.0, 0.0};
	for (int32 I = 0; I < 8; ++I)
	{
		const FVector2D Render = OutputToRender(SX[I], SY[I]);
		MinRenderX = FMath::Min(MinRenderX, Render.X);
		MaxRenderX = FMath::Max(MaxRenderX, Render.X);
		MinRenderY = FMath::Min(MinRenderY, Render.Y);
		MaxRenderY = FMath::Max(MaxRenderY, Render.Y);
	}

	// See FKannalaBrandtDistortion::ComputeRenderConfig for the rationale on this clamp. DS
	// hits the sentinel-propagation path much sooner because UnprojectPoint is only defined
	// on the disk R² < 1/(2α-1), which is a tighter constraint than KB's "front hemisphere".
	const double MaxTanBound = FMath::Tan(FMath::DegreesToRadians(85.0));
	Config.TanLeft = FMath::Clamp(MinRenderX, -MaxTanBound, MaxTanBound);
	Config.TanRight = FMath::Clamp(MaxRenderX, -MaxTanBound, MaxTanBound);
	Config.TanTop = FMath::Clamp(MinRenderY, -MaxTanBound, MaxTanBound);
	Config.TanBottom = FMath::Clamp(MaxRenderY, -MaxTanBound, MaxTanBound);

	const double RequiredRenderHorizRadius = FMath::Max(
		FMath::Max(FMath::Abs(Config.TanLeft), FMath::Abs(Config.TanRight)),
		FMath::Max(FMath::Abs(Config.TanTop), FMath::Abs(Config.TanBottom)) * AspectRatio);
	Config.RenderFOVAngle = FMath::Clamp(FMath::RadiansToDegrees(FMath::Atan(RequiredRenderHorizRadius)) * 2.0, 1.0, 170.0);

	return Config;
}

// ----------------------------------------------------------------------------------------
// FOV validation and calibration
// ----------------------------------------------------------------------------------------

TArray<FTempoFOVProblem> FindFOVProblems(const FTempoLensParameters& LensParameters, const FIntPoint& SizeXY, double FOVAngle)
{
	TArray<FTempoFOVProblem> Problems;
	auto Report = [&Problems](int32 Key, FString&& Message, bool bCornersOnly = false)
	{
		Problems.Add(FTempoFOVProblem{ Key, MoveTemp(Message), bCornersOnly });
	};

	if (LensParameters.IsSingleCapture())
	{
		const TCHAR* ModelName = TEXT("Pinhole");
		if (LensParameters.LensModel == ETempoLensModel::Rational) ModelName = TEXT("Rational");
		else if (LensParameters.LensModel == ETempoLensModel::BrownConrady) ModelName = TEXT("BrownConrady");

		if (FOVAngle > 170.0)
		{
			Report(0, FString::Printf(TEXT("%s FOVAngle %.2f exceeds max 170 degrees."), ModelName, FOVAngle));
		}

		// Barrel distortion peaks at a critical source radius beyond which forward distortion is
		// non-monotonic and the inverse Newton-Raphson solve cannot converge. Translate that
		// source-side limit (along the diagonal — the longest axis through the image plane) back
		// into a maximum representable horizontal FOV.
		double MaxRenderRad = -1.0;
		if (LensParameters.LensModel == ETempoLensModel::BrownConrady)
		{
			MaxRenderRad = FBrownConradyDistortion::ComputeMaxRenderRadius(
				LensParameters.K1, LensParameters.K2, LensParameters.K3);
		}
		else if (LensParameters.LensModel == ETempoLensModel::Rational)
		{
			MaxRenderRad = FRationalDistortion::ComputeMaxRenderRadius(
				LensParameters.K1, LensParameters.K2, LensParameters.K3,
				LensParameters.K4, LensParameters.K5, LensParameters.K6);
		}
		if (MaxRenderRad > 0.0 && SizeXY.X > 0 && SizeXY.Y > 0)
		{
			const double AspectRatio = static_cast<double>(SizeXY.X) / static_cast<double>(SizeXY.Y);
			const double DiagOverHoriz = FMath::Sqrt(1.0 + 1.0 / (AspectRatio * AspectRatio));
			const double MaxHorizSourceRad = MaxRenderRad / DiagOverHoriz;
			const double MaxFOVDeg = 2.0 * FMath::RadiansToDegrees(FMath::Atan(MaxHorizSourceRad));
			if (FOVAngle > MaxFOVDeg)
			{
				Report(7, FString::Printf(TEXT("%s FOVAngle %.2f exceeds parameter-implied max %.2f. Inverse distortion (Newton-Raphson) cannot converge for some pixels with the current K coefficients."), ModelName, FOVAngle, MaxFOVDeg), /*bCornersOnly=*/ true);
			}
		}
	}
	else if (LensParameters.LensModel == ETempoLensModel::DoubleSphere)
	{
		const double VerticalFOV = FOVAngle * static_cast<double>(SizeXY.Y) / static_cast<double>(SizeXY.X);
		if (FOVAngle > 240.0)
		{
			Report(1, FString::Printf(TEXT("DoubleSphere FOVAngle %.2f exceeds max 240 degrees."), FOVAngle));
		}
		if (VerticalFOV > 240.0)
		{
			Report(2, FString::Printf(TEXT("DoubleSphere VerticalFOV %.2f (derived) exceeds max 240 degrees."), VerticalFOV));
		}
		if (LensParameters.Alpha < 0.0f || LensParameters.Alpha > 1.0f)
		{
			Report(3, FString::Printf(TEXT("DoubleSphere Alpha %.3f outside [0, 1]."), LensParameters.Alpha));
		}
		if (LensParameters.Xi < -1.0f || LensParameters.Xi > 1.0f)
		{
			Report(4, FString::Printf(TEXT("DoubleSphere Xi %.3f outside [-1, 1]."), LensParameters.Xi));
		}
	}
	else
	{
		const double VerticalFOV = FOVAngle * static_cast<double>(SizeXY.Y) / static_cast<double>(SizeXY.X);
		if (FOVAngle > 240.0)
		{
			Report(5, FString::Printf(TEXT("Equidistant FOVAngle %.2f exceeds max 240 degrees."), FOVAngle));
		}
		if (VerticalFOV > 240.0)
		{
			Report(6, FString::Printf(TEXT("Equidistant VerticalFOV %.2f (derived) exceeds max 240 degrees."), VerticalFOV));
		}

		// The farthest image corner must stay on the polynomial's physical branch; pixels beyond
		// ThetaDMax have no physical inverse and render as out-of-domain. The branch ends either
		// where K1-K4 bend the polynomial over (ThetaMax < PI) or at the 180-degree cap.
		const FKannalaBrandtDistortion Model(LensParameters.K1, LensParameters.K2, LensParameters.K3, LensParameters.K4, 0.0, 0.0);
		const double FOutput = Model.ComputeFOutputForFullImage(SizeXY, FOVAngle);
		if (FOutput > 0.0 && SizeXY.Y > 0)
		{
			const FVector2D OpticalCenter = OpticalCenterPixels(SizeXY, LensParameters.GetClampedPrincipalPoint());
			const double FarX = FMath::Max(OpticalCenter.X, SizeXY.X - OpticalCenter.X);
			const double FarY = FMath::Max(OpticalCenter.Y, SizeXY.Y - OpticalCenter.Y);
			const double CornerThetaD = FMath::Sqrt(FarX * FarX + FarY * FarY) / FOutput;
			if (CornerThetaD >= Model.ThetaDMax)
			{
				if (Model.ThetaMax < UE_DOUBLE_PI)
				{
					Report(9, FString::Printf(TEXT("Equidistant K1-K4 peak at theta_d %.4f (theta %.4f rad), inside the image (farthest corner theta_d %.4f). Pixels beyond the peak have no physical inverse and render as out-of-domain."),
						Model.ThetaDMax, Model.ThetaMax, CornerThetaD), /*bCornersOnly=*/ true);
				}
				else
				{
					Report(9, FString::Printf(TEXT("Equidistant FOVAngle %.2f at %dx%d puts the farthest image corner at theta_d %.4f, past the 180-degree limit (theta_d %.4f). Pixels beyond it render as out-of-domain; reduce FOVAngle or the aspect ratio."),
						FOVAngle, SizeXY.X, SizeXY.Y, CornerThetaD, Model.ThetaDMax), /*bCornersOnly=*/ true);
				}
			}
		}
	}

	// PrincipalPoint is a normalized offset from the image center; |offset| >= 0.5 places the
	// optical axis at or outside the image edge, which is non-physical and breaks frustum sizing.
	// Applies to every model (single-capture and fisheye).
	if (FMath::Abs(LensParameters.PrincipalPoint.X) >= 0.5 || FMath::Abs(LensParameters.PrincipalPoint.Y) >= 0.5)
	{
		Report(8, FString::Printf(TEXT("PrincipalPoint (%.3f, %.3f) is out of range; each component must be within (-0.5, 0.5) (normalized offset from image center)."),
			LensParameters.PrincipalPoint.X, LensParameters.PrincipalPoint.Y));
	}

	return Problems;
}

bool SolveFOVForFocalLength(const FTempoLensParameters& LensParameters, const FIntPoint& SizeXY, double FocalLength, double& OutFOVAngle)
{
	if (SizeXY.X <= 0 || SizeXY.Y <= 0 || !(FocalLength > 0.0))
	{
		return false;
	}

	const TUniquePtr<FLensModel> Model = CreateLensModel(LensParameters, 0.0, 0.0);
	auto Focal = [&Model, &SizeXY](double FOV) { return Model->ComputeFOutputForFullImage(SizeXY, FOV); };
	// The physical branch is where the focal length still falls as the FOV grows and the camera
	// renders the image, if not always its corners. Past it a barrel lens folds back and Double Sphere's projection turns down, so
	// the same focal length recurs at a FOV that renders the wrong image.
	constexpr double SlopeStepDeg = 1e-4;
	auto OnBranch = [&](double FOV)
	{
		const double F = Focal(FOV);
		return F > 0.0 && Focal(FOV + SlopeStepDeg) < F
			&& !FindFOVProblems(LensParameters, SizeXY, FOV).ContainsByPredicate([](const FTempoFOVProblem& Problem) { return !Problem.bCornersOnly; });
	};
	// Stop once the FOV no longer changes as a float, the precision the camera stores it at.
	auto Bisect = [](double Low, double High, auto&& IsLow)
	{
		for (int32 Iteration = 0; Iteration < 100 && static_cast<float>(Low) != static_cast<float>(High); ++Iteration)
		{
			const double Mid = 0.5 * (Low + High);
			(IsLow(Mid) ? Low : High) = Mid;
		}
		return Low;
	};

	constexpr double MinFOVDeg = 1e-3;
	const double MaxFOVDeg = LensParameters.IsSingleCapture() ? 170.0 : 240.0;
	if (!OnBranch(MinFOVDeg) || FocalLength > Focal(MinFOVDeg))
	{
		return false;
	}

	// Scan for the first FOV off the branch, then bisect for the branch's end.
	constexpr int32 ScanSteps = 512;
	double BranchEnd = MaxFOVDeg;
	double PrevFOV = MinFOVDeg;
	for (int32 Step = 1; Step <= ScanSteps; ++Step)
	{
		const double FOV = MinFOVDeg + (MaxFOVDeg - MinFOVDeg) * Step / ScanSteps;
		if (!OnBranch(FOV))
		{
			BranchEnd = Bisect(PrevFOV, FOV, OnBranch);
			break;
		}
		PrevFOV = FOV;
	}
	if (FocalLength < Focal(BranchEnd))
	{
		return false;
	}

	// The camera stores the FOV as a float, which can round past the branch's end.
	float FOVAngle = static_cast<float>(Bisect(MinFOVDeg, BranchEnd, [&](double FOV) { return Focal(FOV) >= FocalLength; }));
	if (FOVAngle > BranchEnd)
	{
		FOVAngle = std::nextafter(FOVAngle, 0.0f);
	}
	OutFOVAngle = FOVAngle;
	return true;
}
