// Copyright Tempo Simulation, LLC. All Rights Reserved

#pragma once

#include "CoreMinimal.h"
#include "Math/MathFwd.h"
#include "Math/IntPoint.h"

#include "TempoLensModels.generated.h"

UENUM(BlueprintType)
enum class ETempoLensModel : uint8
{
	Pinhole       UMETA(DisplayName="Pinhole", ToolTip="No distortion. Single capture, max 170 degree FOV."),
	BrownConrady  UMETA(DisplayName="Brown-Conrady", ToolTip="Standard radial lens distortion. Single capture, max 170 degree FOV."),
	Rational      UMETA(DisplayName="Rational", ToolTip="Rational radial distortion (numerator K1-K3, denominator K4-K6). Single capture, max 170 degree FOV."),
	KannalaBrandt UMETA(DisplayName="KannalaBrandt (Fisheye)", ToolTip="Equidistant fisheye projection. Supports up to 240 degree FOV using multiple captures."),
	DoubleSphere  UMETA(DisplayName="DoubleSphere (Fisheye)", ToolTip="Double Sphere fisheye projection (Usenko et al. 2018). Closed-form unprojection. Supports up to 240 degree FOV using multiple captures."),
};

USTRUCT(BlueprintType)
struct FTempoLensParameters
{
	GENERATED_BODY()

	UPROPERTY(EditAnywhere, BlueprintReadWrite)
	ETempoLensModel LensModel = ETempoLensModel::Pinhole;

	// K1-K3 are used by Brown-Conrady, Rational, and Kannala-Brandt models.
	UPROPERTY(EditAnywhere, BlueprintReadWrite, meta = (EditCondition = "LensModel == ETempoLensModel::BrownConrady || LensModel == ETempoLensModel::Rational || LensModel == ETempoLensModel::KannalaBrandt"))
	float K1 = 0.0f;
	UPROPERTY(EditAnywhere, BlueprintReadWrite, meta = (EditCondition = "LensModel == ETempoLensModel::BrownConrady || LensModel == ETempoLensModel::Rational || LensModel == ETempoLensModel::KannalaBrandt"))
	float K2 = 0.0f;
	UPROPERTY(EditAnywhere, BlueprintReadWrite, meta = (EditCondition = "LensModel == ETempoLensModel::BrownConrady || LensModel == ETempoLensModel::Rational || LensModel == ETempoLensModel::KannalaBrandt"))
	float K3 = 0.0f;
	// K4 is used by Rational (denominator) and Kannala-Brandt (numerator).
	UPROPERTY(EditAnywhere, BlueprintReadWrite, meta = (EditCondition = "LensModel == ETempoLensModel::Rational || LensModel == ETempoLensModel::KannalaBrandt"))
	float K4 = 0.0f;
	// K5 and K6 are denominator coefficients only used by the Rational distortion model.
	UPROPERTY(EditAnywhere, BlueprintReadWrite, meta = (EditCondition = "LensModel == ETempoLensModel::Rational", ToolTip = "Only used by the Rational distortion model."))
	float K5 = 0.0f;
	UPROPERTY(EditAnywhere, BlueprintReadWrite, meta = (EditCondition = "LensModel == ETempoLensModel::Rational", ToolTip = "Only used by the Rational distortion model."))
	float K6 = 0.0f;

	// Double Sphere parameters. Xi controls the offset of the second sphere; Alpha blends between
	// pinhole-like (0) and pure unit-sphere (1) projection.
	UPROPERTY(EditAnywhere, BlueprintReadWrite, meta = (EditCondition = "LensModel == ETempoLensModel::DoubleSphere", ToolTip = "Only used by the DoubleSphere distortion model. Range [-1, 1]."))
	float Xi = 0.0f;
	UPROPERTY(EditAnywhere, BlueprintReadWrite, meta = (EditCondition = "LensModel == ETempoLensModel::DoubleSphere", ToolTip = "Only used by the DoubleSphere distortion model. Range [0, 1]."))
	float Alpha = 0.5f;

	// Principal point (optical-axis intersection with the sensor), expressed as a normalized offset
	// from the image center: (0, 0) = centered, X positive = right, Y positive = down, in fractions
	// of image width/height. A value of (0.1, 0) shifts the optical center 10% of the image width to
	// the right. Honored by every lens model — the single-capture models (Pinhole, Brown-Conrady,
	// Rational) shift the distortion center and render frustum; the fisheye models (Kannala-Brandt,
	// Double Sphere) shift the per-tile aim. Each component must stay within (-0.5, 0.5).
	UPROPERTY(EditAnywhere, BlueprintReadWrite, meta = (ToolTip = "Optical center offset from image center, normalized by image width/height. (0,0) = centered."))
	FVector2D PrincipalPoint = FVector2D::ZeroVector;

	// True for the single-capture (non-tiled) radial models: Pinhole, Brown-Conrady, Rational.
	// These realize the principal point via an asymmetric render frustum + shifted distortion map.
	bool IsSingleCapture() const
	{
		return LensModel == ETempoLensModel::Pinhole
			|| LensModel == ETempoLensModel::BrownConrady
			|| LensModel == ETempoLensModel::Rational;
	}

	// True for the tile-aware fisheye models: Kannala-Brandt, Double Sphere. Complement of
	// IsSingleCapture(); these realize the principal point via per-tile aim/axis-shift geometry.
	bool IsFisheye() const { return !IsSingleCapture(); }

	// PrincipalPoint clamped to the documented open interval (-0.5, 0.5) per component. The geometry
	// (frustum sizing, tile aim, reported intrinsics) uses this rather than the raw value so an
	// out-of-range principal point — which can be set programmatically, bypassing ValidateFOV — can
	// never place the optical axis at/outside the image edge and produce a degenerate frustum.
	// ValidateFOV still reports the raw out-of-range value.
	FVector2D GetClampedPrincipalPoint() const
	{
		constexpr double Limit = 0.5 - UE_DOUBLE_KINDA_SMALL_NUMBER;
		return FVector2D(FMath::Clamp<double>(PrincipalPoint.X, -Limit, Limit),
			FMath::Clamp<double>(PrincipalPoint.Y, -Limit, Limit));
	}

	bool operator==(const FTempoLensParameters& Other) const = default;
};

// Optical-center pixel position for an image of the given size and a normalized principal-point
// offset from the image center (X right, Y down, in fractions of width/height); (0,0) = centered.
// Single source of truth for the "center = Size * (0.5 + pp)" convention shared by the reported
// intrinsics (Cx, Cy), the fisheye tile geometry, and the distortion-map fill.
inline FVector2D OpticalCenterPixels(const FIntPoint& SizeXY, const FVector2D& PrincipalPoint)
{
	return FVector2D(SizeXY.X * (0.5 + PrincipalPoint.X), SizeXY.Y * (0.5 + PrincipalPoint.Y));
}

// The principal point in a calibration's pixel coordinates, OpenCV's and ROS's convention, which
// puts pixel centers on integers: a centered principal point is ((W-1)/2, (H-1)/2), half a pixel
// before OpticalCenterPixels' continuous W/2.
inline FVector2D PrincipalPointToPixels(const FIntPoint& SizeXY, const FVector2D& PrincipalPoint)
{
	return OpticalCenterPixels(SizeXY, PrincipalPoint) - FVector2D(0.5, 0.5);
}

// Inverse of PrincipalPointToPixels: a calibration's principal point in pixels (OpenCV convention)
// to the normalized offset from the image center that FTempoLensParameters stores.
inline FVector2D PrincipalPointFromPixels(const FIntPoint& SizeXY, const FVector2D& PrincipalPointPixels)
{
	return FVector2D((PrincipalPointPixels.X + 0.5) / SizeXY.X - 0.5, (PrincipalPointPixels.Y + 0.5) / SizeXY.Y - 0.5);
}

// Configuration for the perspective render needed to produce a distorted output image.
struct TEMPOSENSORS_API FDistortionRenderConfig
{
	// The horizontal FOV for UE's perspective projection (degrees). For off-axis frustums this is
	// the legacy "smallest symmetric FOV that bounds the content" — preserved so consumers that
	// only need a coarse FOV (UI, log warnings, ViewInfo) keep working.
	float RenderFOVAngle = 90.0f;
	// The render target size.
	FIntPoint RenderSizeXY = FIntPoint::ZeroValue;
	// Focal length for the output (distorted) image, in pixels.
	double FOutput = 0.0;

	// Signed tan-space bounds of the perspective frustum (axis-centered Y-down, view-space x/z and
	// y/z extents). For symmetric (centered) tiles TanLeft = -TanRight and TanTop = -TanBottom; for
	// off-axis tiles these bound the actually-used render quadrant tightly so the rasterizer stops
	// wasting pixels on empty regions of the symmetric frustum. The projection matrix and the
	// distortion map UV normalization are both derived from these.
	double TanLeft = -1.0;
	double TanRight = 1.0;
	double TanTop = -1.0;
	double TanBottom = 1.0;

	// Set by FitTileFrustum; identity and zero otherwise. RenderRotation turns the render camera away
	// from the tile's aim (optical axes: X right, Y down, Z forward). Skew shears the frustum: the
	// horizontal bounds above, and the render's horizontal UV, measure tan_x + Skew * tan_y instead
	// of tan_x, so the frustum's left and right sides lean while its top and bottom stay level.
	FQuat RenderRotation = FQuat::Identity;
	double Skew = 0.0;

	// Where the lens model's render point (its tangents about the tile's aim) lands in the plane the
	// bounds above are measured in. Returns false if it is behind the turned camera.
	bool RenderPointToFrustum(const FVector2D& RenderPoint, FVector2D& OutPoint) const;

	// RenderRotation in Unreal's axes (X forward, Y right, Z up), to apply after the tile's aim.
	FQuat GetRenderRotationUE() const;
};

// Base class for distortion models. Given a pixel position in the output (distorted)
// image, computes the normalized UV coordinates in the render (perspective) image.
// All coordinates are relative to the optical center and normalized by focal length.
struct TEMPOSENSORS_API FLensModel
{
	virtual ~FLensModel() = default;

	// For a point at (OutputX, OutputY) in the output image plane (normalized by output
	// focal length), return the corresponding (RenderX, RenderY) in the render image plane
	// (normalized by render focal length).
	virtual FVector2D OutputToRender(double OutputX, double OutputY) const = 0;

	// OutputToRender that reports whether a render point exists: false when the output point has
	// no physical ray (beyond the model's domain) or its ray lies behind the render camera, in
	// which case OutRender is unspecified. Models that can fail override this; the others always
	// succeed.
	virtual bool TryOutputToRender(double OutputX, double OutputY, FVector2D& OutRender) const
	{
		OutRender = OutputToRender(OutputX, OutputY);
		return true;
	}

	// Compute the perspective render configuration for a tile of the given output pixel size,
	// given the global output focal length (pixels per the model's output unit — this unit
	// differs by model: r_d in normalized image plane, theta_d in radians, etc.). The returned
	// FOutput equals the input FOutput; the model fills in RenderSizeXY plus signed
	// Tan{Left,Right,Top,Bottom} frustum bounds. RenderFOVAngle is also populated as the legacy
	// symmetric-FOV best fit (used by metadata consumers; not by the projection matrix or UV map).
	// PrincipalPoint is the optical center as a normalized offset from the output rect center
	// (X right, Y down, in fractions of width/height); (0,0) = centered. A non-zero principal point
	// makes the frustum asymmetric. Only single-capture models honor it; tile-aware models ignore it.
	virtual FDistortionRenderConfig ComputeRenderConfig(const FIntPoint& OutputSizeXY, double FOutput,
		const FVector2D& PrincipalPoint = FVector2D::ZeroVector) const = 0;

	// Compute the global output focal length (pixels per output unit) for a full image with the
	// given pixel size and physical horizontal FOV. Tile-aware (fisheye) models override this;
	// single-capture models return -1 to signal "not applicable" (the camera doesn't ask).
	virtual double ComputeFOutputForFullImage(const FIntPoint& FullImageSizeXY, double FullImageHFOVDeg) const { return -1.0; }

	// For multi-tile rendering: convert a 2D pixel offset (signed, from the full output image's
	// optical center) to the (yaw, pitch) at which a tile centered there should aim its perspective
	// render. Joint conversion (rather than per-axis) is required for diagonal tiles (4-tile case):
	// the 2D unprojection of (Dx, Dy) gives one 3D ray, which decomposes into a single (yaw, pitch)
	// pair whose forward projection lands back at (Dx, Dy). Doing yaw and pitch independently
	// from 1D unprojections yields a different 3D direction whose projection misses (Dx, Dy) by
	// several degrees — visible as gaps at diagonal tile seams.
	// Default 0 = single-capture.
	virtual void PixelOffsetToYawPitchDeg(double DxPixels, double DyPixels, double FOutput,
		double& OutYawDeg, double& OutPitchDeg) const
	{
		OutYawDeg = 0.0;
		OutPitchDeg = 0.0;
	}

	// Forward projection: given a tile aim direction (yaw, pitch) in the full-image frame,
	// return the pixel offset where that ray lands in the parent's distorted output plane.
	// Inverse of PixelOffsetToYawPitchDeg up to model-defined approximation. Used by the camera
	// to derive the per-tile axis shift when re-aiming the optical axis off the tile pixel center.
	virtual void YawPitchDegToPixelOffset(double YawDeg, double PitchDeg, double FOutput,
		double& OutDxPixels, double& OutDyPixels) const
	{
		OutDxPixels = 0.0;
		OutDyPixels = 0.0;
	}
};

// Base for radial (non-equidistant) distortion models that share the same ComputeRenderConfig
// structure: forward/inverse distortion functions plus a barrel/pincushion determination.
// Subclasses implement Distort, Undistort, IsBarrel, and GetMaxOutputRadius; this base
// provides the common ComputeRenderConfig implementation in terms of those primitives.
struct TEMPOSENSORS_API FRadialDistortionBase : FLensModel
{
	// Forward distortion: undistorted radius -> distorted output radius.
	virtual double Distort(double R) const = 0;

	// Inverse distortion: distorted output radius -> undistorted radius (Newton-Raphson).
	virtual double Undistort(double Rd) const = 0;

	// Returns true for barrel distortion (corners pushed outward), which means the image
	// diagonal — not the horizontal — is the limiting factor for the render FOV.
	virtual bool IsBarrel() const = 0;

	// Maximum distorted output radius for barrel feasibility check. Returns -1 if not applicable.
	virtual double GetMaxOutputRadius() const { return -1.0; }

	// Model name used in log warnings.
	virtual const TCHAR* GetModelName() const = 0;

	// Default for PrincipalPoint is declared once on the base pure-virtual; C++ binds default args by
	// the static call-expression type, so repeating it on overrides is a latent hazard if it drifts.
	virtual FDistortionRenderConfig ComputeRenderConfig(const FIntPoint& OutputSizeXY, double FOutput,
		const FVector2D& PrincipalPoint) const override;

	// Single-capture models compute FOutput from physical FOV via Distort(tan(half-FOV)).
	virtual double ComputeFOutputForFullImage(const FIntPoint& FullImageSizeXY, double FullImageHFOVDeg) const override;
};

// Brown-Conrady radial distortion model.
// Distortion: r_d = r * (1 + K1*r^2 + K2*r^4 + K3*r^6)
// The inverse (output -> render) requires Newton-Raphson root finding.
struct TEMPOSENSORS_API FBrownConradyDistortion : FRadialDistortionBase
{
	double K1 = 0.0;
	double K2 = 0.0;
	double K3 = 0.0;

	FBrownConradyDistortion(double InK1, double InK2, double InK3)
		: K1(InK1), K2(InK2), K3(InK3) {}

	virtual FVector2D OutputToRender(double OutputX, double OutputY) const override;

	virtual double Distort(double R) const override { return SolveDistortion(R, K1, K2, K3); }
	virtual double Undistort(double Rd) const override { return SolveInverseDistortion(Rd, K1, K2, K3); }
	virtual bool IsBarrel() const override { return K1 <= 0.0; }
	virtual double GetMaxOutputRadius() const override { return ComputeMaxOutputRadius(K1, K2, K3); }
	virtual const TCHAR* GetModelName() const override { return TEXT("Brown-Conrady"); }

	// Forward distortion: given a render (undistorted) radius, compute the output (distorted) radius.
	static double SolveDistortion(double RenderRadius, double K1, double K2, double K3);

	// Inverse distortion: given an output (distorted) radius, solve for the render (undistorted) radius.
	// Uses Newton-Raphson to invert: R * (1 + K1*R^2 + K2*R^4 + K3*R^6) = OutputRadius
	static double SolveInverseDistortion(double OutputRadius, double K1, double K2, double K3);

	// Compute the maximum output (distorted) radius for barrel distortion (K1 < 0).
	// Returns -1.0 if distortion is not barrel (K1 >= 0) or has no finite limit.
	static double ComputeMaxOutputRadius(double K1, double K2, double K3);

	// Source-side critical radius where forward distortion peaks (Distort'(R) = 0). Beyond this
	// render radius the inverse (Newton-Raphson) cannot converge — so any pixel whose source
	// radius exceeds it is unrepresentable. Returns -1.0 for non-barrel models.
	static double ComputeMaxRenderRadius(double K1, double K2, double K3);
};

// Rational radial distortion model.
// Distortion: r_d = r * (1 + K1*r^2 + K2*r^4 + K3*r^6) / (1 + K4*r^2 + K5*r^4 + K6*r^6)
// The inverse (output -> render) requires Newton-Raphson root finding.
// When K4=K5=K6=0 this reduces to the Brown-Conrady model.
struct TEMPOSENSORS_API FRationalDistortion : FRadialDistortionBase
{
	double K1 = 0.0;
	double K2 = 0.0;
	double K3 = 0.0;
	double K4 = 0.0;
	double K5 = 0.0;
	double K6 = 0.0;

	FRationalDistortion(double InK1, double InK2, double InK3, double InK4, double InK5, double InK6)
		: K1(InK1), K2(InK2), K3(InK3), K4(InK4), K5(InK5), K6(InK6) {}

	virtual FVector2D OutputToRender(double OutputX, double OutputY) const override;

	virtual double Distort(double R) const override { return SolveDistortion(R, K1, K2, K3, K4, K5, K6); }
	virtual double Undistort(double Rd) const override { return SolveInverseDistortion(Rd, K1, K2, K3, K4, K5, K6); }
	// At small r the ratio ≈ 1 + (K1-K4)*r^2 + ..., so the net first-order coefficient drives barrel/pincushion.
	virtual bool IsBarrel() const override { return (K1 - K4) <= 0.0; }
	virtual double GetMaxOutputRadius() const override { return ComputeMaxOutputRadius(K1, K2, K3, K4, K5, K6); }
	virtual const TCHAR* GetModelName() const override { return TEXT("Rational"); }

	// Forward distortion: given a render (undistorted) radius, compute the output (distorted) radius.
	static double SolveDistortion(double R, double K1, double K2, double K3, double K4, double K5, double K6);

	// Inverse distortion: given an output (distorted) radius, solve for the render (undistorted) radius.
	// Uses Newton-Raphson to invert: R * N(R^2) / D(R^2) = Rd
	static double SolveInverseDistortion(double Rd, double K1, double K2, double K3, double K4, double K5, double K6);

	// Numerically finds the critical radius where d(r_d)/dr = 0, then returns the corresponding r_d.
	// Returns -1.0 if the model is pincushion-like ((K1-K4) >= 0) or no critical point is found.
	static double ComputeMaxOutputRadius(double K1, double K2, double K3, double K4, double K5, double K6);

	// Source-side critical radius where forward distortion peaks. See FBrownConradyDistortion::ComputeMaxRenderRadius.
	static double ComputeMaxRenderRadius(double K1, double K2, double K3, double K4, double K5, double K6);
};

// Equidistant (spherical) projection model for Lidar.
// Maps from an equidistant output where pixel position is proportional to angle
// (azimuth horizontally, elevation vertically) to perspective render coordinates.
// The mapping accounts for the coupling between azimuth and elevation in perspective projection:
//   RenderX = tan(azimuth)
//   RenderY = tan(elevation) * sec(azimuth)
// This is trivially computed (no Newton-Raphson needed).
// NOTE: This is an axis-separable model used by the lidar, not a true radial fisheye.
struct TEMPOSENSORS_API FEquidistantDistortion : FLensModel
{
	virtual FVector2D OutputToRender(double OutputX, double OutputY) const override;
	virtual FDistortionRenderConfig ComputeRenderConfig(const FIntPoint& OutputSizeXY, double FOutput,
		const FVector2D& PrincipalPoint) const override;
};

// Kannala-Brandt fisheye projection model for camera tiles.
// Forward projection:
//   theta_d = theta * (1 + K1*theta^2 + K2*theta^4 + K3*theta^6 + K4*theta^8)
//   r_image = FOutput * theta_d
// where theta is the physical angle from the optical axis and theta_d is the
// distorted angle that's linear in pixel position. When K1=K2=K3=K4=0 this
// reduces to a pure equidistant fisheye (r = f*theta).
//
// Output unit: theta_d (radians). FOutput is pixels per radian of theta_d.
//
// For multi-tile rendering, the child capture has a different optical axis than
// the parent camera. OutputToRender:
//   1. Converts tile-local output coordinates (theta_d units) to parent-frame output coords
//   2. Inverts the K-B polynomial to recover the physical angle theta. A theta_d beyond the
//      polynomial's peak (ThetaDMax) has no physical inverse and maps to the (1e6, 1e6) sentinel.
//   3. Computes the 3D ray direction from theta and the output plane direction
//   4. Rotates the ray from parent frame to child frame
//   5. Projects to child's perspective coordinates
//
// Coordinate system: X=right, Y=down, Z=forward (optical axis). Right-handed.
// AzimuthOffset: positive = child looks right. ElevationOffset: positive = child looks down.
// NOTE: UE Pitch is positive=up, so callers must negate Pitch when constructing ElevationOffset.
struct TEMPOSENSORS_API FKannalaBrandtDistortion : FLensModel
{
	// Kannala-Brandt polynomial coefficients. All zero = pure equidistant.
	double K1 = 0.0;
	double K2 = 0.0;
	double K3 = 0.0;
	double K4 = 0.0;

	// The child capture's angular offset from the parent camera's optical axis, in radians.
	// AzimuthOffset: positive = right. ElevationOffset: positive = down in image.
	double AzimuthOffset = 0.0;
	double ElevationOffset = 0.0;

	// Re-aim correction: how far the optical axis sits from the tile's pixel-rect center, in
	// parent-frame r_d (theta_d) units. Zero means the axis projects to the tile's pixel center
	// (the original, no-re-aim contract). Non-zero means the axis is aimed at a different point
	// inside the tile rect — typically the axis of the cone bounding the tile's covered rect,
	// which lies closer to the inner-tile region for off-axis tiles. OutputToRender adds this
	// shift internally so that tile-pixel-centered output coords still map to the right parent
	// r_d, regardless of where the axis is.
	double AxisShiftXRd = 0.0;
	double AxisShiftYRd = 0.0;

	// Precomputed position of the child optical axis in the parent's distorted output plane (theta_d
	// units). Constant for the tile — it depends only on the angular offsets and K1-K4 — so it is
	// computed once in the constructor instead of per output pixel inside OutputToRender.
	// INVARIANT: derived from K1-K4/AzimuthOffset/ElevationOffset, which are set only at construction
	// (a new model is built via CreateLensModel whenever the lens parameters change, so this is never
	// stale). Do NOT mutate those fields after construction without recomputing AxisCenterXRd/YRd.
	double AxisCenterXRd = 0.0;
	double AxisCenterYRd = 0.0;

	// End of the polynomial's physical branch: the K-B polynomial rises monotonically on
	// [0, ThetaMax] and peaks at ThetaDMax = SolveDistortion(ThetaMax). A theta_d at or beyond
	// ThetaDMax has no physical inverse. Computed once in the constructor from K1-K4 (same
	// INVARIANT as AxisCenterXRd/YRd).
	double ThetaMax = UE_DOUBLE_PI;
	double ThetaDMax = UE_DOUBLE_PI;

	FKannalaBrandtDistortion(double InK1, double InK2, double InK3, double InK4,
		double InAzimuthOffset, double InElevationOffset,
		double InAxisShiftXRd = 0.0, double InAxisShiftYRd = 0.0)
		: K1(InK1), K2(InK2), K3(InK3), K4(InK4)
		, AzimuthOffset(InAzimuthOffset), ElevationOffset(InElevationOffset)
		, AxisShiftXRd(InAxisShiftXRd), AxisShiftYRd(InAxisShiftYRd)
	{
		ComputeMaxTheta(K1, K2, K3, K4, ThetaMax, ThetaDMax);

		// The child optical axis (0,0,1 in the child frame) in the parent frame is
		// R_Y(Az) * R_X(-El) * (0,0,1) = (sin(Az)cos(El), sin(El), cos(Az)cos(El)). Forward-project
		// that ray through the parent K-B to get its (constant) position in the parent output plane.
		if (FMath::Abs(AzimuthOffset) > 1e-10 || FMath::Abs(ElevationOffset) > 1e-10)
		{
			const double AxisX = FMath::Sin(AzimuthOffset) * FMath::Cos(ElevationOffset);
			const double AxisY = FMath::Sin(ElevationOffset);
			const double AxisZ = FMath::Cos(AzimuthOffset) * FMath::Cos(ElevationOffset);
			const double AxisSinTheta = FMath::Sqrt(AxisX * AxisX + AxisY * AxisY);
			if (AxisSinTheta > 1e-12)
			{
				const double AxisTheta = FMath::Atan2(AxisSinTheta, AxisZ);
				const double AxisThetaD = SolveDistortion(AxisTheta, K1, K2, K3, K4);
				AxisCenterXRd = AxisThetaD * AxisX / AxisSinTheta;
				AxisCenterYRd = AxisThetaD * AxisY / AxisSinTheta;
			}
		}
	}

	virtual FVector2D OutputToRender(double OutputX, double OutputY) const override;
	virtual bool TryOutputToRender(double OutputX, double OutputY, FVector2D& OutRender) const override;
	virtual FDistortionRenderConfig ComputeRenderConfig(const FIntPoint& OutputSizeXY, double FOutput,
		const FVector2D& PrincipalPoint) const override;
	virtual double ComputeFOutputForFullImage(const FIntPoint& FullImageSizeXY, double FullImageHFOVDeg) const override;
	virtual void PixelOffsetToYawPitchDeg(double DxPixels, double DyPixels, double FOutput,
		double& OutYawDeg, double& OutPitchDeg) const override;
	virtual void YawPitchDegToPixelOffset(double YawDeg, double PitchDeg, double FOutput,
		double& OutDxPixels, double& OutDyPixels) const override;

	// Forward K-B: physical angle theta -> distorted angle theta_d.
	static double SolveDistortion(double Theta, double K1, double K2, double K3, double K4);

	// End of the physical branch: ThetaMax is the smallest positive root of the polynomial's
	// derivative (a quartic in theta^2), capped at PI, and ThetaDMax = SolveDistortion(ThetaMax).
	static void ComputeMaxTheta(double K1, double K2, double K3, double K4, double& OutThetaMax, double& OutThetaDMax);

	// Inverse K-B: distorted angle theta_d -> physical angle theta on [0, ThetaMax], by Newton's
	// method safeguarded by bisection (always converges). Returns false, leaving OutTheta at
	// ThetaMax, when ThetaD >= ThetaDMax: there is no physical inverse there. ThetaMax/ThetaDMax
	// come from ComputeMaxTheta, which is far costlier than the solve, so compute them once per
	// K1-K4 (as the constructor does), not per call.
	static bool SolveInverseDistortion(double ThetaD, double K1, double K2, double K3, double K4,
		double ThetaMax, double ThetaDMax, double& OutTheta);

private:
	// Tile-local output coords -> unit ray in the child (tile camera) frame, X=right, Y=down,
	// Z=forward. Returns false for a point beyond ThetaDMax, unless bClampToDomain, which pulls it
	// radially back to the edge of the physical branch instead (and always returns true).
	bool OutputToChildRay(double OutputX, double OutputY, bool bClampToDomain, FVector& OutRay) const;
};

// Double Sphere fisheye projection model for camera tiles.
// (Usenko, Demmel, Cremers, "The Double Sphere Camera Model", 2018.)
//
// Forward projection of a 3D point (x, y, z):
//   d1 = sqrt(x^2 + y^2 + z^2)
//   d2 = sqrt(x^2 + y^2 + (xi*d1 + z)^2)
//   m_x = x / (alpha*d2 + (1-alpha)*(xi*d1 + z))
//   m_y = y / (alpha*d2 + (1-alpha)*(xi*d1 + z))
//
// Output unit: r_d (normalized image plane). FOutput is pixels per unit r_d.
//
// Inverse projection (closed form — the key advantage over Kannala-Brandt):
//   r^2 = m_x^2 + m_y^2
//   m_z = (1 - alpha^2*r^2) / (alpha*sqrt(1 - (2*alpha-1)*r^2) + 1 - alpha)
//   beta = (m_z*xi + sqrt(m_z^2 + (1-xi^2)*r^2)) / (m_z^2 + r^2)
//   ray = (beta*m_x, beta*m_y, beta*m_z - xi)
//
// Multi-tile composition mirrors FKannalaBrandtDistortion: tile-local output coords get
// shifted by the tile center's position in the parent's output plane (computed by forward-
// projecting the child's optical axis ray through the parent's DS), unprojected to a 3D
// ray in the parent frame, rotated into the child frame, then perspective-projected.
//
// Coordinate system / sign conventions: same as FKannalaBrandtDistortion.
struct TEMPOSENSORS_API FDoubleSphereDistortion : FLensModel
{
	// xi: offset of the second sphere along the optical axis. Range [-1, 1].
	double Xi = 0.0;
	// alpha: blend factor between the perspective center on the second sphere (alpha=0,
	// pinhole-like) and the unit sphere (alpha=1, ultra-wide). Range [0, 1].
	double Alpha = 0.5;

	// Same convention as FKannalaBrandtDistortion: tile axis offset from parent optical axis.
	double AzimuthOffset = 0.0;
	double ElevationOffset = 0.0;

	// Re-aim correction in parent r_d units. See FKannalaBrandtDistortion::AxisShift{X,Y}Rd.
	double AxisShiftXRd = 0.0;
	double AxisShiftYRd = 0.0;

	FDoubleSphereDistortion(double InXi, double InAlpha, double InAzimuthOffset, double InElevationOffset,
		double InAxisShiftXRd = 0.0, double InAxisShiftYRd = 0.0)
		: Xi(InXi), Alpha(InAlpha), AzimuthOffset(InAzimuthOffset), ElevationOffset(InElevationOffset)
		, AxisShiftXRd(InAxisShiftXRd), AxisShiftYRd(InAxisShiftYRd) {}

	virtual FVector2D OutputToRender(double OutputX, double OutputY) const override;
	virtual bool TryOutputToRender(double OutputX, double OutputY, FVector2D& OutRender) const override;
	virtual FDistortionRenderConfig ComputeRenderConfig(const FIntPoint& OutputSizeXY, double FOutput,
		const FVector2D& PrincipalPoint) const override;
	virtual double ComputeFOutputForFullImage(const FIntPoint& FullImageSizeXY, double FullImageHFOVDeg) const override;
	virtual void PixelOffsetToYawPitchDeg(double DxPixels, double DyPixels, double FOutput,
		double& OutYawDeg, double& OutPitchDeg) const override;
	virtual void YawPitchDegToPixelOffset(double YawDeg, double PitchDeg, double FOutput,
		double& OutDxPixels, double& OutDyPixels) const override;

	// Forward DS: 3D ray (x, y, z) -> (m_x, m_y) in the normalized image plane. Returns false
	// if the point lies outside the model's valid forward-projection region.
	static bool ProjectRay(double X, double Y, double Z, double Xi, double Alpha, double& OutMx, double& OutMy);

	// Inverse DS: (m_x, m_y) in normalized image plane -> 3D ray (closed form). Returns false
	// if the point lies outside the model's valid unprojection region.
	static bool UnprojectPoint(double Mx, double My, double Xi, double Alpha,
		double& OutX, double& OutY, double& OutZ);

	// Forward DS for a radially-symmetric ray at angle theta from the optical axis:
	// r_d = sin(theta) / (alpha*sqrt(1 + 2*xi*cos(theta) + xi^2) + (1-alpha)*(xi + cos(theta))).
	// Returns -1 when the denominator is zero, where the ray has no projection.
	static double RadialProject(double Theta, double Xi, double Alpha);
};

// Aim for one tile of a multi-tile fisheye capture. (YawDeg, PitchDeg) is the axis of the narrowest
// cone that holds the tile's covered-rect corners and edge midpoints, so the aim does not depend on
// which way the image is turned about the optical axis: a top/bottom split aims as a left/right
// split of the same lens does. FrustumHalfAngleDeg is how far a perspective frustum at that aim
// opens to its widest side to hold those samples (90 if one lies on or behind the tile's horizon).
// AxisShift is where the aim lands in the parent output plane, as a displacement from the tile's
// pixel-rect center in r_d units.
struct FFisheyeTileAim
{
	double YawDeg = 0.0;
	double PitchDeg = 0.0;
	double FrustumHalfAngleDeg = 0.0;
	double AxisShiftXRd = 0.0;
	double AxisShiftYRd = 0.0;
};

// The widest a fisheye tile's frustum may open to one side before its layout is promoted to
// quadrants. The frustum's extent grows as the tangent of this angle (3.7 here, and doubling by 82
// degrees), and with it the upsampling the tile needs to keep its center sampled.
inline constexpr double MaxFisheyeTileFrustumHalfAngleDeg = 75.0;

// Compute a tile's aim from its covered-rect edges (LDx/RDx/TDy/BDy) and pixel-rect center, all as
// signed pixel offsets from the full image's optical center. Model is the full-image (unrotated)
// lens model and FOutput its global output focal length.
TEMPOSENSORS_API FFisheyeTileAim ComputeFisheyeTileAim(const FLensModel& Model, double FOutput,
	double LDx, double RDx, double TDy, double BDy, double PixelCenterDx, double PixelCenterDy);

// One tile of a multi-tile fisheye capture: its aim plus where it sits in the atlas and the output.
struct FFisheyeTileLayout
{
	FFisheyeTileAim Aim;
	// Rendered (covered) size: the owned rect plus the feather that overlaps each neighbor.
	FIntPoint CoveredSizeXY = FIntPoint::ZeroValue;
	// Offset of the covered rect within the atlas.
	FIntPoint AtlasOffset = FIntPoint::ZeroValue;
	// Offset of the covered rect within the output image.
	FIntPoint CoveredOffset = FIntPoint::ZeroValue;
	// The output rect this tile owns (seams split exactly between tiles).
	FIntPoint OwnedOffset = FIntPoint::ZeroValue;
	FIntPoint OwnedSize = FIntPoint::ZeroValue;
};

// Split a SizeXY fisheye output into 1, 2 or 4 tiles: left/right when bSplitHorizontal, top/bottom
// when bSplitVertical, quadrants when both. A layout with a tile whose frustum opens
// MaxFisheyeTileFrustumHalfAngleDeg or wider is promoted to quadrants. Tiles come back row-major
// (TL, TR, BL, BR; a top/bottom split is [top, bottom]). Seams sit at the geometric center while
// aims are measured from the optical center (PrincipalPoint, a normalized offset from the image
// center), so a large principal point leaves the tiles' angular extents unequal. Model is the
// full-image (unrotated) lens model and FOutput its global output focal length.
TEMPOSENSORS_API TArray<FFisheyeTileLayout> ComputeFisheyeTileLayouts(const FLensModel& Model, double FOutput,
	const FIntPoint& SizeXY, const FVector2D& PrincipalPoint, int32 FeatherPixels,
	bool bSplitHorizontal, bool bSplitVertical, FIntPoint& OutAtlasSize);

// How a tile's frustum is shaped to its content. Internal: users choose with
// UTempoCamera::bOptimizeTileFrustums.
enum class ETempoTileFrustumFit : uint8
{
	// Aim down the axis of the narrowest cone that holds the tile, with a level, upright frustum.
	Bounding,
	// Turn and roll the render camera to where it needs the smallest UpsamplingFactor.
	Aimed,
	// As Aimed, and also lean the frustum's left and right sides.
	Skewed,
};

// The fit for a camera of NumTiles tiles. Skew gains two tiles next to nothing, and a few engine
// effects are only approximate in a skewed frustum, so only four tiles use it.
TEMPOSENSORS_API ETempoTileFrustumFit GetTileFrustumFit(bool bOptimize, int32 NumTiles);

// Reshape a tile's frustum so that it holds the same output pixels at a smaller UpsamplingFactor. Model
// and Config are the tile's own (Config from Model.ComputeRenderConfig). Searches, deterministically,
// over what Fit allows for the smallest UpsamplingFactor that gives every output pixel a render pixel
// in every direction. Mirrored tiles get mirrored frustums. Returns false, leaving Config alone, if Fit
// is Bounding, if the result is not at least 1% smaller than Config's own, or if part of the tile has
// no render point to fit to.
TEMPOSENSORS_API bool FitTileFrustum(const FLensModel& Model, const FIntPoint& OutputSizeXY,
	ETempoTileFrustumFit Fit, FDistortionRenderConfig& Config);

// Factory: construct the distortion model implementation matching the requested parameters.
// YawDegrees/PitchDegrees are the capture component's relative rotation (UE convention: positive
// yaw=right, positive pitch=up) and are only consulted by tile-aware (fisheye) models.
// AxisShiftX/YRd is the re-aim correction in parent r_d units — zero means the optical axis lands
// at the tile's pixel-rect center (default no-re-aim contract); non-zero shifts the axis toward
// the tile's bounding-cone axis for off-axis tiles. Only consulted by fisheye models.
TEMPOSENSORS_API TUniquePtr<FLensModel> CreateLensModel(
	const FTempoLensParameters& LensParameters,
	double YawDegrees,
	double PitchDegrees,
	double AxisShiftXRd = 0.0,
	double AxisShiftYRd = 0.0);

// A reason a camera can't render a lens at a horizontal FOV cleanly. Key identifies the rule, so a
// caller can de-duplicate repeated reports of the same problem.
struct FTempoFOVProblem
{
	int32 Key = 0;
	FString Message;
	// The image still renders, but pixels near its corners lie past where the lens's distortion can
	// be inverted, and render as out-of-domain. Real wide-angle calibrations often do this.
	bool bCornersOnly = false;
};

// Every rule a camera with these lens parameters, image size and horizontal FOV (degrees) breaks:
// the model's maximum FOV, the FOV past which a barrel lens folds back, the fisheye corner's
// physical branch, the Double Sphere parameter ranges and the principal point range. Empty when
// the camera renders it cleanly.
TEMPOSENSORS_API TArray<FTempoFOVProblem> FindFOVProblems(const FTempoLensParameters& LensParameters,
	const FIntPoint& SizeXY, double FOVAngle);

// The horizontal FOV (degrees) at which the lens model's own ComputeFOutputForFullImage gives
// FocalLength (pixels) for an image SizeXY wide. Only the lens's physical branch is searched: the
// FOVs from zero up to where the focal length stops falling or FindFOVProblems reports a problem
// other than a corners-only one. A calibration whose corners can't be inverted still solves, as the
// camera renders it. Returns false when no FOV on that branch realizes FocalLength.
TEMPOSENSORS_API bool SolveFOVForFocalLength(const FTempoLensParameters& LensParameters,
	const FIntPoint& SizeXY, double FocalLength, double& OutFOVAngle);
