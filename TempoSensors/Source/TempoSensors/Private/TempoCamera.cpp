// Copyright Tempo Simulation, LLC. All Rights Reserved

#include "TempoCamera.h"

#include "TempoActorLabeler.h"
#include "TempoCameraEncodedImages.h"
#include "TempoCameraExposureMeter.h"
#include "TempoCameraSplitRead.h"
#include "TempoCameraStreamRequests.h"
#include "TempoCameraVideoEncoder.h"
#include "TempoConversion.h"
#include "TempoCoreUtils.h"
#include "TempoCustomDepthSkipViewExtension.h"
#include "TempoSensorsConstants.h"
#include "TempoMotionVectorRewarpViewExtension.h"
#include "TempoMultiViewCapture.h"
#include "TempoSensors.h"
#include "TempoSensorsProtoMeasurements.h"
#include "TempoSensorsSettings.h"
#include "TempoSensorsUtils.h"

#include "CanvasItem.h"
#include "ColorManagement/ColorSpace.h"
#include "Curves/CurveFloat.h"
#include "Engine/Canvas.h"
#include "Engine/Engine.h"
#include "Engine/TextureRenderTarget2D.h"
#include "Engine/Texture2D.h"
#include "HAL/IConsoleManager.h"
#include "Kismet/GameplayStatics.h"
#include "Kismet/KismetRenderingLibrary.h"
#include "Materials/MaterialInstanceDynamic.h"
#include "Math/Box2D.h"
#include "Interfaces/Interface_PostProcessVolume.h"
#include "Misc/ScopeLock.h"
#include "TextureResource.h"

// Windows headers define UpdateResource as a macro (UpdateResourceW/UpdateResourceA).
// Undefine it so calls to UTexture::UpdateResource() compile correctly.
#ifdef UpdateResource
#undef UpdateResource
#endif

namespace
{
	constexpr double MaxPerspectiveFOVPerCapture = 120.0;

	// Bound on the exposure bias the controller may apply, in EV. Wide enough for a physically lit
	// sun (bias near -20) and a moonless night (bias near +10).
	constexpr float MaxSharedExposureBias = 24.0f;

	TAutoConsoleVariable<bool> CVarFastPathWithDepth(
		TEXT("Tempo.Camera.FastPathWithDepth"), true,
		TEXT("Whether a single-tile camera streaming depth renders straight into its final image, as one that isn't does. ")
		TEXT("Off: it renders through the multi-tile path's stitch, tonemap and merge passes."),
		ECVF_Default);

	TAutoConsoleVariable<int32> CVarSplitOnGPU(
		TEXT("TempoSensors.Camera.SplitOnGPU"), 1,
		TEXT("Whether the GPU splits a camera's packed image into the ones its clients are sent (1), or the CPU does (0). ")
		TEXT("2: the GPU does, and what the CPU would have made of the same capture is compared with it and logged (see TempoSensors.Camera.SplitChecks). ")
		TEXT("A camera streaming bounding boxes always reads the packed image back."),
		ECVF_Default);

	TAutoConsoleVariable<int32> CVarLogExposureMeter(
		TEXT("TempoSensors.Camera.LogExposureMeter"),
		0,
		TEXT("Log every light meter reading a multi-tile camera's exposure controller consumes: which capture it ")
		TEXT("measured, how many captures later it was read back and consumed, and the luminance it measured."),
		ECVF_Default);

	TAutoConsoleVariable<bool> CVarSkipUnrequestedColor(
		TEXT("Tempo.Camera.SkipUnrequestedColor"), true,
		TEXT("Whether a camera whose clients stream only depth, labels or bounding boxes renders without lighting. ")
		TEXT("Turn it off if something in the project shows such a camera's texture."),
		ECVF_Default);

	// Lets the camera's motion vector rewarp extension be gathered into the view family rendered
	// inside the scope, and nothing else (the proxy capture that follows, other sensors' captures).
	struct FScopedMotionVectorRewarp
	{
		explicit FScopedMotionVectorRewarp(FTempoMotionVectorRewarpViewExtension* InExtension)
			: Extension(InExtension)
		{
			if (Extension)
			{
				Extension->SetActive(true);
			}
		}

		~FScopedMotionVectorRewarp()
		{
			if (Extension)
			{
				Extension->SetActive(false);
			}
		}

		FTempoMotionVectorRewarpViewExtension* Extension;
	};

	// Same for the custom depth skip extension: the render inside the scope skips its custom
	// depth pass.
	struct FScopedCustomDepthSkip
	{
		explicit FScopedCustomDepthSkip(FTempoCustomDepthSkipViewExtension* InExtension)
			: Extension(InExtension)
		{
			if (Extension)
			{
				Extension->SetActive(true);
			}
		}

		~FScopedCustomDepthSkip()
		{
			if (Extension)
			{
				Extension->SetActive(false);
			}
		}

		FTempoCustomDepthSkipViewExtension* Extension;
	};

	bool IsExtendedLuminanceRangeEnabled()
	{
		static const auto* CVar = IConsoleManager::Get().FindTConsoleVariableDataInt(TEXT("r.DefaultFeature.AutoExposure.ExtendDefaultLuminanceRange"));
		return CVar && CVar->GetValueOnGameThread() != 0;
	}

	// The engine's LuminanceMaxFromLensAttenuation on the game thread: the luminance that saturates
	// the sensor at EV100. 1.0 unless the extended luminance range is on, and 1.0 even then at the
	// default lens attenuation.
	float GetLuminanceMax()
	{
		if (!IsExtendedLuminanceRangeEnabled())
		{
			return 1.0f;
		}
		static const IConsoleVariable* CVar = IConsoleManager::Get().FindConsoleVariable(TEXT("r.EyeAdaptation.LensAttenuation"));
		const float LensAttenuation = CVar ? CVar->GetFloat() : 0.78f;
		constexpr float ISOSaturationSpeedConstant = 0.78f;
		return ISOSaturationSpeedConstant / FMath::Max(LensAttenuation, 0.01f);
	}

	// Auto exposure brightness settings are EV100 with the extended luminance range and absolute
	// luminance otherwise.
	float BrightnessToLuminance(float Brightness, float LuminanceMax)
	{
		return IsExtendedLuminanceRangeEnabled() ? LuminanceMax * FMath::Exp2(Brightness) : Brightness;
	}

	float LuminanceToBrightness(float Luminance, float LuminanceMax)
	{
		return IsExtendedLuminanceRangeEnabled() ? FMath::Log2(Luminance / LuminanceMax) : Luminance;
	}

	// The exposure compensation the engine gives a view whose histogram averages AverageLuminance
	// through its bias curve, under the LUT settings the engine reads
	// (r.EyeAdaptation.ExposureCompensationCurveLUT and its NumSamples, MinX and MaxX).
	float GetExposureCompensationFromCurve(const UCurveFloat* Curve, float AverageLuminance, float LuminanceMax)
	{
		static const IConsoleVariable* LUTCVar = IConsoleManager::Get().FindConsoleVariable(TEXT("r.EyeAdaptation.ExposureCompensationCurveLUT"));
		static const IConsoleVariable* NumSamplesCVar = IConsoleManager::Get().FindConsoleVariable(TEXT("r.EyeAdaptation.ExposureCompensationCurveLUT.NumSamples"));
		static const IConsoleVariable* MinXCVar = IConsoleManager::Get().FindConsoleVariable(TEXT("r.EyeAdaptation.ExposureCompensationCurveLUT.MinX"));
		static const IConsoleVariable* MaxXCVar = IConsoleManager::Get().FindConsoleVariable(TEXT("r.EyeAdaptation.ExposureCompensationCurveLUT.MaxX"));
		const bool bLUT = LUTCVar && LUTCVar->GetBool();
		const int32 NumSamples = bLUT ? FMath::Max(2, NumSamplesCVar ? NumSamplesCVar->GetInt() : 64) : 0;
		const float MinX = MinXCVar ? MinXCVar->GetFloat() : -10.0f;
		const float MaxX = MaxXCVar ? MaxXCVar->GetFloat() : 20.0f;
		return FTempoCameraExposureMeter::ExposureCompensationFromCurve(Curve, AverageLuminance, LuminanceMax, NumSamples, MinX, MaxX);
	}

	// How densely a tile's perspective render (at UpsamplingFactor 1) samples its output, from the
	// singular values of the Jacobian of the output->render pixel mapping. At an output pixel, the
	// render supplies Sigma render pixels per output pixel along each principal direction, so an
	// UpsamplingFactor of 1 / SigmaMin brings the sparsest direction up to one render pixel per
	// output pixel, and SigmaMax is how much the densest direction is oversampled.
	struct FTileSamplingDensity
	{
		double MaxRequiredK = 0.0;
		FVector2D MaxRequiredKPixel = FVector2D::ZeroVector;
		double MinRequiredK = TNumericLimits<double>::Max();
		double MaxOversample = 0.0;
		double ImageCenterRequiredK = 0.0;
		// The requirement SamplingDensityPercentile of the sampled pixels meet; 1 if none were valid.
		double PercentileRequiredK = 1.0;
		// The oversampling SamplingDensityPercentile of the sampled pixels stay within. Near a fisheye
		// polynomial's peak the inverse is steep, so a sliver of pixels beside the out-of-domain region
		// oversamples by tens of times; the max reports that sliver, this the tile.
		double PercentileOversample = 0.0;
	};

	// Fraction of a tile's output pixels the logged percentile requirement covers. Typical lenses'
	// requirement is top-heavy (the 99th percentile is within a few percent of the max), while a few
	// pathological pixels -- rays at or beyond the edge of a lens's valid FOV, whose requirement grows
	// without bound -- can dominate the max.
	constexpr double SamplingDensityPercentile = 0.99;

	// Evaluates the Jacobian at continuous tile output pixel coordinates (PU, PV), using the same
	// pixel -> output-unit -> render-UV mapping as UTempoSceneCaptureComponent2D::FillDistortionMap.
	// Returns false where the mapping leaves the model's valid region.
	bool ComputeSamplingSigmas(const FLensModel& Model, const FDistortionRenderConfig& Config, const FVector2D& OutputCenter,
		double PU, double PV, double& OutSigmaMin, double& OutSigmaMax)
	{
		const double RenderPixelsPerTanX = Config.RenderSizeXY.X / (Config.TanRight - Config.TanLeft);
		const double RenderPixelsPerTanY = Config.RenderSizeXY.Y / (Config.TanBottom - Config.TanTop);
		const auto ToRenderPixels = [&](double U, double V, FVector2D& OutRender)
		{
			FVector2D Render;
			if (!Model.TryOutputToRender((U - OutputCenter.X) / Config.FOutput, (V - OutputCenter.Y) / Config.FOutput, Render)
				|| !Config.RenderPointToFrustum(Render, Render))
			{
				return false;
			}
			OutRender = FVector2D(Render.X * RenderPixelsPerTanX, Render.Y * RenderPixelsPerTanY);
			return true;
		};

		constexpr double Step = 0.5;
		FVector2D XPlus, XMinus, YPlus, YMinus;
		if (!ToRenderPixels(PU + Step, PV, XPlus) || !ToRenderPixels(PU - Step, PV, XMinus) ||
			!ToRenderPixels(PU, PV + Step, YPlus) || !ToRenderPixels(PU, PV - Step, YMinus))
		{
			return false;
		}
		const FVector2D dU = (XPlus - XMinus) / (2.0 * Step);
		const FVector2D dV = (YPlus - YMinus) / (2.0 * Step);

		// Singular values of the 2x2 Jacobian [dU dV] from its Frobenius norm and determinant.
		const double SumSquares = dU.SizeSquared() + dV.SizeSquared();
		const double AbsDet = FMath::Abs(dU.X * dV.Y - dV.X * dU.Y);
		const double Discriminant = FMath::Sqrt(FMath::Max(0.0, SumSquares * SumSquares - 4.0 * AbsDet * AbsDet));
		OutSigmaMax = FMath::Sqrt(0.5 * (SumSquares + Discriminant));
		OutSigmaMin = OutSigmaMax > 0.0 ? AbsDet / OutSigmaMax : 0.0;
		return OutSigmaMin > 0.0;
	}

	// Samples the tile on a grid of at most 257x257 output pixels spanning its full rect (edges
	// included, where fisheye demand tends to peak), plus exactly at ImageCenterPixel, the tile
	// pixel nearest the full image's optical center.
	FTileSamplingDensity MeasureTileSamplingDensity(const FLensModel& Model, const FDistortionRenderConfig& Config,
		const FIntPoint& TileOutputSizeXY, const FVector2D& PrincipalPoint, const FVector2D& ImageCenterPixel)
	{
		FTileSamplingDensity Density;
		const FVector2D OutputCenter = OpticalCenterPixels(TileOutputSizeXY, PrincipalPoint);
		const int32 NumX = FMath::Min(TileOutputSizeXY.X, 257);
		const int32 NumY = FMath::Min(TileOutputSizeXY.Y, 257);
		TArray<double> RequiredKs;
		RequiredKs.Reserve(NumX * NumY);
		TArray<double> Oversamples;
		Oversamples.Reserve(NumX * NumY);
		for (int32 J = 0; J < NumY; ++J)
		{
			const double PV = 0.5 + (NumY > 1 ? (TileOutputSizeXY.Y - 1.0) * J / (NumY - 1) : 0.0);
			for (int32 I = 0; I < NumX; ++I)
			{
				const double PU = 0.5 + (NumX > 1 ? (TileOutputSizeXY.X - 1.0) * I / (NumX - 1) : 0.0);
				double SigmaMin, SigmaMax;
				if (!ComputeSamplingSigmas(Model, Config, OutputCenter, PU, PV, SigmaMin, SigmaMax))
				{
					continue;
				}
				const double RequiredK = 1.0 / SigmaMin;
				RequiredKs.Add(RequiredK);
				if (RequiredK > Density.MaxRequiredK)
				{
					Density.MaxRequiredK = RequiredK;
					Density.MaxRequiredKPixel = FVector2D(PU, PV);
				}
				Density.MinRequiredK = FMath::Min(Density.MinRequiredK, RequiredK);
				Density.MaxOversample = FMath::Max(Density.MaxOversample, SigmaMax);
				Oversamples.Add(SigmaMax);
			}
		}

		const auto Percentile = [](TArray<double>& Values)
		{
			Values.Sort();
			return Values[FMath::Min(Values.Num() - 1, FMath::FloorToInt32(SamplingDensityPercentile * Values.Num()))];
		};
		if (!RequiredKs.IsEmpty())
		{
			Density.PercentileRequiredK = Percentile(RequiredKs);
			Density.PercentileOversample = Percentile(Oversamples);
		}

		double SigmaMin, SigmaMax;
		if (ComputeSamplingSigmas(Model, Config, OutputCenter, ImageCenterPixel.X, ImageCenterPixel.Y, SigmaMin, SigmaMax))
		{
			Density.ImageCenterRequiredK = 1.0 / SigmaMin;
		}
		return Density;
	}

	// The auto exposure inputs the controller consumes, resolved the way the engine resolves a view's
	// final post-process settings: project defaults, then the world's post process volumes at the
	// view location in priority order, then the component's own overrides.
	struct FTempoAutoExposureSettings
	{
		float Bias = 0.0f;
		float MinBrightness = 0.0f;
		float MaxBrightness = 0.0f;
		float SpeedUp = 3.0f;
		float SpeedDown = 1.0f;
		const UCurveFloat* BiasCurve = nullptr;
		// The histogram's percentile band and range, for the camera's own light meter.
		float LowPercent = 10.0f;
		float HighPercent = 90.0f;
		float HistogramLogMin = -8.0f;
		float HistogramLogMax = 4.0f;
	};

	// Same blend as FSceneView::OverridePostProcessSettings for these fields.
	void OverrideAutoExposureSettings(FTempoAutoExposureSettings& Dest, const FPostProcessSettings& Src, float Weight)
	{
		if (Src.bOverride_AutoExposureMinBrightness)
		{
			Dest.MinBrightness = FMath::Lerp(Dest.MinBrightness, Src.AutoExposureMinBrightness, Weight);
		}
		if (Src.bOverride_AutoExposureMaxBrightness)
		{
			Dest.MaxBrightness = FMath::Lerp(Dest.MaxBrightness, Src.AutoExposureMaxBrightness, Weight);
		}
		if (Src.bOverride_AutoExposureSpeedUp)
		{
			Dest.SpeedUp = FMath::Lerp(Dest.SpeedUp, Src.AutoExposureSpeedUp, Weight);
		}
		if (Src.bOverride_AutoExposureSpeedDown)
		{
			Dest.SpeedDown = FMath::Lerp(Dest.SpeedDown, Src.AutoExposureSpeedDown, Weight);
		}
		if (Src.bOverride_AutoExposureBias)
		{
			Dest.Bias = FMath::Lerp(Dest.Bias, Src.AutoExposureBias, Weight);
		}
		if (Src.bOverride_AutoExposureBiasCurve && Src.AutoExposureBiasCurve)
		{
			Dest.BiasCurve = Src.AutoExposureBiasCurve;
		}
		if (Src.bOverride_AutoExposureLowPercent)
		{
			Dest.LowPercent = FMath::Lerp(Dest.LowPercent, Src.AutoExposureLowPercent, Weight);
		}
		if (Src.bOverride_AutoExposureHighPercent)
		{
			Dest.HighPercent = FMath::Lerp(Dest.HighPercent, Src.AutoExposureHighPercent, Weight);
		}
		if (Src.bOverride_HistogramLogMin)
		{
			Dest.HistogramLogMin = FMath::Lerp(Dest.HistogramLogMin, Src.HistogramLogMin, Weight);
		}
		if (Src.bOverride_HistogramLogMax)
		{
			Dest.HistogramLogMax = FMath::Lerp(Dest.HistogramLogMax, Src.HistogramLogMax, Weight);
		}
	}

	FTempoAutoExposureSettings ResolveAutoExposureSettings(const UWorld* World, const FVector& ViewLocation, const FPostProcessSettings& ComponentSettings, float ComponentWeight)
	{
		FPostProcessSettings Base;
		Base.SetBaseValues();

		FTempoAutoExposureSettings Settings;
		Settings.Bias = Base.AutoExposureBias;
		Settings.MinBrightness = Base.AutoExposureMinBrightness;
		Settings.MaxBrightness = Base.AutoExposureMaxBrightness;
		Settings.SpeedUp = Base.AutoExposureSpeedUp;
		Settings.SpeedDown = Base.AutoExposureSpeedDown;
		Settings.BiasCurve = Base.AutoExposureBiasCurve;
		Settings.LowPercent = Base.AutoExposureLowPercent;
		Settings.HighPercent = Base.AutoExposureHighPercent;
		Settings.HistogramLogMin = Base.HistogramLogMin;
		Settings.HistogramLogMax = Base.HistogramLogMax;

		// With auto exposure off as a project default the engine pins the base range to a fixed
		// exposure of 1 (FSceneView::StartFinalPostprocessSettings).
		static const auto* DefaultAutoExposureCVar = IConsoleManager::Get().FindTConsoleVariableDataInt(TEXT("r.DefaultFeature.AutoExposure"));
		if (DefaultAutoExposureCVar && DefaultAutoExposureCVar->GetValueOnGameThread() == 0)
		{
			constexpr float EngineDefaultLuminanceMax = 1.2f;
			const float FixedBrightness = IsExtendedLuminanceRangeEnabled() ? FMath::Log2(1.0f / EngineDefaultLuminanceMax) : 1.0f;
			Settings.MinBrightness = FixedBrightness;
			Settings.MaxBrightness = FixedBrightness;
		}

		// UWorld::AddPostProcessingSettings: volumes are kept sorted by ascending priority.
		if (World)
		{
#if ENGINE_MAJOR_VERSION == 5 && ENGINE_MINOR_VERSION >= 8
			// GetPostProcessVolumeIterator() replaced the raw PostProcessVolumes array in 5.8 and
			// already filters out invalid entries, yielding references rather than pointers.
			for (IInterface_PostProcessVolume& Volume : World->GetPostProcessVolumeIterator())
			{
				const FPostProcessVolumeProperties Properties = Volume.GetProperties();
#else
			for (IInterface_PostProcessVolume* Volume : World->PostProcessVolumes)
			{
				if (!Volume)
				{
					continue;
				}
				const FPostProcessVolumeProperties Properties = Volume->GetProperties();
#endif
				if (!Properties.bIsEnabled || !Properties.Settings)
				{
					continue;
				}
				float Weight = FMath::Clamp(Properties.BlendWeight, 0.0f, 1.0f);
				if (!Properties.bIsUnbound)
				{
					float DistanceToPoint = 0.0f;
#if ENGINE_MAJOR_VERSION == 5 && ENGINE_MINOR_VERSION >= 8
					Volume.EncompassesPoint(ViewLocation, 0.0f, &DistanceToPoint);
#else
					Volume->EncompassesPoint(ViewLocation, 0.0f, &DistanceToPoint);
#endif
					if (DistanceToPoint < 0.0f || DistanceToPoint > Properties.BlendRadius)
					{
						Weight = 0.0f;
					}
					else if (Properties.BlendRadius >= 1.0f)
					{
						Weight *= 1.0f - DistanceToPoint / Properties.BlendRadius;
					}
				}
				if (Weight > 0.0f)
				{
					OverrideAutoExposureSettings(Settings, *Properties.Settings, Weight);
				}
			}
		}

		OverrideAutoExposureSettings(Settings, ComponentSettings, FMath::Clamp(ComponentWeight, 0.0f, 1.0f));
		return Settings;
	}

	// The engine's ComputeEyeAdaptation (PostProcessHistogramCommon.ush) on the CPU: move the
	// smoothed exposure luminance toward the target at the configured f-stops per second, switching
	// from a linear to an exponential approach within the transition distance of the target.
	float ComputeEyeAdaptation(float OldLuminance, float TargetLuminance, float DeltaTime, float SpeedUp, float SpeedDown)
	{
		static const IConsoleVariable* TransitionCVar = IConsoleManager::Get().FindConsoleVariable(TEXT("r.EyeAdaptation.ExponentialTransitionDistance"));
		const float StartDistance = FMath::Max(TransitionCVar ? TransitionCVar->GetFloat() : 1.5f, 0.001f);

		const float LogTarget = FMath::Log2(TargetLuminance);
		const float LogOld = FMath::Log2(OldLuminance);
		const float LogDiff = LogTarget - LogOld;
		const float Speed = LogDiff > 0.0f ? SpeedUp : SpeedDown;
		if (Speed <= UE_KINDA_SMALL_NUMBER || DeltaTime <= 0.0f)
		{
			return OldLuminance;
		}

		// Slope modifier that matches the exponential branch to the linear one at the transition
		// distance (GetEyeAdaptationParameters).
		constexpr float FrameTimeEps = 1.0f / 60.0f;
		const float StartTime = StartDistance / Speed;
		const float M = FrameTimeEps / ((1.0f - FMath::Exp2(-FrameTimeEps * Speed)) * StartTime);

		const float ExponentialFactor = 1.0f - FMath::Exp2(-DeltaTime * Speed);
		const float LogExponential = LogOld + LogDiff * ExponentialFactor * M;

		const float LinearOffset = DeltaTime * Speed;
		const float LogLinear = LogOld < LogTarget
			? FMath::Min(LogTarget, LogOld + LinearOffset)
			: FMath::Max(LogTarget, LogOld - LinearOffset);

		return FMath::Exp2(FMath::Abs(LogDiff) > StartDistance ? LogLinear : LogExponential);
	}
}
FTempoCameraIntrinsics::FTempoCameraIntrinsics(const FIntPoint& SizeXY, double FocalLength, const FVector2D& PrincipalPoint)
	: Fx(FocalLength > 0.0 ? FocalLength : 0.0),
	  Fy(Fx),
	  Cx(PrincipalPointToPixels(SizeXY, PrincipalPoint).X),
	  Cy(PrincipalPointToPixels(SizeXY, PrincipalPoint).Y),
	  Width(SizeXY.X),
	  Height(SizeXY.Y) {}

// Most row bands the fused decode splits the image into. Each band is decoded by one ParallelFor
// iteration, so bands must be numerous enough to keep every core busy but few enough that the
// per-band bounding box tables are cheap to merge. Small images get fewer, see ComputeRowBands.
static constexpr int32 GDecodeRowBands = 64;

// Smallest band worth its own task. Below this the dispatch costs about as much as the decode.
static constexpr int64 GDecodeMinPixelsPerBand = 16 * 1024;

// Writes a row's colors as 3-byte pixels, swapping R and B when bSwap. Four pixels go out as
// three 32-bit stores: the compiler does not vectorize a 4-byte to 3-byte repack, and a store per
// byte takes about twice as long. Every pixel type keeps its three color bytes first.
template <bool bSwap, typename PixelType>
static void WriteColorRow(const PixelType* RESTRICT Src, char* RESTRICT Dst, int32 Width)
{
	static_assert(PLATFORM_LITTLE_ENDIAN, "The packing below assumes little-endian words");
	auto Color = [](const PixelType& Pixel)
	{
		uint32 Word;
		FMemory::Memcpy(&Word, &Pixel, sizeof(Word));
		return bSwap ? ((Word >> 16) & 0xFFu) | (Word & 0xFF00u) | ((Word & 0xFFu) << 16) : Word;
	};
	int32 X = 0;
	for (; X + 4 <= Width; X += 4)
	{
		const uint32 P0 = Color(Src[X]);
		const uint32 P1 = Color(Src[X + 1]);
		const uint32 P2 = Color(Src[X + 2]);
		const uint32 P3 = Color(Src[X + 3]);
		const uint32 Words[3] = {
			(P0 & 0xFFFFFFu) | (P1 << 24),
			((P1 >> 8) & 0xFFFFu) | (P2 << 16),
			((P2 >> 16) & 0xFFu) | (P3 << 8),
		};
		FMemory::Memcpy(Dst + X * 3, Words, sizeof(Words));
	}
	for (; X < Width; ++X)
	{
		const uint32 P = Color(Src[X]);
		Dst[X * 3 + 0] = static_cast<char>(P & 0xFFu);
		Dst[X * 3 + 1] = static_cast<char>((P >> 8) & 0xFFu);
		Dst[X * 3 + 2] = static_cast<char>((P >> 16) & 0xFFu);
	}
}

namespace
{
	// Bounding boxes for one band, indexed by instance id. Labels are one byte, so a fixed table
	// stands in for a map: no allocation or hashing per pixel, and merging bands is a fixed-size
	// loop. An id is present once it has a MaxX; the sentinels make the min/max updates branch-free
	// and let absent entries merge as no-ops.
	struct FBandBoundingBoxes
	{
		int32 MinX[256];
		int32 MinY[256];
		int32 MaxX[256];
		int32 MaxY[256];

		FBandBoundingBoxes()
		{
			for (int32 Id = 0; Id < 256; ++Id)
			{
				MinX[Id] = MinY[Id] = TNumericLimits<int32>::Max();
				MaxX[Id] = MaxY[Id] = -1;
			}
		}

		bool Contains(int32 Id) const { return MaxX[Id] >= 0; }

		void Add(int32 Id, int32 X, int32 Y)
		{
			MinX[Id] = FMath::Min(MinX[Id], X);
			MinY[Id] = FMath::Min(MinY[Id], Y);
			MaxX[Id] = FMath::Max(MaxX[Id], X);
			MaxY[Id] = FMath::Max(MaxY[Id], Y);
		}

		void Merge(const FBandBoundingBoxes& Other)
		{
			for (int32 Id = 0; Id < 256; ++Id)
			{
				MinX[Id] = FMath::Min(MinX[Id], Other.MinX[Id]);
				MinY[Id] = FMath::Min(MinY[Id], Other.MinY[Id]);
				MaxX[Id] = FMath::Max(MaxX[Id], Other.MaxX[Id]);
				MaxY[Id] = FMath::Max(MaxY[Id], Other.MaxY[Id]);
			}
		}
	};
}

namespace
{
// The requests of one kind that one decoded measurement answers: those that want it made by the same
// factory, in the same format.
template <typename RequestType>
struct TMeasurementGroup
{
	TUniquePtr<typename RequestType::FMeasurement> Measurement;
	TArray<const RequestType*> Requests;
};

template <typename RequestType, typename SameFormatType>
TArray<TMeasurementGroup<RequestType>> GroupRequests(const TArray<RequestType>& Requests, SameFormatType&& SameFormat)
{
	TArray<TMeasurementGroup<RequestType>> Groups;
	for (const RequestType& Request : Requests)
	{
		TMeasurementGroup<RequestType>* Group = Groups.FindByPredicate([&Request, &SameFormat](const TMeasurementGroup<RequestType>& Candidate)
		{
			return Candidate.Requests[0]->MakeMeasurement == Request.MakeMeasurement && SameFormat(*Candidate.Requests[0], Request);
		});
		if (!Group)
		{
			Group = &Groups.AddDefaulted_GetRef();
			Group->Measurement = Request.MakeMeasurement();
		}
		Group->Requests.Add(&Request);
	}
	return Groups;
}

template <typename RequestType>
TArray<TMeasurementGroup<RequestType>> GroupRequests(const TArray<RequestType>& Requests)
{
	return GroupRequests(Requests, [](const RequestType&, const RequestType&) { return true; });
}

template <typename RequestType>
void AnswerGroups(const TArray<TMeasurementGroup<RequestType>>& Groups)
{
	for (const TMeasurementGroup<RequestType>& Group : Groups)
	{
		for (const RequestType* Request : Group.Requests)
		{
			Request->Respond(*Group.Measurement, FTempoMeasurementStatus());
		}
	}
}

template <typename RequestType>
void AddAnswers(const TArray<TMeasurementGroup<RequestType>>& Groups, TArray<TFunction<void()>>& Answers)
{
	for (const TMeasurementGroup<RequestType>& Group : Groups)
	{
		// One answer for the whole group: a gRPC measurement fills in its message as it answers its first
		// request, so all of a measurement's requests are answered from one thread.
		Answers.Add([&Group]
		{
			for (const RequestType* Request : Group.Requests)
			{
				Request->Respond(*Group.Measurement, FTempoMeasurementStatus());
			}
		});
	}
}

// Sizes an image and fills in its header. InOutPixels is where the pixels of its kind are decoded: the
// storage of the first image prepared. CopyDecodedPixels fills any other, and nearly always there is
// none.
void PrepareImage(FTempoImage& Image, const FTextureRead& Read, int32 BytesPerPixel, float TransmissionTime, uint8*& InOutPixels)
{
	Image.Width = Read.ImageSize.X;
	Image.Height = Read.ImageSize.Y;
	Image.Header = Read.MakeMeasurementHeader(TransmissionTime);
	uint8* const Data = Image.Allocate(static_cast<int64>(Image.Width) * Image.Height * BytesPerPixel);
	InOutPixels = InOutPixels ? InOutPixels : Data;
}

void CopyDecodedPixels(FTempoImage& Image, const uint8* Pixels)
{
	if (Image.GetData() != Pixels)
	{
		FMemory::Memcpy(Image.GetData(), Pixels, Image.GetNumBytes());
	}
}

ETempoColorFormat GetProjectColorFormat()
{
	// Tolerate missing settings by falling back to the default encoding, matching the lidar decode
	// path, so a requester still gets a response.
	const UTempoSensorsSettings* TempoSensorsSettings = GetDefault<UTempoSensorsSettings>();
	return TempoSensorsSettings && TempoSensorsSettings->GetColorImageEncoding() == EColorImageEncoding::RGB8
		? ETempoColorFormat::RGB8 : ETempoColorFormat::BGR8;
}
}

// Decode every requested measurement type in a single pass over the pixel image, then respond.
//
// One pass rather than one per type because the passes are memory-bandwidth-bound: the image is
// read once however many types a client streams. The pass is split into row bands for
// parallelism, and the bands give the bounding box accumulation its structure too: each band
// builds its own per-instance box table over a contiguous set of rows, merged afterwards.
//
// Callers pass an empty array for any type they cannot serve; those requests are left pending
// rather than answered, which is how a NoDepth read declines depth requests that arrived while
// the camera was still reconfiguring.
template <typename PixelType>
void RespondToImageRequests(const TTextureRead<PixelType>* TextureRead,
	const TArray<FColorImageRequest>& ColorRequests,
	const TArray<FLabelImageRequest>& LabelRequests,
	const TArray<FDepthImageRequest>& DepthRequests,
	const TArray<FBoundingBoxesRequest>& BoundingBoxRequests,
	float TransmissionTime)
{
	const int32 Width = TextureRead->ImageSize.X;
	const int32 Height = TextureRead->ImageSize.Y;
	const PixelType* const Pixels = TextureRead->Image.GetData();

	// Output bytes for each requested type. A null pointer means "not requested", which is what
	// the decode loop below branches on.
	uint8* ColorData[3] = {};
	uint8* LabelData = nullptr;
	uint8* DepthBytes = nullptr;
	// Built once here and shared by every band; see FCameraDepthDecoder.
	TUniquePtr<FCameraDepthDecoder> DepthDecoder;

	const ETempoColorFormat ProjectColorFormat = GetProjectColorFormat();
	TArray<TMeasurementGroup<FColorImageRequest>> ColorGroups = GroupRequests(ColorRequests,
		[ProjectColorFormat](const FColorImageRequest& A, const FColorImageRequest& B)
		{
			return A.Format.Get(ProjectColorFormat) == B.Format.Get(ProjectColorFormat);
		});
	TRACE_CPUPROFILER_EVENT_SCOPE(TempoCameraDecodeAll);
	for (TMeasurementGroup<FColorImageRequest>& Group : ColorGroups)
	{
		const ETempoColorFormat Format = Group.Requests[0]->Format.Get(ProjectColorFormat);
		Group.Measurement->Format = Format;
		PrepareImage(*Group.Measurement, *TextureRead, GetTempoColorFormatBytes(Format), TransmissionTime, ColorData[static_cast<int32>(Format)]);
	}
	uint8* const Rgb8Data = ColorData[static_cast<int32>(ETempoColorFormat::RGB8)];
	uint8* const Bgr8Data = ColorData[static_cast<int32>(ETempoColorFormat::BGR8)];
	uint8* const Bgra8Data = ColorData[static_cast<int32>(ETempoColorFormat::BGRA8)];

	TArray<TMeasurementGroup<FLabelImageRequest>> LabelGroups = GroupRequests(LabelRequests);
	for (TMeasurementGroup<FLabelImageRequest>& Group : LabelGroups)
	{
		PrepareImage(*Group.Measurement, *TextureRead, 1, TransmissionTime, LabelData);
	}

	TArray<TMeasurementGroup<FDepthImageRequest>> DepthGroups;
	if constexpr (PixelType::bSupportsDepth)
	{
		if (!DepthRequests.IsEmpty())
		{
			DepthGroups = GroupRequests(DepthRequests);
			for (TMeasurementGroup<FDepthImageRequest>& Group : DepthGroups)
			{
				PrepareImage(*Group.Measurement, *TextureRead, sizeof(float), TransmissionTime, DepthBytes);
			}
			DepthDecoder = MakeUnique<FCameraDepthDecoder>(TextureRead->MinDepth, TextureRead->MaxDepth);
		}
	}
	float* const DepthData = reinterpret_cast<float*>(DepthBytes);

	const bool bNeedBoundingBoxes = !BoundingBoxRequests.IsEmpty();
	const int32 NumBands = ComputeRowBands(GDecodeRowBands, Height, Width, GDecodeMinPixelsPerBand);
	TArray<FBandBoundingBoxes> BandBoxes;
	if (bNeedBoundingBoxes)
	{
		BandBoxes.SetNum(NumBands);
	}

	const FCameraDepthDecoder* const DecodeDepth = DepthDecoder.Get();

	if (Rgb8Data || Bgr8Data || Bgra8Data || LabelData || DepthData || bNeedBoundingBoxes)
	{
		TRACE_CPUPROFILER_EVENT_SCOPE(TempoCameraDecodeImage);

		ParallelFor(NumBands, [=, &BandBoxes](int32 Band)
		{
			const int32 BeginY = static_cast<int32>(static_cast<int64>(Height) * Band / NumBands);
			const int32 EndY = static_cast<int32>(static_cast<int64>(Height) * (Band + 1) / NumBands);

			FBandBoundingBoxes* const Boxes = bNeedBoundingBoxes ? &BandBoxes[Band] : nullptr;

			for (int32 Y = BeginY; Y < EndY; ++Y)
			{
				const PixelType* const SrcRow = Pixels + static_cast<int64>(Y) * Width;

				// The format branches are hoisted out of the per-pixel body so each inner loop is a
				// straight-line swizzle the compiler can vectorize.
				if (Bgr8Data)
				{
					WriteColorRow<!PixelType::bColorIsBGR>(SrcRow, reinterpret_cast<char*>(Bgr8Data + static_cast<int64>(Y) * Width * 3), Width);
				}
				if (Rgb8Data)
				{
					WriteColorRow<PixelType::bColorIsBGR>(SrcRow, reinterpret_cast<char*>(Rgb8Data + static_cast<int64>(Y) * Width * 3), Width);
				}
				if (Bgra8Data)
				{
					uint8* const DstRow = Bgra8Data + static_cast<int64>(Y) * Width * 4;
					for (int32 X = 0; X < Width; ++X)
					{
						DstRow[X * 4] = SrcRow[X].B();
						DstRow[X * 4 + 1] = SrcRow[X].G();
						DstRow[X * 4 + 2] = SrcRow[X].R();
						DstRow[X * 4 + 3] = 255;
					}
				}

				if (LabelData)
				{
					uint8* const DstRow = LabelData + static_cast<int64>(Y) * Width;
					for (int32 X = 0; X < Width; ++X)
					{
						DstRow[X] = SrcRow[X].Label();
					}
				}

				if constexpr (PixelType::bSupportsDepth)
				{
					if (DepthData)
					{
						float* const DstRow = DepthData + static_cast<int64>(Y) * Width;
						for (int32 X = 0; X < Width; ++X)
						{
							// The decoder returns centimeters; depth images are in meters.
							DstRow[X] = QuantityConverter<CM2M>::Convert((*DecodeDepth)(SrcRow[X].DepthLane()));
						}
					}
				}

				if (Boxes)
				{
					for (int32 X = 0; X < Width; ++X)
					{
						const uint8 InstanceId = SrcRow[X].Label();
						if (InstanceId > 0)
						{
							Boxes->Add(InstanceId, X, Y);
						}
					}
				}
			}
		});
	}

	for (TMeasurementGroup<FColorImageRequest>& Group : ColorGroups)
	{
		CopyDecodedPixels(*Group.Measurement, ColorData[static_cast<int32>(Group.Measurement->Format)]);
	}
	for (TMeasurementGroup<FLabelImageRequest>& Group : LabelGroups)
	{
		CopyDecodedPixels(*Group.Measurement, LabelData);
	}
	for (TMeasurementGroup<FDepthImageRequest>& Group : DepthGroups)
	{
		CopyDecodedPixels(*Group.Measurement, DepthBytes);
	}

	TArray<TMeasurementGroup<FBoundingBoxesRequest>> BoundingBoxGroups = GroupRequests(BoundingBoxRequests);
	if (bNeedBoundingBoxes)
	{
		TRACE_CPUPROFILER_EVENT_SCOPE(TempoCameraMergeBoundingBoxes);

		TArray<FTempoBoundingBox2D> Boxes;

		FBandBoundingBoxes BoundingBoxes;
		for (const FBandBoundingBoxes& Band : BandBoxes)
		{
			BoundingBoxes.Merge(Band);
		}

		for (int32 InstanceId = 1; InstanceId < 256; ++InstanceId)
		{
			// A class's own ID is shared by many objects -- every road or building, or every far-off car
			// one instanced mesh draws -- so the extent of its pixels is no object's box.
			if (!BoundingBoxes.Contains(InstanceId) || TextureRead->ClassInstanceIds.Contains(static_cast<uint8>(InstanceId)))
			{
				continue;
			}
			FTempoBoundingBox2D& Box = Boxes.AddDefaulted_GetRef();
			Box.MinX = BoundingBoxes.MinX[InstanceId];
			Box.MinY = BoundingBoxes.MinY[InstanceId];
			Box.MaxX = BoundingBoxes.MaxX[InstanceId];
			Box.MaxY = BoundingBoxes.MaxY[InstanceId];
			Box.InstanceId = InstanceId;

			const uint8* SemanticId = TextureRead->InstanceToSemanticMap.Find(InstanceId);
			if (!SemanticId)
			{
				UE_LOG(LogTempoSensors, Warning, TEXT("No semantic ID found for instance ID %d"), InstanceId);
			}
			Box.SemanticId = SemanticId ? *SemanticId : 0;
		}

		for (TMeasurementGroup<FBoundingBoxesRequest>& Group : BoundingBoxGroups)
		{
			Group.Measurement->Width = Width;
			Group.Measurement->Height = Height;
			Group.Measurement->Header = TextureRead->MakeMeasurementHeader(TransmissionTime);
			Group.Measurement->Boxes = &Group == &BoundingBoxGroups.Last() ? MoveTemp(Boxes) : Boxes;
		}
	}

	{
		TRACE_CPUPROFILER_EVENT_SCOPE(TempoCameraRespond);
		// Each encodes and copies a whole image, so side by side.
		TArray<TFunction<void()>> Answers;
		AddAnswers(ColorGroups, Answers);
		AddAnswers(LabelGroups, Answers);
		AddAnswers(DepthGroups, Answers);
		AddAnswers(BoundingBoxGroups, Answers);
		ParallelFor(TEXT("TempoCameraAnswer"), Answers.Num(), 1, [&Answers](int32 Index) { Answers[Index](); });
	}
}

namespace
{
// Answers from a read the GPU has already split.
void RespondWithSplitImages(const FTempoCameraSplitRead& Read, const TArray<FColorImageRequest>& ColorRequests,
	const TArray<FLabelImageRequest>& LabelRequests, const TArray<FDepthImageRequest>& DepthRequests, float TransmissionTime)
{
	struct FCopy
	{
		uint8* To;
		const uint8* From;
		int64 NumBytes;
	};
	TArray<FCopy> Copies;
	auto AddCopy = [&Copies](FTempoImage& Image, const uint8* From)
	{
		if (!From)
		{
			FMemory::Memzero(Image.GetData(), Image.GetNumBytes());
			return;
		}
		constexpr int64 BytesPerCopy = 1024 * 1024;
		for (int64 Offset = 0; Offset < Image.GetNumBytes(); Offset += BytesPerCopy)
		{
			Copies.Add({ Image.GetData() + Offset, From + Offset, FMath::Min(BytesPerCopy, Image.GetNumBytes() - Offset) });
		}
	};
	auto Prepare = [&Read, TransmissionTime](FTempoImage& Image, int32 BytesPerPixel)
	{
		uint8* Pixels = nullptr;
		PrepareImage(Image, Read, BytesPerPixel, TransmissionTime, Pixels);
	};

	const ETempoColorFormat ProjectColorFormat = GetProjectColorFormat();
	TArray<TMeasurementGroup<FColorImageRequest>> ColorGroups = GroupRequests(ColorRequests,
		[ProjectColorFormat](const FColorImageRequest& A, const FColorImageRequest& B)
		{
			return A.Format.Get(ProjectColorFormat) == B.Format.Get(ProjectColorFormat);
		});
	TArray<TMeasurementGroup<FLabelImageRequest>> LabelGroups = GroupRequests(LabelRequests);
	TArray<TMeasurementGroup<FDepthImageRequest>> DepthGroups = GroupRequests(DepthRequests);
	{
		TRACE_CPUPROFILER_EVENT_SCOPE(TempoCameraPrepareImages);
		for (TMeasurementGroup<FColorImageRequest>& Group : ColorGroups)
		{
			FTempoColorImage& Image = *Group.Measurement;
			Image.Format = Group.Requests[0]->Format.Get(ProjectColorFormat);
			const int32 BytesPerPixel = GetTempoColorFormatBytes(Image.Format);
			Prepare(Image, BytesPerPixel);
			const uint8* const From = Read.GetColor();
			if (Image.Format == Read.Images.ColorFormat || !From)
			{
				AddCopy(Image, From);
				continue;
			}
			// The split writes the project's format. C++ can ask for another, as the CARLA bridge does for
			// BGRA8 when told not to have the GPU encode its images.
			const bool bSwap = Read.Images.ColorFormat != (Image.Format == ETempoColorFormat::RGB8 ? ETempoColorFormat::RGB8 : ETempoColorFormat::BGR8);
			const int32 NumBands = ComputeRowBands(GDecodeRowBands, Image.Height, Image.Width, GDecodeMinPixelsPerBand);
			ParallelFor(TEXT("TempoCameraConvertColor"), NumBands, 1, [&Image, From, bSwap, BytesPerPixel, NumBands](int32 Band)
			{
				const int64 Begin = static_cast<int64>(Image.Height) * Band / NumBands * Image.Width;
				const int64 End = static_cast<int64>(Image.Height) * (Band + 1) / NumBands * Image.Width;
				for (int64 Index = Begin; Index < End; ++Index)
				{
					uint8* const To = Image.GetData() + Index * BytesPerPixel;
					To[0] = From[Index * 3 + (bSwap ? 2 : 0)];
					To[1] = From[Index * 3 + 1];
					To[2] = From[Index * 3 + (bSwap ? 0 : 2)];
					if (BytesPerPixel == 4)
					{
						To[3] = 255;
					}
				}
			});
		}
		for (TMeasurementGroup<FLabelImageRequest>& Group : LabelGroups)
		{
			Prepare(*Group.Measurement, 1);
			AddCopy(*Group.Measurement, Read.GetLabels());
		}
		for (TMeasurementGroup<FDepthImageRequest>& Group : DepthGroups)
		{
			Prepare(*Group.Measurement, sizeof(float));
			AddCopy(*Group.Measurement, Read.GetDepths());
		}
	}
	{
		TRACE_CPUPROFILER_EVENT_SCOPE(TempoCameraCopyImages);
		ParallelFor(TEXT("TempoCameraCopyImage"), Copies.Num(), 1, [&Copies](int32 Index)
		{
			FMemory::Memcpy(Copies[Index].To, Copies[Index].From, Copies[Index].NumBytes);
		});
	}

	{
		TRACE_CPUPROFILER_EVENT_SCOPE(TempoCameraRespond);
		TArray<TFunction<void()>> Answers;
		AddAnswers(ColorGroups, Answers);
		AddAnswers(LabelGroups, Answers);
		AddAnswers(DepthGroups, Answers);
		ParallelFor(TEXT("TempoCameraAnswer"), Answers.Num(), 1, [&Answers](int32 Index) { Answers[Index](); });
	}
}

// How many captures have been compared, and how many differed.
std::atomic<int32> NumSplitsChecked = 0;
std::atomic<int32> NumSplitsDifferent = 0;

FAutoConsoleCommandWithArgsAndOutputDevice SplitChecksCommand(
	TEXT("TempoSensors.Camera.SplitChecks"),
	TEXT("Prints how many captures TempoSensors.Camera.SplitOnGPU 2 has compared, and in how many the GPU's images differed from the CPU's. ")
	TEXT("With \"reset\", starts both again from zero."),
	FConsoleCommandWithArgsAndOutputDeviceDelegate::CreateLambda([](const TArray<FString>& Args, FOutputDevice& Output)
	{
		if (Args.Contains(TEXT("reset")))
		{
			NumSplitsChecked = 0;
			NumSplitsDifferent = 0;
		}
		Output.Logf(TEXT("checked=%d different=%d"), NumSplitsChecked.load(), NumSplitsDifferent.load());
	}));

// Compares what clients are sent from a split read, in every color format, with what they are sent from the
// packed image of the same capture.
void CheckSplitImages(const FTempoCameraSplitRead& Read)
{
	// The GPU's exp2 is its driver's. Vulkan allows 3.5e-6 over a 10000:1 range of depths.
	constexpr double MaxDepthError = 1e-5;

	struct FImages
	{
		TArray64<uint8> Images[5];
	};
	auto Answer = [&Read](FImages& Out, TFunctionRef<void(const TArray<FColorImageRequest>&, const TArray<FLabelImageRequest>&, const TArray<FDepthImageRequest>&)> Respond)
	{
		TArray<FColorImageRequest> ColorRequests;
		TArray<FLabelImageRequest> LabelRequests;
		TArray<FDepthImageRequest> DepthRequests;
		if (Read.Images.bColor)
		{
			for (const ETempoColorFormat Format : { ETempoColorFormat::RGB8, ETempoColorFormat::BGR8, ETempoColorFormat::BGRA8 })
			{
				FColorImageRequest& Request = ColorRequests.AddDefaulted_GetRef();
				Request.Format = Format;
				Request.Respond = [To = &Out.Images[static_cast<int32>(Format)]](const FTempoColorImage& Image, const FTempoMeasurementStatus&) { To->Append(Image.GetData(), Image.GetNumBytes()); };
			}
		}
		if (Read.Images.bLabel)
		{
			LabelRequests.AddDefaulted_GetRef().Respond = [To = &Out.Images[3]](const FTempoLabelImage& Image, const FTempoMeasurementStatus&) { To->Append(Image.GetData(), Image.GetNumBytes()); };
		}
		if (Read.Images.bDepth)
		{
			DepthRequests.AddDefaulted_GetRef().Respond = [To = &Out.Images[4]](const FTempoDepthImage& Image, const FTempoMeasurementStatus&) { To->Append(Image.GetData(), Image.GetNumBytes()); };
		}
		Respond(ColorRequests, LabelRequests, DepthRequests);
	};

	FImages Split;
	FImages Packed;
	Answer(Split, [&Read](const TArray<FColorImageRequest>& Color, const TArray<FLabelImageRequest>& Label, const TArray<FDepthImageRequest>& Depth)
	{
		RespondWithSplitImages(Read, Color, Label, Depth, 0.0f);
	});
	Answer(Packed, [&Read](const TArray<FColorImageRequest>& Color, const TArray<FLabelImageRequest>& Label, const TArray<FDepthImageRequest>& Depth)
	{
		if (Read.Packed->GetType() == TEXT("WithDepth"))
		{
			static_cast<const TTextureRead<FCameraPixelWithDepth>*>(Read.Packed.Get())->RespondToRequests(Color, Label, Depth, {}, 0.0f);
		}
		else
		{
			static_cast<const TTextureRead<FCameraPixelNoDepth>*>(Read.Packed.Get())->RespondToRequests(Color, Label, {}, 0.0f);
		}
	});

	static_assert(static_cast<int32>(ETempoColorFormat::RGB8) < 3 && static_cast<int32>(ETempoColorFormat::BGR8) < 3 && static_cast<int32>(ETempoColorFormat::BGRA8) < 3);
	int64 NumBytesDifferent = 0;
	for (int32 Kind = 0; Kind < 4; ++Kind)
	{
		const TArray64<uint8>& A = Split.Images[Kind];
		const TArray64<uint8>& B = Packed.Images[Kind];
		if (A.Num() != B.Num())
		{
			NumBytesDifferent += FMath::Max(A.Num(), B.Num());
			continue;
		}
		for (int64 Index = 0; Index < A.Num(); ++Index)
		{
			NumBytesDifferent += A[Index] != B[Index];
		}
	}
	double DepthError = Split.Images[4].Num() == Packed.Images[4].Num() ? 0.0 : 1.0;
	if (DepthError == 0.0)
	{
		const float* const A = reinterpret_cast<const float*>(Split.Images[4].GetData());
		const float* const B = reinterpret_cast<const float*>(Packed.Images[4].GetData());
		for (int64 Index = 0; Index < Split.Images[4].Num() / static_cast<int64>(sizeof(float)); ++Index)
		{
			DepthError = FMath::Max(DepthError, FMath::Abs(static_cast<double>(A[Index]) / B[Index] - 1.0));
		}
	}

	const bool bDifferent = NumBytesDifferent != 0 || !(DepthError <= MaxDepthError);
	++NumSplitsChecked;
	NumSplitsDifferent += bDifferent;
	const FString Result = FString::Printf(TEXT("Split of capture %d (color %d, labels %d, depth %d): %lld bytes of color and labels differ, and depth by at most %g of itself"),
		Read.SequenceId, Read.Images.bColor, Read.Images.bLabel, Read.Images.bDepth, NumBytesDifferent, DepthError);
	if (bDifferent)
	{
		UE_LOG(LogTempoSensors, Error, TEXT("%s"), *Result);
	}
	else
	{
		UE_LOG(LogTempoSensors, Display, TEXT("%s"), *Result);
	}
}
}

void TTextureRead<FCameraPixelNoDepth>::RespondToRequests(const TArray<FColorImageRequest>& ColorRequests,
	const TArray<FLabelImageRequest>& LabelRequests,
	const TArray<FBoundingBoxesRequest>& BoundingBoxRequests,
	float TransmissionTime) const
{
	// A NoDepth read cannot serve depth requests; pass none so they stay pending for the first
	// WithDepth read after the camera finishes reconfiguring.
	RespondToImageRequests(this, ColorRequests,
		bLabelsRendered ? LabelRequests : TArray<FLabelImageRequest>(), TArray<FDepthImageRequest>(),
		bLabelsRendered ? BoundingBoxRequests : TArray<FBoundingBoxesRequest>(), TransmissionTime);
}

void TTextureRead<FCameraPixelWithDepth>::RespondToRequests(const TArray<FColorImageRequest>& ColorRequests,
	const TArray<FLabelImageRequest>& LabelRequests,
	const TArray<FDepthImageRequest>& DepthRequests,
	const TArray<FBoundingBoxesRequest>& BoundingBoxRequests,
	float TransmissionTime) const
{
	RespondToImageRequests(this, ColorRequests,
		bLabelsRendered ? LabelRequests : TArray<FLabelImageRequest>(), DepthRequests,
		bLabelsRendered ? BoundingBoxRequests : TArray<FBoundingBoxesRequest>(), TransmissionTime);
}

// ------------------------------------------------------------------------------------
// UTempoCamera
// ------------------------------------------------------------------------------------

UTempoCamera::UTempoCamera()
{
	PrimaryComponentTick.bCanEverTick = true;
	MeasurementTypes = { EMeasurementType::COLOR_IMAGE, EMeasurementType::LABEL_IMAGE, EMeasurementType::DEPTH_IMAGE, EMeasurementType::BOUNDING_BOXES, EMeasurementType::VIDEO };
	bAutoActivate = true;

	// UTempoCamera itself doubles as the proxy scene capture: its PPM replaces scene color with
	// the stitched HDR texture, then bloom/AE/tonemapper produce LDR for the merge pass to pack
	// together with label+depth bytes.
	CaptureSource = ESceneCaptureSource::SCS_FinalColorLDR;
	RenderTargetFormat = ETextureRenderTargetFormat::RTF_RGBA8;
	PixelFormatOverride = EPixelFormat::PF_Unknown;

	ApplyPhotorealisticRenderSettings(PostProcessSettings, ShowFlags, bUseRayTracingIfEnabled);
	SplitBuffers = MakeShared<FTempoCameraSplitBuffers>();

	// Here, so that the render thread never sees it change.
	EncodedImages = MakeShared<FTempoCameraEncodedImages, ESPMode::ThreadSafe>();
}

bool UTempoCamera::HasDetectedParameterChange() const
{
	return SizeXY != SizeXY_Internal
		|| FOVAngle != FOVAngle_Internal
		|| LensParameters != LensParameters_Internal
		|| FeatherPixels != FeatherPixels_Internal
		|| UpsamplingFactor != UpsamplingFactor_Internal
		|| bOptimizeTileFrustums != bOptimizeTileFrustums_Internal
		|| bAutoTextureFilterType != bAutoTextureFilterType_Internal
		|| TextureFilterType != TextureFilterType_Internal;
}

ETempoTextureFilterType UTempoCamera::GetEffectiveTextureFilterType() const
{
	if (!bAutoTextureFilterType)
	{
		return TextureFilterType;
	}
	// No distortion: the perspective render and distorted output rasterize at the same scale, so
	// point sampling avoids the slight blur of bilinear without artifacts.
	if (LensParameters.LensModel == ETempoLensModel::Pinhole)
	{
		return ETempoTextureFilterType::Nearest;
	}
	// Any distortion resamples the render at fractional texel offsets, where bilinear's blur is
	// significant at every FOV (it averages neighboring texels by up to half each); bicubic keeps
	// nearly all of the detail for nine bilinear taps instead of one.
	return ETempoTextureFilterType::Bicubic;
}

void UTempoCamera::OnUnregister()
{
	// Deactivates every tile, dropping its rewarp entry, while the scene is still valid.
	Super::OnUnregister();

	// Unregisters the extension from the engine's list. Render commands still in flight hold their
	// own reference and keep it alive until they have run.
	MotionVectorRewarpExtension.Reset();
	CustomDepthSkipExtension.Reset();

	// Likewise: a metering command still queued keeps the meter, and its readbacks, until it has run.
	ExposureMeter.Reset();
}

FTempoMotionVectorRewarpViewExtension* UTempoCamera::GetOrCreateMotionVectorRewarpExtension()
{
	if (!MotionVectorRewarpExtension.IsValid())
	{
		const UWorld* World = GetWorld();
		if (!GEngine || !World || !World->Scene)
		{
			return nullptr;
		}
		MotionVectorRewarpExtension = FSceneViewExtensions::NewExtension<FTempoMotionVectorRewarpViewExtension>(World->Scene);
	}
	return MotionVectorRewarpExtension.Get();
}

FTempoCustomDepthSkipViewExtension* UTempoCamera::GetOrCreateCustomDepthSkipExtension()
{
	if (!CustomDepthSkipExtension.IsValid())
	{
		const UWorld* World = GetWorld();
		if (!GEngine || !World || !World->Scene)
		{
			return nullptr;
		}
		CustomDepthSkipExtension = FSceneViewExtensions::NewExtension<FTempoCustomDepthSkipViewExtension>(World->Scene);
	}
	return CustomDepthSkipExtension.Get();
}

void UTempoCamera::DeactivateAllTiles()
{
	for (FTempoCameraTile& Tile : Tiles)
	{
		if (Tile.bActive)
		{
			DeactivateTile(Tile);
		}
	}
}

void UTempoCamera::ReconfigureTilesNow()
{
	// Drain all active tiles (releases their view states + PPMs) before re-configuring with
	// new parameters. Caller must have confirmed no reads are in flight.
	DeactivateAllTiles();

	SyncTiles();
	UpdateInternalMirrors();

	// Render targets need to resize when SizeXY changed, and any queued reads reference the
	// previous RT geometry so are no longer valid.
	if (UTempoCoreUtils::IsGameWorld(this))
	{
		InitRenderTarget();
	}
}

void UTempoCamera::UpdateInternalMirrors()
{
	LensParameters_Internal = LensParameters;
	FOVAngle_Internal = FOVAngle;
	SizeXY_Internal = SizeXY;
	FeatherPixels_Internal = FeatherPixels;
	UpsamplingFactor_Internal = UpsamplingFactor;
	bOptimizeTileFrustums_Internal = bOptimizeTileFrustums;
	bAutoTextureFilterType_Internal = bAutoTextureFilterType;
	TextureFilterType_Internal = TextureFilterType;
}

bool UTempoCamera::HasPendingCameraRequests() const
{
	FScopeLock RequestsLock(&RequestsMutex);
	return !PendingColorImageRequests.IsEmpty() || !PendingLabelImageRequests.IsEmpty() || !PendingDepthImageRequests.IsEmpty() || !PendingBoundingBoxesRequests.IsEmpty() || !PendingVideoRequests.IsEmpty();
}

uint8 UTempoCamera::GetPendingRequestKinds_Locked() const
{
	return static_cast<uint8>((PendingColorImageRequests.IsEmpty() ? 0 : RK_Color)
		| (PendingLabelImageRequests.IsEmpty() ? 0 : RK_Label)
		| (PendingDepthImageRequests.IsEmpty() ? 0 : RK_Depth)
		| (PendingBoundingBoxesRequests.IsEmpty() ? 0 : RK_BoundingBoxes));
}

uint8 UTempoCamera::GetServedRequestKinds(const FTextureRead& Read)
{
	if (Read.GetType() == TEXT("Split"))
	{
		const FTempoCameraSplitRead::FImages& Images = static_cast<const FTempoCameraSplitRead&>(Read).Images;
		return static_cast<uint8>((Images.bColor ? RK_Color : 0) | (Images.bLabel ? RK_Label : 0) | (Images.bDepth ? RK_Depth : 0));
	}
	// A read captured without lit color leaves color requests waiting, and one captured without its custom
	// depth pass leaves those for labels, for the first read that has them (RenderCapture renders each while
	// any is pending). And a NoDepth read that completes while
	// bDepthEnabled has since flipped to true (or vice versa) cannot satisfy depth requests, so this keys
	// off the read's type rather than the current bDepthEnabled.
	const bool bHasDepth = Read.GetType() == TEXT("WithDepth");
	const bool bHasLabels = bHasDepth
		? static_cast<const TTextureRead<FCameraPixelWithDepth>&>(Read).bLabelsRendered
		: static_cast<const TTextureRead<FCameraPixelNoDepth>&>(Read).bLabelsRendered;
	return static_cast<uint8>((Read.bColorRendered ? RK_Color : 0) | (bHasDepth ? RK_Depth : 0) | (bHasLabels ? RK_Label | RK_BoundingBoxes : 0));
}

void UTempoCamera::AddRequestKind_Locked(ERequestKind Kind)
{
	const uint32 Index = FMath::CountTrailingZeros(static_cast<uint32>(Kind));
	LastRequestFrames[Index] = GFrameCounter;
	bRequestedBefore[Index] = true;
}

uint8 UTempoCamera::GetRecentRequestKinds_Locked() const
{
	uint8 Kinds = GetPendingRequestKinds_Locked();
	for (int32 Index = 0; Index < UE_ARRAY_COUNT(LastRequestFrames); ++Index)
	{
		if (bRequestedBefore[Index] && GFrameCounter - LastRequestFrames[Index] <= static_cast<uint64>(RequestKindForgetFrames))
		{
			Kinds |= static_cast<uint8>(1 << Index);
		}
	}
	return Kinds;
}

TSharedPtr<FTempoCameraSplitRead> UTempoCamera::MakeSplitRead(bool bColorRendered, bool bLabelsRendered)
{
	if (CVarSplitOnGPU.GetValueOnGameThread() == 0)
	{
		return nullptr;
	}
	uint8 Kinds;
	int32 ReadSequenceId;
	{
		FScopeLock RequestsLock(&RequestsMutex);
		Kinds = GetRecentRequestKinds_Locked();
		ReadSequenceId = SequenceId;
	}
	FTempoCameraSplitRead::FImages Images;
	Images.bColor = (Kinds & RK_Color) != 0 && bColorRendered;
	Images.bLabel = (Kinds & RK_Label) != 0 && bLabelsRendered;
	Images.bDepth = (Kinds & RK_Depth) != 0 && bDepthEnabled;
	if ((Kinds & RK_BoundingBoxes) != 0 || !(Images.bColor || Images.bLabel || Images.bDepth))
	{
		return nullptr;
	}
	Images.ColorFormat = GetProjectColorFormat();
	Images.bPackedDepth = bDepthEnabled;
	Images.MinDepth = MinDepth;
	Images.MaxDepth = MaxDepth;
	return MakeShared<FTempoCameraSplitRead>(SizeXY, ReadSequenceId, GetWorld()->GetTimeSeconds(), GetOwnerName(), GetSensorName(),
		GetComponentTransform(), Images, SplitBuffers.ToSharedRef());
}

uint8 UTempoCamera::GetRequestKinds(const TArray<FColorImageRequest>& ColorRequests, const TArray<FLabelImageRequest>& LabelRequests,
	const TArray<FDepthImageRequest>& DepthRequests, const TArray<FBoundingBoxesRequest>& BoundingBoxRequests)
{
	// The kinds a decode answers: a read without depth or labels leaves those pending, and so does a
	// read too old for a request (see StreamLastSequenceIds).
	return static_cast<uint8>((ColorRequests.IsEmpty() ? 0 : RK_Color)
		| (LabelRequests.IsEmpty() ? 0 : RK_Label)
		| (DepthRequests.IsEmpty() ? 0 : RK_Depth)
		| (BoundingBoxRequests.IsEmpty() ? 0 : RK_BoundingBoxes));
}

int32 UTempoCamera::GetMinSequenceId_Locked(const FDelegateHandle& Stream) const
{
	return TempoCameraStreamRequests::GetMinSequenceId(StreamLastSequenceIds, Stream, SequenceId);
}

bool UTempoCamera::HasPendingMeasurementRequests() const
{
	FScopeLock RequestsLock(&RequestsMutex);

	// Video is sent from its own encoder's packets, not from the read, and is never held.
	if (!PendingVideoRequests.IsEmpty())
	{
		return true;
	}

	// One read answers every image stream of this camera, and each stream asks for its next image only
	// once its last response is written. Between frames, a read sent while one stream is back and
	// another (typically depth, the larger write) is still being written answers the first and is lost
	// to the second, which then skips that capture. So wait for every kind the last read answered,
	// while a write is still in flight that could be the missing stream's: once none is, every stream
	// still open has asked again, and a kind still missing belongs to a stream that has closed.
	const uint8 PendingKinds = GetPendingRequestKinds_Locked();
	if (PendingKinds == 0)
	{
		return false;
	}
	return (PendingKinds & LastAnsweredRequestKinds) == LastAnsweredRequestKinds || !FTempoServer::Get().HasUnflushedWork();
}

TOptional<TFuture<void>> UTempoCamera::SendMeasurements()
{
	TOptional<TFuture<void>> Future;

	// Snapshot depth-request state before draining, so the toggle decision below sees ongoing
	// client intent in the steady state (one depth request per frame, drained the same frame)
	// instead of oscillating off/on when the queue looks empty post-drain.
	// Reads the render thread already decoded (LaunchDecodeForCompletedRead_RenderThread) are done with.
	TextureReadQueue.PopLaunchedReads();

	bool bHadDepthRequests;
	{
		FScopeLock RequestsLock(&RequestsMutex);
		bHadDepthRequests = !PendingDepthImageRequests.IsEmpty() || bDepthRequestedSinceSend;
		bDepthRequestedSinceSend = false;
		LastSendTimeSeconds = GetWorld()->GetTimeSeconds();
	}

	if (TextureReadQueue.NextReadComplete())
	{
		// The render thread launches decodes too (LaunchDecodeForCompletedRead_RenderThread). Both check
		// that none is in flight, take the head read and its requests, and count the decode in flight
		// under RequestsMutex. Otherwise, with two reads complete, each thread can take a different one,
		// and the one that takes the requests second decodes its read for nobody: a dropped capture.
		FScopeLock RequestsLock(&RequestsMutex);
		TSharedPtr<FTextureRead> TextureRead = DecodesInFlight->load() == 0 ? TextureReadQueue.DequeueIfReadComplete() : nullptr;
		if (TextureRead)
		{
			const uint8 ServedKinds = GetServedRequestKinds(*TextureRead);
			// Only requests this capture is new enough for (see StreamLastSequenceIds). A read too old
			// for every request is still decoded, for nobody, so it doesn't hold up the newer ones.
			const int32 ReadSequenceId = TextureRead->SequenceId;
			TArray<FColorImageRequest> ColorRequests;
			TArray<FLabelImageRequest> LabelRequests;
			TArray<FDepthImageRequest> DepthRequests;
			TArray<FBoundingBoxesRequest> BoundingBoxRequests;
			if (ServedKinds & RK_Color)
			{
				ColorRequests = TempoCameraStreamRequests::TakeRequestsAnsweredBy(PendingColorImageRequests, ReadSequenceId, StreamLastSequenceIds);
			}
			if (ServedKinds & RK_Label)
			{
				LabelRequests = TempoCameraStreamRequests::TakeRequestsAnsweredBy(PendingLabelImageRequests, ReadSequenceId, StreamLastSequenceIds);
			}
			if (ServedKinds & RK_BoundingBoxes)
			{
				BoundingBoxRequests = TempoCameraStreamRequests::TakeRequestsAnsweredBy(PendingBoundingBoxesRequests, ReadSequenceId, StreamLastSequenceIds);
			}
			if (ServedKinds & RK_Depth)
			{
				DepthRequests = TempoCameraStreamRequests::TakeRequestsAnsweredBy(PendingDepthImageRequests, ReadSequenceId, StreamLastSequenceIds);
			}
			// A decode that answers nobody leaves the last answered kinds standing: their streams may still be
			// writing, and the next read waits for them as before.
			if (const uint8 AnsweredKinds = GetRequestKinds(ColorRequests, LabelRequests, DepthRequests, BoundingBoxRequests))
			{
				LastAnsweredRequestKinds = AnsweredKinds;
			}
			Future = DecodeAndRespond(MoveTemp(TextureRead), MoveTemp(ColorRequests), MoveTemp(LabelRequests),
				MoveTemp(DepthRequests), MoveTemp(BoundingBoxRequests), GetWorld()->GetTimeSeconds());
		}
	}

	// Broadcast the encoded video packets, oldest first, to every currently-pending VideoRequest.
	// A stream asks again once its responses are written, so emptying the pending list is correct. The
	// encoder concatenates an entire access unit into one packet, so each packet is one capture. More
	// than one can be waiting (a capture can be sent on a render frame of its own, once its copy
	// completes, and none are taken while no request is pending).
	// They all go now: a decoder needs every frame, and sending one per tick would never catch up while
	// there is a capture every tick, leaving the stream that much later for good.
	// Runs on the game thread, as does RequestMeasurement (the only writer of these), so the reads
	// of VideoEncoder and PendingVideoRequests here need no lock — only the render thread's
	// OnRenderCompleted does (it takes VideoStateMutex to snapshot them).
	// An encoder that could not open ends the streams it failed, with the reason, so a client sees an
	// error instead of a stream that never yields a frame. Those are the requests already pending
	// when the failing open began; a request that arrived after it gets an attempt of its own.
	FTempoCameraVideoEncoder::FError VideoError;
	if (VideoEncoder.IsValid() && VideoEncoder->TakeError(VideoError) && !PendingVideoRequests.IsEmpty())
	{
		FTempoMeasurementStatus Status;
		Status.Error = ETempoMeasurementError::Unavailable;
		Status.Message = VideoError.Message;
		switch (VideoError.Kind)
		{
		case FTempoCameraVideoEncoder::EErrorKind::UnsupportedCodec:
			// The request will always fail: a client that retries when unavailable would loop.
			Status.Error = ETempoMeasurementError::Unsupported;
			break;
		case FTempoCameraVideoEncoder::EErrorKind::NoEncoder:
			// This machine cannot encode at all, whatever the request.
			Status.Error = ETempoMeasurementError::FailedPrecondition;
			break;
		case FTempoCameraVideoEncoder::EErrorKind::InitFailed:
			// The encoder may initialise later (a hardware session freed), or with other settings.
			break;
		}
		TArray<FVideoRequest> Failed;
		{
			FScopeLock VideoStateLock(&VideoStateMutex);
			for (int32 I = PendingVideoRequests.Num() - 1; I >= 0; --I)
			{
				if (PendingVideoRequests[I].EncoderGeneration <= VideoError.Generation)
				{
					Failed.Insert(MoveTemp(PendingVideoRequests[I]), 0);
					PendingVideoRequests.RemoveAt(I);
				}
			}
		}
		// Packets the encoder made before the failure belong to its old settings: a later stream's
		// first frame must not be one of them.
		TArray<FTempoEncodedVideoPacket> Stale;
		VideoEncoder->DrainPackets(Stale);
		if (!PendingVideoRequests.IsEmpty())
		{
			VideoEncoder->Rearm();
		}
		for (const FVideoRequest& Req : Failed)
		{
			Req.Respond(*Req.MakeMeasurement(), Status);
		}
	}

	if (VideoEncoder.IsValid() && !PendingVideoRequests.IsEmpty())
	{
		TArray<FTempoEncodedVideoPacket> Packets;
		VideoEncoder->DrainPackets(Packets);
		if (!Packets.IsEmpty())
		{
			// Taken under the lock, which the render thread reads the requests under, and before answering,
			// so a request made while answering waits for the next packets.
			TArray<FVideoRequest> Requests;
			{
				FScopeLock VideoStateLock(&VideoStateMutex);
				Requests = MoveTemp(PendingVideoRequests);
				PendingVideoRequests.Reset();
			}

			const double TransmissionTime = GetWorld() ? GetWorld()->GetTimeSeconds() : 0.0;
			for (FTempoEncodedVideoPacket& Packet : Packets)
			{
				TArray<TMeasurementGroup<FVideoRequest>> VideoGroups = GroupRequests(Requests);
				for (TMeasurementGroup<FVideoRequest>& Group : VideoGroups)
				{
					FTempoVideoFrame& Frame = *Group.Measurement;
					Frame.Width = Packet.Width;
					Frame.Height = Packet.Height;
					Frame.Codec = ETempoVideoCodec::H264;
					Frame.bIsKeyframe = Packet.bIsKeyframe;
					// Nearly always there is one group, and nothing to copy.
					Frame.Data = &Group == &VideoGroups.Last() ? MoveTemp(Packet.Data) : Packet.Data;
					// No owner or transform: the packet does not carry its capture's.
					Frame.Header.SequenceId = Packet.SequenceId;
					Frame.Header.CaptureTime = Packet.CaptureTime;
					Frame.Header.TransmissionTime = TransmissionTime;
					Frame.Header.SensorName = GetSensorName();
				}
				AnswerGroups(VideoGroups);
			}
		}
	}

	// Toggle depth based on client intent. Use the pre-drain snapshot OR'd with any requests
	// still pending (either newly arrived during this function, or left over because the last
	// read couldn't satisfy them).
	bool bDepthNeeded;
	{
		FScopeLock RequestsLock(&RequestsMutex);
		bDepthNeeded = bHadDepthRequests || !PendingDepthImageRequests.IsEmpty();
	}
	if (bDepthNeeded)
	{
		FramesWithoutDepth = 0;
		if (!bDepthEnabled)
		{
			SetDepthEnabled(true);
		}
	}
	else
	{
		// Debounce the OFF transition: a streaming client briefly has no depth request pending
		// between receiving a response and re-issuing the next request. Flipping off in that
		// gap and back on the next frame queues two back-to-back InitFinalRenderTargetAndStaging
		// calls and lets the render thread catch a half-initialized RT (the lidar hit the same
		// failure mode; see UTempoLidar::FramesWithoutColor for the symmetric fix).
		//
		// Count engine frames, not calls: between frames, while a client advances steps, this runs
		// every millisecond or so with no frame passing.
		if (LastFrameWithoutDepth != GFrameCounter)
		{
			LastFrameWithoutDepth = GFrameCounter;
			++FramesWithoutDepth;
		}
		if (bDepthEnabled && FramesWithoutDepth >= DepthOffDebounceFrames)
		{
			SetDepthEnabled(false);
		}
	}

	// Take the opportunity to apply any reconfigure that was detected earlier but had to be
	// deferred because reads were still in flight.
	TryApplyPendingReconfigure();

	return Future;
}

void UTempoCamera::RequestMeasurement(FColorImageRequest Request)
{
	FScopeLock RequestsLock(&RequestsMutex);
	Request.MinSequenceId = GetMinSequenceId_Locked(Request.Stream);
	PendingColorImageRequests.Add(MoveTemp(Request));
	LastColorRequestFrame = GFrameCounter;
	AddRequestKind_Locked(RK_Color);
	bRequestedSinceCapture = true;
}

void UTempoCamera::RequestMeasurement(FLabelImageRequest Request)
{
	FScopeLock RequestsLock(&RequestsMutex);
	Request.MinSequenceId = GetMinSequenceId_Locked(Request.Stream);
	PendingLabelImageRequests.Add(MoveTemp(Request));
	AddRequestKind_Locked(RK_Label);
	LastLabelRequestFrame = GFrameCounter;
	bRequestedSinceCapture = true;
}

void UTempoCamera::RequestMeasurement(FDepthImageRequest Request)
{
	{
		FScopeLock RequestsLock(&RequestsMutex);
		Request.MinSequenceId = GetMinSequenceId_Locked(Request.Stream);
		PendingDepthImageRequests.Add(MoveTemp(Request));
		AddRequestKind_Locked(RK_Depth);
		bRequestedSinceCapture = true;
	}

	// Turn depth on now, ahead of the next capture, rather than at the next send. The server takes a
	// stream's first request before the frame's capture, so a camera whose streams have just opened
	// otherwise captures its first frame without depth, and the depth stream starts at the second.
	// Worse, the send that then turns depth on rebuilds the staging textures and empties the read
	// queue (InitFinalRenderTargetAndStaging), so with pipelined rendering, where that first read is
	// still in flight, every stream loses it. Nothing is in flight yet when a fresh camera's first
	// request arrives.
	FramesWithoutDepth = 0;
	SetDepthEnabled(true);
}

void UTempoCamera::RequestMeasurement(FBoundingBoxesRequest Request)
{
	FScopeLock RequestsLock(&RequestsMutex);
	Request.MinSequenceId = GetMinSequenceId_Locked(Request.Stream);
	PendingBoundingBoxesRequests.Add(MoveTemp(Request));
	AddRequestKind_Locked(RK_BoundingBoxes);
	LastLabelRequestFrame = GFrameCounter;
	bRequestedSinceCapture = true;
}

void UTempoCamera::RequestMeasurement(FEncodedImageRequest Request)
{
	const ETempoEncodedImageKind Kind = Request.Kind;
	PendingEncodedImageRequests.Add(MoveTemp(Request));
	if (Kind == ETempoEncodedImageKind::Color)
	{
		FScopeLock RequestsLock(&RequestsMutex);
		LastColorRequestFrame = GFrameCounter;
	}
	else if (Kind == ETempoEncodedImageKind::Label)
	{
		LastLabelRequestFrame = GFrameCounter;
	}
	else if (Kind == ETempoEncodedImageKind::Depth)
	{
		{
			FScopeLock RequestsLock(&RequestsMutex);
			bDepthRequestedSinceSend = true;
		}
		// As for a decoded depth image.
		FramesWithoutDepth = 0;
		SetDepthEnabled(true);
	}
}

void UTempoCamera::RequestMeasurement(FVideoRequest Request)
{
	// Add the request and lazily create the encoder under the lock: OnRenderCompleted reads both
	// PendingVideoRequests and the VideoEncoder pointer on the render thread, so publishing them
	// here keeps it from observing a half-constructed encoder. Created once and never reset; the
	// encoder opens with a real Width/Height the first time a frame is encoded — we don't know
	// SizeXY until SharedFinalTextureTarget exists.
	{
		FScopeLock VideoStateLock(&VideoStateMutex);
		if (!VideoEncoder.IsValid())
		{
			VideoEncoder = MakePimpl<FTempoCameraVideoEncoder>();
		}
		// Its generation is taken under the lock that publishes it, so the render thread sees each
		// pending request with its generation. A new request may try an encoder that failed to open
		// again: once, not every frame.
		Request.EncoderGeneration = VideoEncoder->OnRequest();
		PendingVideoRequests.Add(MoveTemp(Request));
	}
	bVideoEncoderConfigured = false;
	{
		FScopeLock RequestsLock(&RequestsMutex);
		LastColorRequestFrame = GFrameCounter;
	}
}

void UTempoCamera::RequestMeasurement(const TempoSensors::ColorImageRequest& Request, const TResponseDelegate<TempoSensors::ColorImage>& ResponseContinuation)
{
	RequestMeasurement(TempoSensorsProto::MakeMeasurementRequest(Request, ResponseContinuation));
}

void UTempoCamera::RequestMeasurement(const TempoSensors::LabelImageRequest& Request, const TResponseDelegate<TempoSensors::LabelImage>& ResponseContinuation)
{
	RequestMeasurement(TempoSensorsProto::MakeMeasurementRequest(Request, ResponseContinuation));
}

void UTempoCamera::RequestMeasurement(const TempoSensors::DepthImageRequest& Request, const TResponseDelegate<TempoSensors::DepthImage>& ResponseContinuation)
{
	RequestMeasurement(TempoSensorsProto::MakeMeasurementRequest(Request, ResponseContinuation));
}

void UTempoCamera::RequestMeasurement(const TempoSensors::BoundingBoxesRequest& Request, const TResponseDelegate<TempoSensors::BoundingBoxes>& ResponseContinuation)
{
	RequestMeasurement(TempoSensorsProto::MakeMeasurementRequest(Request, ResponseContinuation));
}

void UTempoCamera::RequestMeasurement(const TempoSensors::VideoRequest& Request, const TResponseDelegate<TempoSensors::VideoFrame>& ResponseContinuation)
{
	RequestMeasurement(TempoSensorsProto::MakeMeasurementRequest(Request, ResponseContinuation));
}

FTempoCameraIntrinsics UTempoCamera::GetIntrinsics() const
{
	// The focal length the lens model renders with, which for a distorting lens differs from the
	// pinhole W/2/tan(FOV/2). Every model now realizes the principal point — single-capture via the
	// distortion map's optical center, fisheye via the per-tile aim/axis-shift geometry — so (Cx, Cy)
	// reflects it. Use the clamped value so reported intrinsics match the (clamped) geometry actually rendered.
	const double FocalLength = CreateLensModel(LensParameters, 0.0, 0.0)->ComputeFOutputForFullImage(SizeXY, FOVAngle);
	return FTempoCameraIntrinsics(SizeXY, FocalLength, LensParameters.GetClampedPrincipalPoint());
}

bool UTempoCamera::SetCalibratedIntrinsics(const FIntPoint& InSizeXY, double FocalLength, const FVector2D& PrincipalPoint, const FTempoLensParameters& InLensParameters)
{
	if (InSizeXY.X <= 0 || InSizeXY.Y <= 0 || !(FocalLength > 0.0))
	{
		UE_LOG(LogTempoSensors, Error, TEXT("SetCalibratedIntrinsics: invalid size %d x %d or focal length %f"), InSizeXY.X, InSizeXY.Y, FocalLength);
		return false;
	}

	FTempoLensParameters NewLensParameters = InLensParameters;
	NewLensParameters.PrincipalPoint = PrincipalPointFromPixels(InSizeXY, PrincipalPoint);
	if (FMath::Abs(NewLensParameters.PrincipalPoint.X) >= 0.5 || FMath::Abs(NewLensParameters.PrincipalPoint.Y) >= 0.5)
	{
		UE_LOG(LogTempoSensors, Error, TEXT("SetCalibratedIntrinsics: principal point (%f, %f) is outside a %d x %d image"),
			PrincipalPoint.X, PrincipalPoint.Y, InSizeXY.X, InSizeXY.Y);
		return false;
	}

	double NewFOVAngle = 0.0;
	if (!SolveFOVForFocalLength(NewLensParameters, InSizeXY, FocalLength, NewFOVAngle))
	{
		UE_LOG(LogTempoSensors, Error, TEXT("SetCalibratedIntrinsics: no FOV this lens can render gives a %d pixel wide image a focal length of %f"),
			InSizeXY.X, FocalLength);
		return false;
	}

	LensParameters = NewLensParameters;
	SizeXY = InSizeXY;
	FOVAngle = NewFOVAngle;
	return true;
}

bool UTempoCamera::IsAwaitingRender()
{
	return Super::IsAwaitingRender() || EncodedImages->IsPending();
}

void UTempoCamera::BlockUntilMeasurementsReady() const
{
	if (EncodedImages->IsPending())
	{
		ENQUEUE_RENDER_COMMAND(TempoAnswerEncodedImages)(
			[EncodedImages = EncodedImages](FRHICommandListImmediate& RHICmdList)
			{
				EncodedImages->Answer_RenderThread(RHICmdList, /*bWait=*/true);
			});
	}
	// Flushes the render thread.
	Super::BlockUntilMeasurementsReady();
}

void UTempoCamera::OnRenderCompleted()
{
	Super::OnRenderCompleted();
	EncodedImages->Answer_RenderThread(FRHICommandListExecutor::GetImmediateCommandList(), /*bWait=*/false);
	LaunchDecodeForCompletedRead_RenderThread();

	UTextureRenderTarget2D* RT = SharedFinalTextureTarget;
	if (!RT || RT->SizeX <= 0 || RT->SizeY <= 0)
	{
		return;
	}

	// VideoEncoder is created on the game thread (RequestMeasurement) and PendingVideoRequests is mutated
	// there too, so read both under the lock: otherwise this can observe a half-published pointer, or
	// call Last() on an array a concurrent Empty() just cleared. The encoder is created once and never
	// reset, so the raw pointer stays valid after the lock releases; we deliberately don't hold the lock
	// across Configure()/encode.
	FTempoCameraVideoEncoder* EncoderPtr = nullptr;
	{
		FScopeLock VideoStateLock(&VideoStateMutex);
		EncoderPtr = VideoEncoder.Get();
		// A capture taken for another stream is encoded too if a request arrives before the next one.
		if (CapturedVideo.bUnencoded && !CapturedVideo.bRequested)
		{
			CapturedVideo.TakeSettings(PendingVideoRequests);
		}
	}
	if (!EncoderPtr)
	{
		return;
	}

	// Encode each capture once: this runs every render frame, but captures happen at RateHz, and encoding
	// one again would emit duplicates and drive the RateHz-sized bitrate/GOP too fast.
	if (!CapturedVideo.bUnencoded || !CapturedVideo.bRequested)
	{
		ENQUEUE_RENDER_COMMAND(TempoCameraSendCompletedVideoCaptures)(
			[EncoderPtr](FRHICommandListImmediate&)
			{
				EncoderPtr->SendCompletedCaptures_RenderThread();
			});
		return;
	}

	// (Re)configure the encoder. The capture's latest request wins — gives a streaming client a way to
	// change codec params mid-stream (next request will carry the new values). Reconfigure forces
	// an IDR.
	FTempoCameraVideoEncoder::FConfig Config;
	Config.Width = static_cast<uint32>(RT->SizeX);
	Config.Height = static_cast<uint32>(RT->SizeY);
	Config.TargetFramerate = static_cast<uint32>(FMath::Max(1.0f, GetRate()));
	Config.Codec = CapturedVideo.Settings.Codec;
	Config.BitrateKbps = CapturedVideo.Settings.BitrateKbps;
	Config.KeyframeInterval = CapturedVideo.Settings.KeyframeInterval;
	Config.H264Profile = CapturedVideo.Settings.H264Profile;
	if (!EncoderPtr->Configure(Config, CapturedVideo.EncoderGeneration))
	{
		// Left for a request still waiting, whose settings or attempt may be another.
		CapturedVideo.bRequested = false;
		return;
	}
	CapturedVideo.bUnencoded = false;

	UTextureRenderTarget2D* RTCapture = RT;
	ENQUEUE_RENDER_COMMAND(TempoCameraEncodeVideo)(
		[EncoderPtr, RTCapture, CaptureTime = CapturedVideo.CaptureTime, EncodedSequenceId = CapturedVideo.SequenceId](FRHICommandListImmediate&)
		{
			EncoderPtr->EncodeRenderTarget_RenderThread(RTCapture, CaptureTime, EncodedSequenceId);
		});
}

TFuture<void> UTempoCamera::DecodeAndRespond(TSharedPtr<FTextureRead> TextureRead,
	TArray<FColorImageRequest> ColorRequests, TArray<FLabelImageRequest> LabelRequests,
	TArray<FDepthImageRequest> DepthRequests, TArray<FBoundingBoxesRequest> BoundingBoxRequests, double TransmissionTime)
{
	DecodesInFlight->fetch_add(1);
	TFuture<void> Future = Async(EAsyncExecution::TaskGraph, [
		TextureRead = MoveTemp(TextureRead),
		ColorImageRequests = MoveTemp(ColorRequests),
		LabelImageRequests = MoveTemp(LabelRequests),
		DepthImageRequests = MoveTemp(DepthRequests),
		BoundingBoxRequests = MoveTemp(BoundingBoxRequests),
		TransmissionTimeCpy = TransmissionTime,
		InFlight = DecodesInFlight
	]
	{
		TRACE_CPUPROFILER_EVENT_SCOPE(TempoCameraDecodeAndRespond);

		if (TextureRead->GetType() == TEXT("Split"))
		{
			const FTempoCameraSplitRead& SplitRead = static_cast<const FTempoCameraSplitRead&>(*TextureRead);
			RespondWithSplitImages(SplitRead, ColorImageRequests, LabelImageRequests, DepthImageRequests, TransmissionTimeCpy);
			if (SplitRead.Packed)
			{
				CheckSplitImages(SplitRead);
			}
		}
		else if (TextureRead->GetType() == TEXT("WithDepth"))
		{
			static_cast<TTextureRead<FCameraPixelWithDepth>*>(TextureRead.Get())->RespondToRequests(
				ColorImageRequests, LabelImageRequests, DepthImageRequests, BoundingBoxRequests, TransmissionTimeCpy);
		}
		else if (TextureRead->GetType() == TEXT("NoDepth"))
		{
			static_cast<TTextureRead<FCameraPixelNoDepth>*>(TextureRead.Get())->RespondToRequests(
				ColorImageRequests, LabelImageRequests, BoundingBoxRequests, TransmissionTimeCpy);
		}
		InFlight->fetch_sub(1);
	});

	return Future;
}

void UTempoCamera::LaunchDecodeForCompletedRead_RenderThread()
{
	// Render thread or readback watcher. One decode at a time per camera keeps a stream's responses in
	// capture order; the game thread's send picks the read up at its next poll if this one is still running.
	if (DecodesInFlight->load() != 0 || !TextureReadQueue.HeadIsReadAndUnclaimed())
	{
		return;
	}

	// A read is decoded only for the requests waiting for it; with none it is kept for the next
	// request or the frame's send, exactly as the game thread keeps it.
	TArray<FColorImageRequest> ColorRequests;
	TArray<FLabelImageRequest> LabelRequests;
	TArray<FDepthImageRequest> DepthRequests;
	TArray<FBoundingBoxesRequest> BoundingBoxRequests;
	TSharedPtr<FTextureRead> TextureRead;
	{
		// Checked again under the lock: the game thread's send launches a decode under it too (SendMeasurements).
		FScopeLock RequestsLock(&RequestsMutex);
		if (DecodesInFlight->load() != 0)
		{
			return;
		}
		// Nor while a kind the last read answered hasn't asked again: its stream's last response may
		// still be being written, and this read would be lost to it (see HasPendingMeasurementRequests).
		// Whether that stream has closed instead is the server's to say, on the game thread, whose send
		// then takes the read.
		const uint8 PendingKinds = GetPendingRequestKinds_Locked();
		if (PendingKinds == 0 || (PendingKinds & LastAnsweredRequestKinds) != LastAnsweredRequestKinds)
		{
			return;
		}
		TextureRead = TextureReadQueue.ClaimHeadForDecode();
		if (!TextureRead)
		{
			return;
		}
		const uint8 ServedKinds = GetServedRequestKinds(*TextureRead);
		// Only requests this capture is new enough for, as at the game thread's send.
		const int32 ReadSequenceId = TextureRead->SequenceId;
		if (ServedKinds & RK_Color)
		{
			ColorRequests = TempoCameraStreamRequests::TakeRequestsAnsweredBy(PendingColorImageRequests, ReadSequenceId, StreamLastSequenceIds);
		}
		if (ServedKinds & RK_Label)
		{
			LabelRequests = TempoCameraStreamRequests::TakeRequestsAnsweredBy(PendingLabelImageRequests, ReadSequenceId, StreamLastSequenceIds);
		}
		if (ServedKinds & RK_BoundingBoxes)
		{
			BoundingBoxRequests = TempoCameraStreamRequests::TakeRequestsAnsweredBy(PendingBoundingBoxesRequests, ReadSequenceId, StreamLastSequenceIds);
		}
		if (ServedKinds & RK_Depth)
		{
			DepthRequests = TempoCameraStreamRequests::TakeRequestsAnsweredBy(PendingDepthImageRequests, ReadSequenceId, StreamLastSequenceIds);
			bDepthRequestedSinceSend |= !DepthRequests.IsEmpty();
		}
		// A decode that answers nobody leaves the last answered kinds standing: their streams may still be
		// writing, and the next read waits for them as before.
		if (const uint8 AnsweredKinds = GetRequestKinds(ColorRequests, LabelRequests, DepthRequests, BoundingBoxRequests))
		{
			LastAnsweredRequestKinds = AnsweredKinds;
		}
		// What the game thread's next send would stamp: the read was captured at the end of a tick, after
		// the last send, and the world's clock reads its capture time until the next tick.
		const double TransmissionTime = FMath::Max(LastSendTimeSeconds, TextureRead->CaptureTime);
		RenderThreadDecodes.Add(DecodeAndRespond(MoveTemp(TextureRead), MoveTemp(ColorRequests), MoveTemp(LabelRequests),
			MoveTemp(DepthRequests), MoveTemp(BoundingBoxRequests), TransmissionTime));
	}
}

void UTempoCamera::WaitForDecodes()
{
	TArray<TFuture<void>> Decodes;
	{
		FScopeLock RequestsLock(&RequestsMutex);
		Decodes = MoveTemp(RenderThreadDecodes);
	}
	for (const TFuture<void>& Decode : Decodes)
	{
		Decode.Wait();
	}
}

void UTempoCamera::BeginPlay()
{
	Super::BeginPlay();

	FScopeLock Lock(&LaunchHandle->Lock);
	LaunchHandle->Camera = this;
}

void UTempoCamera::EndPlay(const EEndPlayReason::Type EndPlayReason)
{
	// The sensor service waits for a sensor's decodes only while the sensor is active in its world,
	// and a level change cleans the world up after its actors' EndPlay. A decode the watcher launched
	// after that wait would answer the streams of a world being torn down, during its garbage
	// collection. So no launch starts after this one, and the ones already launched finish here.
	{
		FScopeLock Lock(&LaunchHandle->Lock);
		LaunchHandle->Camera = nullptr;
	}
	WaitForDecodes();

	Super::EndPlay(EndPlayReason);
}

// ------------------------------------------------------------------------------------
// Shared RT / capture timer
// ------------------------------------------------------------------------------------

UMaterialInstanceDynamic* UTempoCamera::GetOrCreateStitchMergeMID()
{
	if (!TextureTarget || !SharedAuxTextureTarget)
	{
		return nullptr;
	}

	const UTempoSensorsSettings* Settings = GetDefault<UTempoSensorsSettings>();
	UMaterialInterface* MergeMat = nullptr;
	if (Settings)
	{
		MergeMat = bDepthEnabled
			? Settings->GetCameraStitchMergeMaterialWithDepth().Get()
			: Settings->GetCameraStitchMergeMaterialNoDepth().Get();
	}
	if (!MergeMat)
	{
		UE_LOG(LogTempoSensors, Error, TEXT("Camera stitch merge material is not set in TempoSensors settings (bDepthEnabled=%d)."), bDepthEnabled);
		return nullptr;
	}

	// Rebuild MergeMID if the source material changed (e.g., bDepthEnabled toggled). Retire the
	// old MID first — render commands from the previous frame's merge Canvas draw may still
	// reference it, and letting GC collect it would crash the render thread.
	if (!MergeMID || MergeMID->Parent != MergeMat)
	{
		RetirePPM(MergeMID);
		MergeMID = UMaterialInstanceDynamic::Create(MergeMat, this);
	}

	// ColorRT is the proxy capture's tonemapped LDR output (the inherited TextureTarget).
	MergeMID->SetTextureParameterValue(TEXT("ColorRT"), TextureTarget);
	MergeMID->SetTextureParameterValue(TEXT("AuxRT"), SharedAuxTextureTarget);
	return MergeMID;
}

UMaterialInstanceDynamic* UTempoCamera::GetOrCreateAuxAtlasMID()
{
	if (!SharedTextureTarget)
	{
		return nullptr;
	}

	if (!AuxAtlasMID)
	{
		const UTempoSensorsSettings* Settings = GetDefault<UTempoSensorsSettings>();
		UMaterialInterface* AuxMat = Settings ? Settings->GetCameraStitchAuxMaterial().Get() : nullptr;
		if (!AuxMat)
		{
			UE_LOG(LogTempoSensors, Error, TEXT("CameraStitchAuxMaterial is not set in TempoSensors settings."));
			return nullptr;
		}
		AuxAtlasMID = UMaterialInstanceDynamic::Create(AuxMat, this);
	}

	// The aux material samples the atlas via the resolve map: at each output pixel it picks the
	// owning tile's atlas UV (Weight >= 0.5) or the secondary's (Weight < 0.5), then reads
	// TileRT.a there with point sampling and unpacks label+depth bits. Pick-by-ownership rather
	// than blending — label is integer and depth is bit-packed, neither is safely averageable.
	AuxAtlasMID->SetTextureParameterValue(TEXT("TileRT"), SharedTextureTarget);
	AuxAtlasMID->SetTextureParameterValue(TEXT("OutputResolveMap"), OutputResolveMap);
	AuxAtlasMID->SetTextureParameterValue(TEXT("OutputResolveWeight"), OutputResolveWeight);
	return AuxAtlasMID;
}

UMaterialInstanceDynamic* UTempoCamera::GetOrCreateStitchColorMID()
{
	if (!SharedTextureTarget || !OutputResolveMap || !OutputResolveWeight)
	{
		return nullptr;
	}

	if (!StitchColorMID)
	{
		const UTempoSensorsSettings* Settings = GetDefault<UTempoSensorsSettings>();
		UMaterialInterface* StitchMat = Settings ? Settings->GetCameraStitchColorFeatherMaterial().Get() : nullptr;
		if (!StitchMat)
		{
			UE_LOG(LogTempoSensors, Error, TEXT("CameraStitchColorFeatherMaterial is not set in TempoSensors settings."));
			return nullptr;
		}
		StitchColorMID = UMaterialInstanceDynamic::Create(StitchMat, this);
	}

	StitchColorMID->SetTextureParameterValue(TEXT("AtlasRT"), SharedTextureTarget);
	// The resolve map's UVs address the atlas in 1x output pixels while AtlasRT is UpsamplingFactor
	// times larger; the material box-filters each 1x pixel's full footprint in AtlasRT, so it needs
	// the 1x size to find that footprint.
	StitchColorMID->SetVectorParameterValue(TEXT("AtlasSize"), FLinearColor(AtlasSize.X, AtlasSize.Y, 0.0f, 0.0f));
	StitchColorMID->SetTextureParameterValue(TEXT("OutputResolveMap"), OutputResolveMap);
	StitchColorMID->SetTextureParameterValue(TEXT("OutputResolveWeight"), OutputResolveWeight);
	return StitchColorMID;
}

UMaterialInstanceDynamic* UTempoCamera::GetOrCreateProxyTonemapMID()
{
	if (!SharedStitchHDRTextureTarget)
	{
		return nullptr;
	}

	const UTempoSensorsSettings* Settings = GetDefault<UTempoSensorsSettings>();
	UMaterialInterface* ProxyMat = Settings ? Settings->GetCameraProxyTonemapMaterial().Get() : nullptr;
	if (!ProxyMat)
	{
		UE_LOG(LogTempoSensors, Error, TEXT("CameraProxyTonemapMaterial is not set in TempoSensors settings."));
		return nullptr;
	}

	if (!ProxyTonemapMID || ProxyTonemapMID->Parent != ProxyMat)
	{
		// Remove any stale entry from WeightedBlendables and retire the old MID — render commands
		// from the previous frame's proxy CaptureScene may still reference it.
		if (ProxyTonemapMID)
		{
			PostProcessSettings.WeightedBlendables.Array.RemoveAll([this](const FWeightedBlendable& WB)
			{
				return WB.Object == ProxyTonemapMID;
			});
			RetirePPM(ProxyTonemapMID);
		}
		ProxyTonemapMID = UMaterialInstanceDynamic::Create(ProxyMat, this);
		PostProcessSettings.WeightedBlendables.Array.Add(FWeightedBlendable(1.0, ProxyTonemapMID));
	}

	// Bind to the post-stitch HDR target (the equidistant output, sized SizeXY), not the raw atlas
	// — by the time the proxy capture runs, the stitch+feather Canvas pass has resolved the
	// per-tile distorted outputs into a single equidistant HDR image.
	ProxyTonemapMID->SetTextureParameterValue(TEXT("HDRColorRT"), SharedStitchHDRTextureTarget);
	return ProxyTonemapMID;
}

void UTempoCamera::InitRenderTarget()
{
	if (SizeXY.X <= 0 || SizeXY.Y <= 0)
	{
		return;
	}

	// Super::InitRenderTarget allocates the inherited TextureTarget (LDR RGBA8, gamma 2.2) which
	// is the proxy's tonemapped output; because ShouldManageOwnReadback() returns false it does
	// not allocate staging textures or a distortion map, leaving both for us to manage.
	Super::InitRenderTarget();

	// SyncTiles must run before InitRenderTarget — it computes AtlasSize. Fall back to SizeXY in
	// edge cases where AtlasSize wasn't populated (e.g., InitRenderTarget called before BeginPlay
	// has run SyncTiles, or all tiles inactive).
	const FIntPoint AtlasSizeForRT = (AtlasSize.X > 0 && AtlasSize.Y > 0) ? AtlasSize : SizeXY;

	// Atlas RT is sized in K× pixels; per-tile geometry (TileDestOffset, TileOutputSizeXY,
	// AtlasSize) is kept in 1× output-domain pixels and scaled by K only when laying out the
	// per-tile ViewRect in RenderCapture.
	const float K = FMath::Max(1.0f, UpsamplingFactor);
	const FIntPoint AtlasSizeForRT_K(
		FMath::CeilToInt(K * AtlasSizeForRT.X),
		FMath::CeilToInt(K * AtlasSizeForRT.Y));

	// SharedTextureTarget is the atlas: one tile-per-view family renders directly into it, and
	// it feeds the stitch+feather Canvas pass that writes to SharedStitchHDRTextureTarget. Format
	// is fp32 — not for color dynamic range, but because each tile's distortion PPM bit-packs
	// (label, depth) into the alpha channel, and fp16 alpha does not have the mantissa bits to
	// preserve that. Point sampling is mandatory for the aux unpack pass; the color stitch
	// material reads exact texels and does its own filtering. Atlas dimensions are
	// K * AtlasSize, which may be larger than SizeXY when feathering (each tile gets a disjoint
	// atlas region) and is
	// further multiplied by UpsamplingFactor to give the perspective render denser pixels for
	// the distortion PPM to resample. The stitch pass filters each output pixel's footprint in
	// the atlas down to SizeXY.
	SharedTextureTarget = NewObject<UTextureRenderTarget2D>(this);
	SharedTextureTarget->TargetGamma = 1.0f;
	SharedTextureTarget->bGPUSharedFlag = true;
	SharedTextureTarget->RenderTargetFormat = ETextureRenderTargetFormat::RTF_RGBA32f;
	SharedTextureTarget->Filter = TextureFilter::TF_Nearest;
	SharedTextureTarget->InitAutoFormat(AtlasSizeForRT_K.X, AtlasSizeForRT_K.Y);

	// Stitch HDR RT: the equidistant-output-sized linear HDR target written by the stitch+feather
	// Canvas pass and read by the proxy tonemap PPM as scene color. Sized to SizeXY so the proxy's
	// canvas mapping is identity.
	SharedStitchHDRTextureTarget = NewObject<UTextureRenderTarget2D>(this);
	SharedStitchHDRTextureTarget->TargetGamma = 1.0f;
	SharedStitchHDRTextureTarget->bGPUSharedFlag = true;
	SharedStitchHDRTextureTarget->RenderTargetFormat = ETextureRenderTargetFormat::RTF_RGBA16f;
	SharedStitchHDRTextureTarget->Filter = TextureFilter::TF_Bilinear;
	SharedStitchHDRTextureTarget->InitAutoFormat(SizeXY.X, SizeXY.Y);

	// Aux RT carries packed label+depth bytes produced by the aux stitch pass. RGBA8 regardless
	// of bDepthEnabled (the aux channels are byte-packed integer data, not HDR color).
	SharedAuxTextureTarget = NewObject<UTextureRenderTarget2D>(this);
	SharedAuxTextureTarget->TargetGamma = GetDefault<UTempoSensorsSettings>()->GetSceneCaptureGamma();
	SharedAuxTextureTarget->RenderTargetFormat = ETextureRenderTargetFormat::RTF_RGBA8;
	SharedAuxTextureTarget->InitAutoFormat(SizeXY.X, SizeXY.Y);

	// Resolve maps describe (per equidistant-output pixel) which tile(s) cover it, where in the
	// atlas to sample, and how to feather. PF_A32B32G32R32F holds the two atlas UVs: the color stitch
	// floors UV * AtlasSize to find each pixel's footprint, and fp16's step near 1.0 (1/2048) would
	// land on the wrong pixel once the atlas is ~2k wide. PF_R16F holds the tile-A weight. Both use
	// TF_Nearest because the materials need exact per-output-pixel data (smearing the UVs across
	// pixel boundaries would create spurious atlas reads at seams).
	OutputResolveMap = UTexture2D::CreateTransient(SizeXY.X, SizeXY.Y, PF_A32B32G32R32F);
	OutputResolveMap->CompressionSettings = TC_HDR;
	OutputResolveMap->Filter = TF_Nearest;
	OutputResolveMap->AddressX = TA_Clamp;
	OutputResolveMap->AddressY = TA_Clamp;
	OutputResolveMap->SRGB = 0;

	OutputResolveWeight = UTexture2D::CreateTransient(SizeXY.X, SizeXY.Y, PF_R16F);
	OutputResolveWeight->CompressionSettings = TC_HDR;
	OutputResolveWeight->Filter = TF_Nearest;
	OutputResolveWeight->AddressX = TA_Clamp;
	OutputResolveWeight->AddressY = TA_Clamp;
	OutputResolveWeight->SRGB = 0;

	// Resource init is deferred to RebuildResolveMaps' UpdateResource after BulkData is filled.
	// Initializing the resource on the just-created transient would queue a render-thread InitRHI
	// that reads BulkData via FBulkData::GetCopy concurrently with the game thread's Lock in
	// RebuildResolveMaps, which races on FBulkData internals and corrupts the heap.
	RebuildResolveMaps();

	InitFinalRenderTargetAndStaging();
}

void UTempoCamera::InitFinalRenderTargetAndStaging()
{
	if (SizeXY.X <= 0 || SizeXY.Y <= 0)
	{
		return;
	}

	// Drop pending reads BEFORE swapping the RT pointer. Otherwise the render thread can pick
	// up OnRenderCompleted between the SharedFinalTextureTarget swap and the queue Empty(),
	// iterate stale in-flight reads (built against the previous 4B-or-8B staging), and feed
	// them the new RT — Read() then mismatches the per-pixel sizes and the subsequent memcpy
	// crashes in _platform_memmove. The captured TSharedPtr in the pending staging-copy
	// closure still keeps the old RT+staging pair alive together until it runs.
	TextureReadQueue.Empty();

	// SharedFinalTextureTarget format matches the staging / FCameraPixel layout: 4 bytes for
	// color+label, plus (when depth is enabled) 4 more bytes for discretized depth.
	const ETextureRenderTargetFormat FinalFormat = bDepthEnabled
		? ETextureRenderTargetFormat::RTF_RGBA16f
		: ETextureRenderTargetFormat::RTF_RGBA8;
	const EPixelFormat FinalPixelFormatOverride = bDepthEnabled
		? EPixelFormat::PF_A16B16G16R16
		: EPixelFormat::PF_Unknown;

	// Final merge RT, fed by the merge material. Format matches staging / FCameraPixel layout.
	SharedFinalTextureTarget = NewObject<UTextureRenderTarget2D>(this);
	SharedFinalTextureTarget->TargetGamma = GetDefault<UTempoSensorsSettings>()->GetSceneCaptureGamma();
	SharedFinalTextureTarget->bGPUSharedFlag = true;
	SharedFinalTextureTarget->RenderTargetFormat = FinalFormat;
	if (FinalPixelFormatOverride == EPixelFormat::PF_Unknown)
	{
		SharedFinalTextureTarget->InitAutoFormat(SizeXY.X, SizeXY.Y);
	}
	else
	{
		SharedFinalTextureTarget->InitCustomFormat(SizeXY.X, SizeXY.Y, FinalPixelFormatOverride, true);
	}

	AllocateStagingTextures(SharedFinalTextureTarget->SizeX, SharedFinalTextureTarget->SizeY, SharedFinalTextureTarget->GetFormat());
}

int32 UTempoCamera::GetNumActiveTiles() const
{
	int32 Count = 0;
	for (const FTempoCameraTile& Tile : Tiles)
	{
		if (Tile.bActive)
		{
			++Count;
		}
	}
	return Count;
}

void UTempoCamera::RenderCapture()
{
	FTempoCameraPreparedCapture Prepared;
	if (PrepareCapture(Prepared))
	{
		TempoMultiViewCapture::FCaptureSink Sink;
		RenderPreparedCapture(Prepared, Sink);
	}
}

bool UTempoCamera::IsSingleTileFastPath() const
{
	return GetNumActiveTiles() == 1 && UpsamplingFactor == 1.0f
		&& (!bDepthEnabled || (CVarFastPathWithDepth.GetValueOnGameThread() && !GetDefault<UTempoSensorsSettings>()->IsCameraPostProcessMaterialWithDepthDirectNull()));
}

void UTempoCamera::ForEachViewState(TFunctionRef<void(FSceneViewStateInterface*)> Callback)
{
	for (FTempoCameraTile& Tile : Tiles)
	{
		if (FSceneViewStateInterface* ViewState = Tile.ViewState.GetReference())
		{
			Callback(ViewState);
		}
	}
}

bool UTempoCamera::PrepareCapture(FTempoCameraPreparedCapture& P)
{
	// Camera-specific guard: the fast path renders directly to SharedFinalTextureTarget and the
	// multi-tile path reads back from it; either way its resource must be valid.
	if (!SharedFinalTextureTarget)
	{
		return false;
	}

	FTextureRenderTargetResource* SharedRTResource = SharedFinalTextureTarget->GameThread_GetRenderTargetResource();
	if (!SharedRTResource)
	{
		return false;
	}

	UWorld* World = GetWorld();
	FSceneInterface* Scene = World ? World->Scene : nullptr;
	if (!Scene)
	{
		return false;
	}
	P.SharedRTResource = SharedRTResource;
	P.Scene = Scene;

	// The multi-view tile path below renders via its own FSceneRenderer and never calls
	// UpdateSceneCaptureContents, so it must expand FRayTracingScene's readback rings itself. This
	// has to happen before RenderTiles enqueues its scene render: a ray-tracing render that runs
	// against the engine-default ring of 4 overruns immediately once several sensors capture per
	// frame. The call is idempotent and persistent, so the first camera each frame covers the rest.
	EnsureRayTracingReadbackBuffersExpanded(Scene);

	// The camera always renders with ray tracing enabled (ApplyPhotorealisticRenderSettings sets
	// bUseRayTracingIfEnabled), so Update() marks bUsedThisFrame for it anyway and this is a no-op in
	// practice. Kept for uniformity: any render mode change that drops ray tracing here would otherwise
	// silently re-expose the release race.
	PinRayTracingSceneUsedThisFrame(Scene);

	// Single-tile fast path: when there's exactly one active tile and no upsampling is requested,
	// render with full post-process (bloom/AE/tonemap on) directly to SharedFinalTextureTarget,
	// skipping the stitch, aux unpack, proxy tonemap capture, and merge passes. Saves a separate
	// FSceneRenderer pass plus the Canvas blits per frame. With depth on, the tile's material packs
	// the final pixel itself (see SetTileDepthEnabled). Only viable for UpsamplingFactor == 1 because
	// the fast path writes straight to the 1× final RT with no place to do the K→1 downsample.
	P.bSingleTileFastPath = IsSingleTileFastPath();
	const bool bSingleTileFastPath = P.bSingleTileFastPath;

	// Force camera cut on path-mode transition: the active tile's TAA/AE history was conditioned
	// on a different show-flag set, so reusing it would alias.
	if (bSingleTileFastPath != bWasSingleTileFastPath)
	{
		for (FTempoCameraTile& Tile : Tiles)
		{
			if (Tile.bActive)
			{
				Tile.bCameraCut = true;
			}
		}
	}
	bWasSingleTileFastPath = bSingleTileFastPath;

	// The two paths use different materials. The one a tile was set up with can be the other path's: which
	// path renders depends on every tile.
	for (FTempoCameraTile& Tile : Tiles)
	{
		if (Tile.bActive && Tile.PostProcessMaterialInstance && Tile.PostProcessMaterialInstance->Parent != GetTileMaterial(bDepthEnabled))
		{
			ApplyTileDepthEnabled(Tile);
		}
	}

	// Per-tile geometry (TileDestOffset, TileOutputSizeXY) is in 1× output pixels; the atlas RT
	// is sized at K× output. Round each ViewRect *edge* through K so adjacent tiles' rects share
	// their boundary exactly (rounding offset and size independently could leave a gap or overlap
	// on the seam).
	const float K = FMath::Max(1.0f, UpsamplingFactor);

	// Per-tile view origin (shared across tiles) — the camera's world location.
	const FTransform CameraWorld = GetComponentToWorld();
	const FVector ViewLocation = CameraWorld.GetTranslation();
	const FQuat CameraWorldRotation = CameraWorld.GetRotation();

	// Axis swap for UE view rotation convention: view x = world z, view y = world x, view z = world y.
	const FMatrix ViewAxisSwap(
		FPlane(0, 0, 1, 0),
		FPlane(1, 0, 0, 0),
		FPlane(0, 1, 0, 0),
		FPlane(0, 0, 0, 1));

	// Fast-path PP: a copy of the component's user-authored PostProcessSettings (so the user's
	// AE/Bloom/color-grading actually take effect — the tile's PP is bare except for the distortion
	// PPM and the manual-AE override used in multi-tile mode). Strip the proxy tonemap PPM (which
	// samples SharedTextureTarget — unused in fast-path) and layer the tile's distortion PPM on top.
	// Stack-local so it lives until RenderTiles returns; FViewSetup holds a pointer.
	FPostProcessSettings& FastPathPP = P.FastPathPP;
	if (bSingleTileFastPath)
	{
		FastPathPP = PostProcessSettings;
		if (ProxyTonemapMID)
		{
			FastPathPP.WeightedBlendables.Array.RemoveAll([this](const FWeightedBlendable& WB)
			{
				return WB.Object == ProxyTonemapMID;
			});
		}
	}

	// Build one FSceneViewFamily containing all tile views and render it into SharedTextureTarget
	// (the atlas) via TempoMultiViewCapture::RenderTiles. Each tile contributes its own view state
	// (TAA/AE history) and post-process; they share the family's shadow setup, scene uniform
	// buffer, Lumen/RT wire-up, and GPU scene update.
	TArray<TempoMultiViewCapture::FViewSetup>& ViewSetups = P.ViewSetups;
	ViewSetups.Reset();
	ViewSetups.Reserve(GetNumActiveTiles());
	FTempoCameraTile*& SingleActiveTile = P.SingleActiveTile;
	SingleActiveTile = nullptr;

	// Motion vector rewarp: the object-motion part of a tile's velocity vectors spans one scene tick
	// (the engine advances previous transforms once per engine tick, from the engine loop) while its
	// camera part spans the whole interval since the tile last rendered. World time advances by one
	// tick per engine tick, so the ratio of the two intervals is the factor to stretch the former by.
	// A tile that rendered last tick gets a factor of one and needs nothing; the extension is only
	// attached to the family when some tile needs stretching.
	FTempoMotionVectorRewarpViewExtension* RewarpExtension = bRewarpMotionVectors ? GetOrCreateMotionVectorRewarpExtension() : nullptr;

	// The label channel is packed from the custom depth pass's stencil. Render that pass only while
	// something will read the label; the color path never does. The proxy render below skips it
	// unconditionally: its material replaces scene color without sampling the stencil.
	bool bLabelsPending;
	bool bColorPending;
	{
		FScopeLock RequestsLock(&RequestsMutex);
		bColorPending = !PendingColorImageRequests.IsEmpty() || !PendingVideoRequests.IsEmpty()
			|| GFrameCounter - LastColorRequestFrame <= static_cast<uint64>(LabelOffDebounceFrames);
		bLabelsPending = !PendingLabelImageRequests.IsEmpty() || !PendingBoundingBoxesRequests.IsEmpty();
	}
	for (const FEncodedImageRequest& Request : PendingEncodedImageRequests)
	{
		bColorPending |= Request.Kind == ETempoEncodedImageKind::Color;
		bLabelsPending |= Request.Kind == ETempoEncodedImageKind::Label;
	}
	P.bLabelsNeeded = bLabelsPending || GFrameCounter - LastLabelRequestFrame <= static_cast<uint64>(LabelOffDebounceFrames);
	// Depth and labels need no lighting, so render unlit while nothing asks for color. A capture that
	// nothing asked anything of keeps its color.
	P.bColorNeeded = bColorPending || !(bDepthEnabled || P.bLabelsNeeded) || !CVarSkipUnrequestedColor.GetValueOnGameThread();
	if (P.bColorNeeded != bWasColorNeeded)
	{
		// The history was rendered with other lighting.
		for (FTempoCameraTile& Tile : Tiles)
		{
			Tile.bCameraCut |= Tile.bActive;
		}
		bWasColorNeeded = P.bColorNeeded;
	}
	const double CaptureWorldTime = World->GetTimeSeconds();
	const double SceneTickDeltaSeconds = World->GetDeltaSeconds();
	bool& bAnyTileNeedsRewarp = P.bAnyTileNeedsRewarp;
	bAnyTileNeedsRewarp = false;
	// The volumetric fog history blend is rescaled by the same factor (see
	// FScopedVolumetricFogHistoryRescale); it is one setting for the family, so the largest tile
	// factor is used. Tiles capture together, so they only differ when one was just activated.
	float& MaxExtrapolationFactor = P.MaxExtrapolationFactor;
	MaxExtrapolationFactor = 1.0f;
	if (!bSingleTileFastPath)
	{
		// The tiles take the controller's bias, so step it first.
		UpdateSharedExposure(false, nullptr);
	}
	for (FTempoCameraTile& Tile : Tiles)
	{
		if (!Tile.bActive)
		{
			continue;
		}
		SingleActiveTile = &Tile;

		// Multi-tile runs manual exposure at the shared bias so tiles can't diverge in brightness.
		// Re-set every frame so it's clean if we just transitioned out of fast-path.
		if (!bSingleTileFastPath)
		{
			ApplyTileExposureSettings(Tile);
		}

		// Switch the distortion material's label encoding: bit-packed (label + 1 in the fp32
		// alpha's exponent field, depth in the sign bit + mantissa -- see TempoSensorsConstants.h)
		// for the HDR atlas path, normalized (label / 255) for direct-to-LDR fast path so the byte
		// survives RGBA8 quantization.
		if (Tile.PostProcessMaterialInstance)
		{
			Tile.PostProcessMaterialInstance->SetScalarParameterValue(
				TEXT("UseNormalizedLabel"), bSingleTileFastPath ? 1.0f : 0.0f);

			// Fast-path PP starts from the component's settings (no distortion PPM); add the tile's
			// distortion PPM here so the view picks it up alongside the user's AE/bloom/etc.
			if (bSingleTileFastPath)
			{
				FastPathPP.WeightedBlendables.Array.Add(FWeightedBlendable(1.0f, Tile.PostProcessMaterialInstance));
			}
		}

		// Tile world rotation = camera world rotation * tile relative rotation; the view matrix is
		// the inverse of that quat, followed by the capture-view axis swap.
		const FQuat TileWorldRotation = CameraWorldRotation * Tile.RelativeRotation.Quaternion() * Tile.FitRotation;
		FMatrix ViewRotationMatrix = FQuatRotationMatrix(TileWorldRotation.Inverse()) * ViewAxisSwap;

		// Off-axis perspective projection. The frustum bounds come from the tile's
		// FDistortionRenderConfig, which sized them to tightly enclose the actually-used render
		// quadrant. For symmetric (centered) tiles this reproduces FReversedZPerspectiveMatrix
		// exactly (TanLeft = -TanRight, TanTop = -TanBottom). For corner / off-axis tiles the
		// frustum collapses around the active quadrant so the rasterizer no longer wastes pixels
		// on the empty regions of a symmetric frustum — same render-target size, ~2x effective
		// resolution at the tile's outer edges. Overscan inflates symmetrically around the
		// frustum's center, matching the legacy behavior of growing tan(half-FOV) by (1 + Overscan).
		const float NearClip = bOverride_CustomNearClippingPlane ? CustomNearClippingPlane : GNearClippingPlane;
		const FIntPoint TileSize = Tile.TileOutputSizeXY;

		const double TanCenterX = 0.5 * (Tile.TanLeft + Tile.TanRight);
		const double TanCenterY = 0.5 * (Tile.TanTop + Tile.TanBottom);
		const double TanHalfW = 0.5 * (Tile.TanRight - Tile.TanLeft) * (1.0 + Overscan);
		const double TanHalfH = 0.5 * (Tile.TanBottom - Tile.TanTop) * (1.0 + Overscan);
		const double L = TanCenterX - TanHalfW;
		const double R = TanCenterX + TanHalfW;
		const double T = TanCenterY - TanHalfH;
		const double B = TanCenterY + TanHalfH;

		const double Sx = 2.0 / (R - L);
		const double Sy = 2.0 / (B - T);
		const double Cx = -(R + L) / (R - L);
		const double Cy = (T + B) / (B - T);

		FMatrix ProjectionMatrix = FMatrix::Identity;
		ProjectionMatrix.M[0][0] = static_cast<float>(Sx);
		ProjectionMatrix.M[0][1] = 0.0f;
		ProjectionMatrix.M[0][2] = 0.0f;
		ProjectionMatrix.M[0][3] = 0.0f;
		// The horizontal bounds measure tan_x + Skew * tan_y (down), and view space Y points up.
		ProjectionMatrix.M[1][0] = static_cast<float>(-Sx * Tile.Skew);
		ProjectionMatrix.M[1][1] = static_cast<float>(Sy);
		ProjectionMatrix.M[1][2] = 0.0f;
		ProjectionMatrix.M[1][3] = 0.0f;
		ProjectionMatrix.M[2][0] = static_cast<float>(Cx);
		ProjectionMatrix.M[2][1] = static_cast<float>(Cy);
		ProjectionMatrix.M[2][3] = 1.0f;
		ProjectionMatrix.M[3][0] = 0.0f;
		ProjectionMatrix.M[3][1] = 0.0f;
		ProjectionMatrix.M[3][3] = 0.0f;
#if ENGINE_MAJOR_VERSION == 5 && ENGINE_MINOR_VERSION >= 8
		// ERHIZBuffer was removed in 5.8; an inverted (reversed) Z buffer is now always assumed.
		if (/* DISABLES CODE */ (true))
#else
		if ((int32)ERHIZBuffer::IsInverted)
#endif
		{
			// Reversed-Z infinite far plane (MinZ == MaxZ branch of FReversedZPerspectiveMatrix).
			ProjectionMatrix.M[2][2] = 0.0f;
			ProjectionMatrix.M[3][2] = NearClip;
		}
		else
		{
			// Forward-Z infinite far plane (MinZ == MaxZ branch of FPerspectiveMatrix); Z_PRECISION
			// is 0 in the engine so the (1 - Z_PRECISION) factor collapses to 1.
			ProjectionMatrix.M[2][2] = 1.0f;
			ProjectionMatrix.M[3][2] = -NearClip;
		}

		TempoMultiViewCapture::FViewSetup& Setup = ViewSetups.AddDefaulted_GetRef();
		Setup.ViewState = Tile.ViewState.GetReference();
		Setup.PostProcessSettings = bSingleTileFastPath ? &FastPathPP : &Tile.PostProcessSettings;
		Setup.PostProcessBlendWeight = 1.0f;
		Setup.bCameraCut = Tile.bCameraCut;
		Tile.bCameraCut = false;

		// A camera cut discards the history there would be to rewarp against.
		const float ExtrapolationFactor = Setup.bCameraCut
			? 1.0f
			: FTempoMotionVectorRewarpViewExtension::ComputeExtrapolationFactor(CaptureWorldTime, Tile.LastCaptureWorldTime, SceneTickDeltaSeconds);
		MaxExtrapolationFactor = FMath::Max(MaxExtrapolationFactor, ExtrapolationFactor);
		if (RewarpExtension)
		{
			RewarpExtension->SetExtrapolationFactor(Setup.ViewState, ExtrapolationFactor);
			bAnyTileNeedsRewarp |= ExtrapolationFactor > 1.0f;
		}
		Tile.LastCaptureWorldTime = CaptureWorldTime;
		Setup.ViewLocation = ViewLocation;
		Setup.ViewRotationMatrix = ViewRotationMatrix;
		Setup.ProjectionMatrix = ProjectionMatrix;
		const FIntPoint ViewRectMinK(
			FMath::RoundToInt(K * Tile.TileDestOffset.X),
			FMath::RoundToInt(K * Tile.TileDestOffset.Y));
		const FIntPoint ViewRectMaxK(
			FMath::RoundToInt(K * (Tile.TileDestOffset.X + TileSize.X)),
			FMath::RoundToInt(K * (Tile.TileDestOffset.Y + TileSize.Y)));
		Setup.ViewRect = FIntRect(ViewRectMinK, ViewRectMaxK);
		Setup.FOV = Tile.FOVAngle;
	}

	P.ResolutionFraction = bEnableScreenPercentage
		? FMath::Clamp(ScreenPercentage / 100.0f, 0.25f, 2.0f)
		: 1.0f;
	return !ViewSetups.IsEmpty();
}

void UTempoCamera::SetCaptureExtensionsActive(const FTempoCameraPreparedCapture& P, bool bActive, bool bOwnViewsOnly)
{
	if (P.bAnyTileNeedsRewarp && bRewarpMotionVectors)
	{
		GetOrCreateMotionVectorRewarpExtension()->SetActive(bActive);
	}
	if (!P.bLabelsNeeded)
	{
		FTempoCustomDepthSkipViewExtension* CustomDepthSkip = GetOrCreateCustomDepthSkipExtension();
		if (bActive)
		{
			TArray<const FSceneViewStateInterface*> OwnViewStates;
			if (bOwnViewsOnly)
			{
				for (const TempoMultiViewCapture::FViewSetup& Setup : P.ViewSetups)
				{
					OwnViewStates.Add(Setup.ViewState);
				}
			}
			CustomDepthSkip->SetViewStateFilter(MoveTemp(OwnViewStates));
		}
		CustomDepthSkip->SetActive(bActive);
	}
}

void UTempoCamera::RenderPreparedCapture(FTempoCameraPreparedCapture& P, TempoMultiViewCapture::FCaptureSink& Sink)
{
	FSceneInterface* Scene = P.Scene;
	const bool bSingleTileFastPath = P.bSingleTileFastPath;
	const TArray<TempoMultiViewCapture::FViewSetup>& ViewSetups = P.ViewSetups;
	const float ResolutionFraction = P.ResolutionFraction;
	const float MaxExtrapolationFactor = P.MaxExtrapolationFactor;

	const FEngineShowFlags LitShowFlags = ShowFlags;
	const bool bLitRayTracing = bUseRayTracingIfEnabled;
	if (!P.bColorNeeded)
	{
		OptimizeShowFlagsForNoColor(ShowFlags);
		bUseRayTracingIfEnabled = false;
	}

	if (bSingleTileFastPath)
	{
		// Single tile, full post-process: render straight to the final RT in LDR. The distortion
		// PPM packs label/255 into alpha; RGBA8 quantization preserves the byte exactly.
		TempoMultiViewCapture::FScopedVolumetricFogHistoryRescale ScopedFogHistory(MaxExtrapolationFactor, Sink.GetBuilder());
		SetCaptureExtensionsActive(P, true, false);
		Sink.RenderTiles(Scene, this, SharedFinalTextureTarget, ViewSetups, ESceneCaptureSource::SCS_FinalColorLDR, ResolutionFraction);
		SetCaptureExtensionsActive(P, false, false);
	}
	else
	{
		// Multi-tile: HDR atlas (pre-tonemap) so the proxy capture below can meter and tonemap once
		// across the stitched output. Tile-appropriate show flags (no bloom/DOF/motionblur/etc)
		// differ from the proxy's — swap them around the call. The EyeAdaptation show flag must
		// remain set for the tiles: the engine only honors their AutoExposureBias, and only computes
		// a PreExposure for them, while it is. Manual exposure is what stops them from adapting.
		const FEngineShowFlags SavedShowFlags = ShowFlags;
		ApplyTileShowFlags();

		{
			TempoMultiViewCapture::FScopedVolumetricFogHistoryRescale ScopedFogHistory(MaxExtrapolationFactor, Sink.GetBuilder());
			SetCaptureExtensionsActive(P, true, false);
			Sink.RenderTiles(Scene, this, SharedTextureTarget, ViewSetups, ESceneCaptureSource::SCS_FinalColorHDR, ResolutionFraction);
			SetCaptureExtensionsActive(P, false, false);
		}

		ShowFlags = SavedShowFlags;

		if (P.bColorNeeded)
		{
			AddStitch(Sink);
		}
	}

	ShowFlags = LitShowFlags;
	bUseRayTracingIfEnabled = bLitRayTracing;

	FinishCapture(P, Sink);
}

void UTempoCamera::ApplyTileShowFlags()
{
	ShowFlags.SetLocalExposure(false);
	ShowFlags.SetMotionBlur(false);
	ShowFlags.SetLensFlares(false);
	ShowFlags.SetBloom(false);
	ShowFlags.SetColorGrading(false);
	ShowFlags.SetVignette(false);
	ShowFlags.SetDepthOfField(false);
}

void UTempoCamera::AddStitch(TempoMultiViewCapture::FCaptureSink& Sink)
{
	// Stitch + feather pass: resolves the per-tile distorted atlas into a single equidistant
	// HDR image (SharedStitchHDRTextureTarget, sized SizeXY). The resolve map drives where to
	// sample the atlas and how to blend across overlapping tile coverage near seams. The proxy
	// capture below reads this RT (via HDRColorRT) as scene color before bloom/AE/tonemap.
	if (SharedStitchHDRTextureTarget)
	{
		Sink.Command([this]()
		{
		if (UMaterialInstanceDynamic* StitchMID = GetOrCreateStitchColorMID())
		{
			UCanvas* Canvas = nullptr;
			FVector2D CanvasSize(0.0, 0.0);
			FDrawToRenderTargetContext Ctx;
			UKismetRenderingLibrary::BeginDrawCanvasToRenderTarget(this, SharedStitchHDRTextureTarget, Canvas, CanvasSize, Ctx);

			FCanvasTileItem Item(
				FVector2D::ZeroVector,
				StitchMID->GetRenderProxy(),
				FVector2D(SizeXY.X, SizeXY.Y),
				FVector2D(0.0, 0.0),
				FVector2D(1.0, 1.0));
			Item.BlendMode = SE_BLEND_Opaque;
			Canvas->DrawItem(Item);

			UKismetRenderingLibrary::EndDrawCanvasToRenderTarget(this, Ctx);

			EnqueueExposureMeter();
		}
		});
	}
}

void UTempoCamera::FinishCapture(FTempoCameraPreparedCapture& P, TempoMultiViewCapture::FCaptureSink& Sink)
{
	const bool bSingleTileFastPath = P.bSingleTileFastPath;
	FTempoCameraTile* SingleActiveTile = P.SingleActiveTile;
	FTextureRenderTargetResource* SharedRTResource = P.SharedRTResource;
	const bool bLabelsNeeded = P.bLabelsNeeded;
	FTempoCustomDepthSkipViewExtension* CustomDepthSkip = GetOrCreateCustomDepthSkipExtension();

	// The encoded images that this capture has what it takes for. The others wait.
	TArray<FEncodedImageRequest> EncodedImageRequests;
	for (int32 Index = 0; Index < PendingEncodedImageRequests.Num();)
	{
		const ETempoEncodedImageKind Kind = PendingEncodedImageRequests[Index].Kind;
		if ((Kind == ETempoEncodedImageKind::Color && !P.bColorNeeded)
			|| (Kind == ETempoEncodedImageKind::Depth && !bDepthEnabled)
			|| (Kind == ETempoEncodedImageKind::Label && !bLabelsNeeded))
		{
			++Index;
			continue;
		}
		EncodedImageRequests.Add(MoveTemp(PendingEncodedImageRequests[Index]));
		PendingEncodedImageRequests.RemoveAt(Index);
	}

	// The GPU splits the packed image into what clients are sent, when it can. Then the packed one is read
	// back only to check the split. With no split, it is read back for the CPU to decode, unless this capture
	// answers encoded images and nobody has asked for anything else.
	const TSharedPtr<FTempoCameraSplitRead> SplitRead = MakeSplitRead(P.bColorNeeded, bLabelsNeeded);
	bool bReadPackedImage = SplitRead ? CVarSplitOnGPU.GetValueOnGameThread() == 2 : EncodedImageRequests.IsEmpty() || bRequestedSinceCapture;
	if (!SplitRead && !bReadPackedImage)
	{
		FScopeLock RequestsLock(&RequestsMutex);
		bReadPackedImage = GetPendingRequestKinds_Locked() != 0;
	}

	TSharedPtr<FTextureRead> NewRead;
	if (bReadPackedImage)
	{
		// Build the FTextureRead for the stitched output, sized to the camera's final SizeXY.
		TMap<uint8, uint8> InstanceToSemanticMap;
		TSet<uint8> ClassInstanceIds;
		if (UTempoActorLabeler* Labeler = GetWorld()->GetSubsystem<UTempoActorLabeler>())
		{
			InstanceToSemanticMap = Labeler->GetInstanceToSemanticIdMap();
			ClassInstanceIds = Labeler->GetClassInstanceIds();
		}

		if (bDepthEnabled)
		{
			NewRead = MakeShared<TTextureRead<FCameraPixelWithDepth>>(
				SizeXY, SequenceId, GetWorld()->GetTimeSeconds(), GetOwnerName(), GetSensorName(),
				GetComponentTransform(), MinDepth, MaxDepth, MoveTemp(InstanceToSemanticMap), MoveTemp(ClassInstanceIds),
				bLabelsNeeded);
		}
		else
		{
			NewRead = MakeShared<TTextureRead<FCameraPixelNoDepth>>(
				SizeXY, SequenceId, GetWorld()->GetTimeSeconds(), GetOwnerName(), GetSensorName(),
				GetComponentTransform(), MoveTemp(InstanceToSemanticMap), MoveTemp(ClassInstanceIds), bLabelsNeeded);
		}

		NewRead->bColorRendered = P.bColorNeeded;
		NewRead->StagingTexture = AcquireNextStagingTexture();
	}
	if (SplitRead)
	{
		SplitRead->bColorRendered = P.bColorNeeded;
		SplitRead->Packed = NewRead;
	}

	const TSharedPtr<FTextureRead> QueuedRead = SplitRead ? TSharedPtr<FTextureRead>(SplitRead) : NewRead;
	if (QueuedRead)
	{
		// The readback watcher reads this off the render thread and launches the decode straight away,
		// through the camera's handle, instead of leaving it to the render thread's next poll or the game
		// thread's next send. While a client steps, neither runs until the step it is running ends.
		QueuedRead->OnReadCompleteOffRenderThread = [Handle = TWeakPtr<FLaunchHandle>(LaunchHandle)](const TSharedRef<FTextureRead>&)
		{
			if (const TSharedPtr<FLaunchHandle> Pinned = Handle.Pin())
			{
				FScopeLock Lock(&Pinned->Lock);
				if (Pinned->Camera)
				{
					Pinned->Camera->LaunchDecodeForCompletedRead_RenderThread();
				}
			}
		};
	}

	{
		// SequenceId under the lock: a request can arrive off the game thread (the ROS bridge asks again
		// from a decode task), and reads it there to learn which capture is next.
		FScopeLock RequestsLock(&RequestsMutex);
		SequenceId++;
		// A request still waiting counts toward the next capture too, even if a decode takes it first.
		bRequestedSinceCapture = GetPendingRequestKinds_Locked() != 0;
		const int32 ForgetBefore = SequenceId - StreamForgetCaptures;
		for (auto It = StreamLastSequenceIds.CreateIterator(); It; ++It)
		{
			if (It.Value() < ForgetBefore)
			{
				It.RemoveCurrent();
			}
		}
	}

	if (!bSingleTileFastPath)
	{
		// Single full-screen aux unpack pass: samples SharedTextureTarget.a across the whole atlas
		// and writes label+depth bytes into SharedAuxTextureTarget. Replaces the legacy N per-tile
		// draws — the shader logic is unchanged, only the source texture (atlas) and draw extent
		// differ.
		if (SharedAuxTextureTarget)
		{
			Sink.Command([this]()
			{
			if (UMaterialInstanceDynamic* AuxMID = GetOrCreateAuxAtlasMID())
			{
				UCanvas* Canvas = nullptr;
				FVector2D CanvasSize(0.0, 0.0);
				FDrawToRenderTargetContext Ctx;
				UKismetRenderingLibrary::BeginDrawCanvasToRenderTarget(this, SharedAuxTextureTarget, Canvas, CanvasSize, Ctx);

				FCanvasTileItem Item(
					FVector2D::ZeroVector,
					AuxMID->GetRenderProxy(),
					FVector2D(SizeXY.X, SizeXY.Y),
					FVector2D(0.0, 0.0),
					FVector2D(1.0, 1.0));
				Item.BlendMode = SE_BLEND_Opaque;
				Canvas->DrawItem(Item);

				UKismetRenderingLibrary::EndDrawCanvasToRenderTarget(this, Ctx);
			}
			});
		}

		// Proxy scene capture: the PPM (appended to PostProcessSettings.WeightedBlendables by
		// GetOrCreateProxyTonemapMID) replaces scene color with SharedStitchHDRTextureTarget's HDR
		// linear color before Bloom/AE/Tonemapper, so the tonemapped LDR output landing in the
		// inherited TextureTarget is effectively tonemap(stitched HDR).
		if (P.bColorNeeded && GetOrCreateProxyTonemapMID())
		{
			// The proxy's scene render is useless — its PPM overwrites scene color before bloom/AE. Hide
			// world geometry and lighting so nothing gets rasterized.
			auto PrevShowFlags = ShowFlags;
			ShowFlags.SetAtmosphere(false);
			ShowFlags.SetFog(false);
			ShowFlags.SetDynamicShadows(false);
			ShowFlags.SetStaticMeshes(false);
			ShowFlags.SetSkeletalMeshes(false);
			ShowFlags.SetLandscape(false);
			ShowFlags.SetSkyLighting(false);
			ShowFlags.SetTranslucency(false);
			ShowFlags.SetParticles(false);
			ShowFlags.SetAntiAliasing(false);
			ShowFlags.SetTemporalAA(false);
			ShowFlags.SetNaniteMeshes(false);
			ShowFlags.SetInstancedStaticMeshes(false);
			ShowFlags.SetInstancedFoliage(false);
			ShowFlags.SetInstancedGrass(false);
			ShowFlags.SetCloud(false);
			ShowFlags.SetDecals(false);
			ShowFlags.SetBSP(false);
			ShowFlags.SetPaper2DSprites(false);
			ShowFlags.SetTextRender(false);

			// But wait! Lighting actually has to be on in order for exposure bias to be read back on the cpu
			ShowFlags.SetLighting(true);

			// Pin the proxy to an exposure of exactly 1 so it only tonemaps: the tiles already carry
			// the camera's exposure (UpdateSharedExposure, metered by ExposureMeter). A histogram
			// method with an empty brightness range makes the engine force that one exposure every
			// frame with no smoothing, times the bias curve, which UpdateSharedExposure divides out as
			// ProxyGain. The camera's own range, speed, bias and bias curve settings are applied by the
			// controller instead.
			FPostProcessSettings& ProxyPP = PostProcessSettings;
			const uint8 SavedOverrideMethod = ProxyPP.bOverride_AutoExposureMethod;
			const uint8 SavedOverrideMinBrightness = ProxyPP.bOverride_AutoExposureMinBrightness;
			const uint8 SavedOverrideMaxBrightness = ProxyPP.bOverride_AutoExposureMaxBrightness;
			const uint8 SavedOverrideBias = ProxyPP.bOverride_AutoExposureBias;
			const TEnumAsByte<EAutoExposureMethod> SavedMethod = ProxyPP.AutoExposureMethod;
			const float SavedMinBrightness = ProxyPP.AutoExposureMinBrightness;
			const float SavedMaxBrightness = ProxyPP.AutoExposureMaxBrightness;
			const float SavedBias = ProxyPP.AutoExposureBias;

			// OverridePostProcessSettings lerps these three from the scene's values by
			// PostProcessBlendWeight. Overshoot so that the blend lands on the pin at any weight, not
			// just 1; below 1 the min and max can come out an ulp apart, which the engine's clamp absorbs.
			const float PinWeight = FMath::Clamp(PostProcessBlendWeight, UE_KINDA_SMALL_NUMBER, 1.0f);
			const FTempoAutoExposureSettings SceneAE = ResolveAutoExposureSettings(GetWorld(), GetComponentLocation(), PostProcessSettings, 0.0f);
			const auto PinTo = [PinWeight](float Scene, float Pin)
			{
				return PinWeight >= 1.0f ? Pin : Scene + (Pin - Scene) / PinWeight;
			};

			const float MeterBrightness = LuminanceToBrightness(1.0f, GetLuminanceMax());
			ProxyPP.bOverride_AutoExposureMethod = true;
			ProxyPP.AutoExposureMethod = AEM_Histogram;
			ProxyPP.bOverride_AutoExposureMinBrightness = true;
			ProxyPP.AutoExposureMinBrightness = PinTo(SceneAE.MinBrightness, MeterBrightness);
			ProxyPP.bOverride_AutoExposureMaxBrightness = true;
			ProxyPP.AutoExposureMaxBrightness = PinTo(SceneAE.MaxBrightness, MeterBrightness);
			ProxyPP.bOverride_AutoExposureBias = true;
			ProxyPP.AutoExposureBias = PinTo(SceneAE.Bias, 0.0f);

			// The PPM sits at "scene color before bloom" and samples only the stitched HDR target, so
			// everything the renderer produces upstream of it is discarded. With no geometry drawn,
			// global illumination, reflections, MegaLights and the ray tracing scene would run over an
			// empty scene for nothing; turn them off for this render. Lighting itself stays on above
			// so the exposure histogram is still read back.
			const uint8 SavedOverrideGI = ProxyPP.bOverride_DynamicGlobalIlluminationMethod;
			const uint8 SavedOverrideReflections = ProxyPP.bOverride_ReflectionMethod;
			const uint8 SavedOverrideMegaLights = ProxyPP.bOverride_bMegaLights;
			const TEnumAsByte<EDynamicGlobalIlluminationMethod::Type> SavedGI = ProxyPP.DynamicGlobalIlluminationMethod;
			const TEnumAsByte<EReflectionMethod::Type> SavedReflections = ProxyPP.ReflectionMethod;
			const uint8 SavedMegaLights = ProxyPP.bMegaLights;
			const bool SavedUseRayTracing = bUseRayTracingIfEnabled;
			ProxyPP.bOverride_DynamicGlobalIlluminationMethod = true;
			ProxyPP.DynamicGlobalIlluminationMethod = EDynamicGlobalIlluminationMethod::None;
			ProxyPP.bOverride_ReflectionMethod = true;
			ProxyPP.ReflectionMethod = EReflectionMethod::None;
			ProxyPP.bOverride_bMegaLights = true;
			ProxyPP.bMegaLights = false;
			// UpdateSceneCaptureContents pins the ray tracing scene's readback buffers ahead of this
			// render, which is what makes a render without ray tracing safe while the main viewport
			// still builds the ray tracing scene every frame.
			bUseRayTracingIfEnabled = false;

			{
				CustomDepthSkip->SetViewStateFilter({});
				FScopedCustomDepthSkip ScopedProxyCustomDepthSkip(CustomDepthSkip);
				CaptureScene();
			}

			bUseRayTracingIfEnabled = SavedUseRayTracing;
			ProxyPP.bOverride_DynamicGlobalIlluminationMethod = SavedOverrideGI;
			ProxyPP.DynamicGlobalIlluminationMethod = SavedGI;
			ProxyPP.bOverride_ReflectionMethod = SavedOverrideReflections;
			ProxyPP.ReflectionMethod = SavedReflections;
			ProxyPP.bOverride_bMegaLights = SavedOverrideMegaLights;
			ProxyPP.bMegaLights = SavedMegaLights;
			ProxyPP.bOverride_AutoExposureMethod = SavedOverrideMethod;
			ProxyPP.AutoExposureMethod = SavedMethod;
			ProxyPP.bOverride_AutoExposureMinBrightness = SavedOverrideMinBrightness;
			ProxyPP.AutoExposureMinBrightness = SavedMinBrightness;
			ProxyPP.bOverride_AutoExposureMaxBrightness = SavedOverrideMaxBrightness;
			ProxyPP.AutoExposureMaxBrightness = SavedMaxBrightness;
			ProxyPP.bOverride_AutoExposureBias = SavedOverrideBias;
			ProxyPP.AutoExposureBias = SavedBias;
			ShowFlags = PrevShowFlags;
		}
	}

	if (bSingleTileFastPath)
	{
		Sink.Command([this, SingleActiveTile]()
		{
			UpdateSharedExposure(true, SingleActiveTile);
		});
	}

	if (!bSingleTileFastPath)
	{
		// Merge pass: a single full-screen Canvas draw that samples the proxy's tonemapped
		// TextureTarget (via MergeMID's "ColorRT" parameter) and SharedAuxTextureTarget through
		// the merge material and writes to SharedFinalTextureTarget.
		Sink.Command([this]()
		{
		if (UMaterialInstanceDynamic* MergeMaterialInstance = GetOrCreateStitchMergeMID())
		{
			UCanvas* Canvas = nullptr;
			FVector2D CanvasSize(0.0, 0.0);
			FDrawToRenderTargetContext Ctx;
			UKismetRenderingLibrary::BeginDrawCanvasToRenderTarget(this, SharedFinalTextureTarget, Canvas, CanvasSize, Ctx);

			FCanvasTileItem Item(
				FVector2D::ZeroVector,
				MergeMaterialInstance->GetRenderProxy(),
				FVector2D(SizeXY.X, SizeXY.Y),
				FVector2D(0.0, 0.0),
				FVector2D(1.0, 1.0));
			Item.BlendMode = SE_BLEND_Opaque;
			Canvas->DrawItem(Item);

			UKismetRenderingLibrary::EndDrawCanvasToRenderTarget(this, Ctx);
		}
		});
	}

	// Staging copy + fence: lands behind the Canvas stitch in the render-thread FIFO.
	if (NewRead)
	{
		Sink.Command([NewRead, SharedRTResource]()
		{
			FTextureRead::EnqueueStagingCopy(NewRead, SharedRTResource);
		});
	}
	if (SplitRead)
	{
		Sink.Command([SplitRead, SharedRTResource]()
		{
			FTempoCameraSplitRead::EnqueueSplit(SplitRead.ToSharedRef(), SharedRTResource);
		});
	}
	if (!EncodedImageRequests.IsEmpty())
	{
		FTempoCameraEncodedImages::FCapture Capture;
		Capture.Size = SizeXY;
		// Incremented above.
		Capture.Header.SequenceId = SequenceId - 1;
		Capture.Header.CaptureTime = GetWorld()->GetTimeSeconds();
		Capture.Header.TransmissionTime = Capture.Header.CaptureTime;
		Capture.Header.OwnerName = GetOwnerName();
		Capture.Header.SensorName = GetSensorName();
		Capture.Header.SensorTransform = GetComponentTransform();
		Capture.bHasDepth = bDepthEnabled;
		Capture.MinDepth = MinDepth;
		Capture.MaxDepth = MaxDepth;
		Sink.Command([EncodedImages = EncodedImages, SharedRTResource, Capture, Requests = MoveTemp(EncodedImageRequests)]() mutable
		{
			EncodedImages->Enqueue(SharedRTResource, Capture, MoveTemp(Requests));
		});
	}

	// Hand the capture to the video encoder, with the request waiting for it (see FVideoCapture). Queued
	// behind the RT draws above, so by the time it runs SharedFinalTextureTarget holds this capture, and
	// OnRenderCompleted, also on the render thread, encodes that one.
	// A capture without color has nothing to encode.
	FVideoCapture VideoCapture;
	if (P.bColorNeeded)
	{
		VideoCapture.bUnencoded = true;
		VideoCapture.SequenceId = SequenceId - 1;
		VideoCapture.CaptureTime = GetWorld()->GetTimeSeconds();
		FScopeLock VideoStateLock(&VideoStateMutex);
		VideoCapture.TakeSettings(PendingVideoRequests);
	}
	Sink.Command([this, VideoCapture = MoveTemp(VideoCapture)]()
	{
		ENQUEUE_RENDER_COMMAND(TempoCameraPublishVideoCapture)(
			[this, VideoCapture](FRHICommandListImmediate&)
			{
				CapturedVideo = VideoCapture;
			});
	});

	if (QueuedRead)
	{
		TextureReadQueue.Enqueue(QueuedRead);
	}
}

// ------------------------------------------------------------------------------------
// Tile Management
// ------------------------------------------------------------------------------------

void UTempoCamera::ValidateFOV() const
{
	for (const FTempoFOVProblem& Problem : FindFOVProblems(LensParameters, SizeXY, FOVAngle))
	{
		UE_LOG(LogTempoSensors, Error, TEXT("%s"), *Problem.Message);
		if (GEngine)
		{
			const uint64 Key = (static_cast<uint64>(GetUniqueID()) << 8) | static_cast<uint64>(Problem.Key);
			GEngine->AddOnScreenDebugMessage(static_cast<int32>(Key), 5.0f, FColor::Red, Problem.Message);
		}
	}
}

void UTempoCamera::AllocateTileViewState(FTempoCameraTile& Tile)
{
	if (Tile.ViewState.GetReference() == nullptr)
	{
		UWorld* World = GetWorld();
		if (World && World->Scene)
		{
			Tile.ViewState.Allocate(World->Scene->GetFeatureLevel());
		}
	}
}

void UTempoCamera::AddReferencedObjects(UObject* InThis, FReferenceCollector& Collector)
{
	UTempoCamera* This = CastChecked<UTempoCamera>(InThis);
	for (FTempoCameraTile& Tile : This->Tiles)
	{
		if (FSceneViewStateInterface* Ref = Tile.ViewState.GetReference())
		{
			Ref->AddReferencedObjects(Collector);
		}
	}
	Super::AddReferencedObjects(InThis, Collector);
}

void UTempoCamera::RetireDistortionMap(UTexture2D* DistortionMap)
{
	if (DistortionMap)
	{
		RetainedDistortionMaps.AddUnique(DistortionMap);
		const int32 MaxSize = GetDefault<UTempoSensorsSettings>()->GetMaxRenderBufferSize();
		while (RetainedDistortionMaps.Num() > MaxSize)
		{
			RetainedDistortionMaps.RemoveAt(0);
		}
	}
}

void UTempoCamera::DeactivateTile(FTempoCameraTile& Tile)
{
	Tile.bActive = false;
	Tile.LastCaptureWorldTime = -1.0;
	if (MotionVectorRewarpExtension)
	{
		MotionVectorRewarpExtension->RemoveViewState(Tile.ViewState.GetReference());
	}
	Tile.ViewState.Destroy();
	// Retire the PPM + distortion map instead of nulling: render commands from prior captures
	// may still reference them, and dropping the only UPROPERTY reference lets GC flag them
	// as "about to be deleted" mid-render (FMaterialRenderProxy::CacheUniformExpressions asserts).
	RetirePPM(Tile.PostProcessMaterialInstance);
	RetireDistortionMap(Tile.DistortionMap);
	Tile.PostProcessMaterialInstance = nullptr;
	Tile.DistortionMap = nullptr;
	Tile.PostProcessSettings = FPostProcessSettings();
	Tile.bCameraCut = false;
}

void UTempoCamera::InitTileDistortionMap(FTempoCameraTile& Tile, ETempoTileFrustumFit FrustumFit)
{
	if (Tile.TileOutputSizeXY.X <= 0 || Tile.TileOutputSizeXY.Y <= 0)
	{
		return;
	}

	TUniquePtr<FLensModel> Model = CreateLensModel(
		LensParameters,
		Tile.RelativeRotation.Yaw,
		Tile.RelativeRotation.Pitch,
		Tile.AxisShiftXRd,
		Tile.AxisShiftYRd);

	// The principal point enters the single-capture (non-tiled) radial models here, via the
	// distortion map's optical center and the asymmetric render frustum. The fisheye models realize
	// it differently — through the per-tile aim and axis-shift geometry computed in SyncTiles — so
	// their per-tile distortion map stays centered on the tile (centered principal point here).
	const FVector2D PrincipalPoint = LensParameters.IsSingleCapture() ? LensParameters.GetClampedPrincipalPoint() : FVector2D::ZeroVector;

	FDistortionRenderConfig Config = Model->ComputeRenderConfig(Tile.TileOutputSizeXY, Tile.OutputFocalLength, PrincipalPoint);
	FitTileFrustum(*Model, Tile.TileOutputSizeXY, FrustumFit, Config);

	Tile.FOVAngle = Config.RenderFOVAngle;
	Tile.SizeXY = Config.RenderSizeXY;
	Tile.TanLeft = Config.TanLeft;
	Tile.TanRight = Config.TanRight;
	Tile.TanTop = Config.TanTop;
	Tile.TanBottom = Config.TanBottom;
	Tile.FitRotation = Config.GetRenderRotationUE();
	Tile.Skew = Config.Skew;

	// CreateOrResizeDistortionMapTexture overwrites Tile.DistortionMap — retire the previous one
	// first so in-flight render commands don't see it marked-for-GC.
	RetireDistortionMap(Tile.DistortionMap);
	Tile.DistortionMap = nullptr;
	UTempoSceneCaptureComponent2D::CreateOrResizeDistortionMapTexture(Tile.DistortionMap, Tile.TileOutputSizeXY);
	UTempoSceneCaptureComponent2D::FillDistortionMap(Tile.DistortionMap, *Model, Tile.TileOutputSizeXY, Config, PrincipalPoint);
	UTempoSceneCaptureComponent2D::ApplyDistortionMapToMaterial(Tile.PostProcessMaterialInstance, Tile.DistortionMap);

	LogTileSamplingDensity(Tile, *Model, Config, PrincipalPoint);

	ApplyTileMaterialParams(Tile);
}

void UTempoCamera::LogTileSamplingDensity(const FTempoCameraTile& Tile, const FLensModel& Model, const FDistortionRenderConfig& Config, const FVector2D& PrincipalPoint) const
{
	const FIntPoint CoveredOrigin = Tile.CoveredOutputOffset;

	const FVector2D ImageCenter = OpticalCenterPixels(SizeXY, LensParameters.GetClampedPrincipalPoint());
	const FVector2D ImageCenterInTile(
		FMath::Clamp(ImageCenter.X - CoveredOrigin.X, 0.5, Tile.TileOutputSizeXY.X - 0.5),
		FMath::Clamp(ImageCenter.Y - CoveredOrigin.Y, 0.5, Tile.TileOutputSizeXY.Y - 0.5));

	const FTileSamplingDensity Density = MeasureTileSamplingDensity(Model, Config, Tile.TileOutputSizeXY, PrincipalPoint, ImageCenterInTile);
	const FVector2D MaxPixel = Density.MaxRequiredKPixel + FVector2D(CoveredOrigin);

	UE_LOG(LogTempoSensors, Verbose, TEXT("Sampling density owner: %s camera: %s tile: %d output: %dx%d (%.1fx%.1f deg render FOV, skew %.3f) UpsamplingFactor: %.2f. ")
		TEXT("UpsamplingFactor needed: p%.0f %.2f, max %.2f at image pixel (%.0f, %.0f), image center %.2f, least demanding pixel %.2f. ")
		TEXT("Oversampling at 1x: p%.0f %.2f, max %.2f"),
		*GetOwnerName(), *GetSensorName(), static_cast<int32>(&Tile - Tiles), Tile.TileOutputSizeXY.X, Tile.TileOutputSizeXY.Y,
		FMath::RadiansToDegrees(FMath::Atan(Config.TanRight) - FMath::Atan(Config.TanLeft)),
		FMath::RadiansToDegrees(FMath::Atan(Config.TanBottom) - FMath::Atan(Config.TanTop)),
		Config.Skew, UpsamplingFactor, SamplingDensityPercentile * 100.0, Density.PercentileRequiredK, Density.MaxRequiredK, MaxPixel.X, MaxPixel.Y,
		Density.ImageCenterRequiredK, Density.MinRequiredK, SamplingDensityPercentile * 100.0, Density.PercentileOversample, Density.MaxOversample);
}

// Push the tile's tan-bounds onto the distortion PPM. The depth path uses these to recover the
// view-space ray direction at the resampled UV (tan_x = lerp(TanLeft,TanRight,U_render), etc.)
// and convert SceneDepth to radial distance when UseRadialDistance is set.
//
// Every caller that can hand the tile a *new* MID must call this afterwards. SetTileDepthEnabled
// recreates the MID whenever the parent material changes, which is exactly what a depth toggle
// does, and a fresh MID starts from the material's placeholder defaults (a symmetric +/-1
// frustum) rather than the tile's real, possibly off-axis bounds.
void UTempoCamera::ApplyTileMaterialParams(FTempoCameraTile& Tile)
{
	if (!Tile.PostProcessMaterialInstance)
	{
		return;
	}

	Tile.PostProcessMaterialInstance->SetScalarParameterValue(TEXT("TanLeft"), Tile.TanLeft);
	Tile.PostProcessMaterialInstance->SetScalarParameterValue(TEXT("TanRight"), Tile.TanRight);
	Tile.PostProcessMaterialInstance->SetScalarParameterValue(TEXT("TanTop"), Tile.TanTop);
	Tile.PostProcessMaterialInstance->SetScalarParameterValue(TEXT("TanBottom"), Tile.TanBottom);
	Tile.PostProcessMaterialInstance->SetScalarParameterValue(TEXT("TanSkew"), Tile.Skew);
	Tile.PostProcessMaterialInstance->SetScalarParameterValue(TEXT("FilterType"), static_cast<float>(GetEffectiveTextureFilterType()));
}

void UTempoCamera::RebuildResolveMaps()
{
	if (!OutputResolveMap || !OutputResolveWeight)
	{
		return;
	}
	if (SizeXY.X <= 0 || SizeXY.Y <= 0 || AtlasSize.X <= 0 || AtlasSize.Y <= 0)
	{
		return;
	}

	// Snapshot active tile geometry into a flat array. The runtime loop benefits from fast
	// iteration over a contiguous container; we hit this 4-tile array up to (4 owner tests +
	// 4 neighbor probes) * SizeXY.X * SizeXY.Y times in the worst case.
	struct FTileGeom
	{
		FIntRect Owned;        // tile's slice of equidistant-output space (centerline pick)
		FIntRect Covered;      // owned + feather margins on shared edges; equals atlas tile rect (translated to output coords)
		FIntPoint AtlasOffset; // tile's offset within the atlas
	};
	TArray<FTileGeom, TInlineAllocator<4>> ActiveTiles;
	const int32 F = FMath::Max(0, FeatherPixels);
	for (const FTempoCameraTile& Tile : Tiles)
	{
		if (!Tile.bActive)
		{
			continue;
		}
		FTileGeom Geom;
		Geom.Owned = FIntRect(Tile.OwnedOutputOffset, Tile.OwnedOutputOffset + Tile.OwnedOutputSize);
		// A tile has feather margin only on edges where it has a neighbor — i.e., where its owned
		// rect doesn't touch the equidistant-output boundary. Tiles at the image edge keep their
		// flush-with-the-edge ownership (and no neighbor across that edge).
		const int32 LeftMargin = (Geom.Owned.Min.X > 0) ? F : 0;
		const int32 TopMargin = (Geom.Owned.Min.Y > 0) ? F : 0;
		const int32 RightMargin = (Geom.Owned.Max.X < SizeXY.X) ? F : 0;
		const int32 BottomMargin = (Geom.Owned.Max.Y < SizeXY.Y) ? F : 0;
		Geom.Covered.Min = Geom.Owned.Min - FIntPoint(LeftMargin, TopMargin);
		Geom.Covered.Max = Geom.Owned.Max + FIntPoint(RightMargin, BottomMargin);
		Geom.AtlasOffset = Tile.TileDestOffset;
		ActiveTiles.Add(Geom);
	}
	if (ActiveTiles.IsEmpty())
	{
		return;
	}

	FTexture2DMipMap& MipMap = OutputResolveMap->GetPlatformData()->Mips[0];
	FTexture2DMipMap& MipWeight = OutputResolveWeight->GetPlatformData()->Mips[0];
	float* MapData = static_cast<float*>(MipMap.BulkData.Lock(LOCK_READ_WRITE));
	uint16* WeightData = static_cast<uint16*>(MipWeight.BulkData.Lock(LOCK_READ_WRITE));
	if (!MapData || !WeightData)
	{
		MipMap.BulkData.Unlock();
		MipWeight.BulkData.Unlock();
		return;
	}

	const float AtlasW = static_cast<float>(AtlasSize.X);
	const float AtlasH = static_cast<float>(AtlasSize.Y);

	// Each row is independent. ParallelFor across rows keeps the per-pixel work tight (no thread
	// spawn per pixel) while letting reconfigures of large images stay cheap.
	ParallelFor(SizeXY.Y, [&](int32 Y)
	{
		float* MapRow = &MapData[Y * SizeXY.X * 4];
		uint16* WeightRow = &WeightData[Y * SizeXY.X];
		for (int32 X = 0; X < SizeXY.X; ++X)
		{
			// 1) Owning tile by centerline pick: the unique active tile whose owned rect contains P.
			const FTileGeom* Owner = nullptr;
			for (const FTileGeom& T : ActiveTiles)
			{
				if (X >= T.Owned.Min.X && X < T.Owned.Max.X && Y >= T.Owned.Min.Y && Y < T.Owned.Max.Y)
				{
					Owner = &T;
					break;
				}
			}

			float UV_A_X = 0.0f, UV_A_Y = 0.0f;
			float UV_B_X = 0.0f, UV_B_Y = 0.0f;
			float Weight = 1.0f;

			if (Owner)
			{
				// 2) UV_A: the owner's atlas pixel for P. (Atlas tile rect translates output coords
				//    by AtlasOffset - Covered.Min.)
				const float AtlasPixA_X = static_cast<float>(Owner->AtlasOffset.X + (X - Owner->Covered.Min.X)) + 0.5f;
				const float AtlasPixA_Y = static_cast<float>(Owner->AtlasOffset.Y + (Y - Owner->Covered.Min.Y)) + 0.5f;
				UV_A_X = AtlasPixA_X / AtlasW;
				UV_A_Y = AtlasPixA_Y / AtlasH;

				// 3) Nearest seam neighbor for the secondary (B) tap. Skipped entirely when F=0, in
				//    which case the resolve map degrades to (UV_A == UV_B, Weight=1) and the stitch
				//    is a 1:1 atlas copy.
				if (F > 0)
				{
					int32 BestDistance = INT32_MAX;
					const FTileGeom* Neighbor = nullptr;

					// Probe just outside each owned-rect edge to find the neighbor across it. We
					// only test edges that face into the image (an edge flush with the output
					// boundary has no neighbor; its distance is irrelevant).
					auto ProbeEdge = [&](int32 Dist, int32 ProbeX, int32 ProbeY, bool bEdgeHasNeighbor)
					{
						if (!bEdgeHasNeighbor || Dist < 0 || Dist >= F)
						{
							return;
						}
						for (const FTileGeom& T : ActiveTiles)
						{
							if (&T == Owner)
							{
								continue;
							}
							if (ProbeX >= T.Owned.Min.X && ProbeX < T.Owned.Max.X
								&& ProbeY >= T.Owned.Min.Y && ProbeY < T.Owned.Max.Y)
							{
								if (Dist < BestDistance)
								{
									BestDistance = Dist;
									Neighbor = &T;
								}
								break;
							}
						}
					};

					ProbeEdge(X - Owner->Owned.Min.X,         Owner->Owned.Min.X - 1, Y, Owner->Owned.Min.X > 0);
					ProbeEdge(Owner->Owned.Max.X - 1 - X,     Owner->Owned.Max.X,     Y, Owner->Owned.Max.X < SizeXY.X);
					ProbeEdge(Y - Owner->Owned.Min.Y,         X, Owner->Owned.Min.Y - 1, Owner->Owned.Min.Y > 0);
					ProbeEdge(Owner->Owned.Max.Y - 1 - Y,     X, Owner->Owned.Max.Y,     Owner->Owned.Max.Y < SizeXY.Y);

					if (Neighbor)
					{
						const float AtlasPixB_X = static_cast<float>(Neighbor->AtlasOffset.X + (X - Neighbor->Covered.Min.X)) + 0.5f;
						const float AtlasPixB_Y = static_cast<float>(Neighbor->AtlasOffset.Y + (Y - Neighbor->Covered.Min.Y)) + 0.5f;
						UV_B_X = AtlasPixB_X / AtlasW;
						UV_B_Y = AtlasPixB_Y / AtlasH;
						// Weight = 0.5 at the seam centerline (BestDistance=0), ramping linearly to
						// 1.0 at the inner edge of the feather band (BestDistance=F-1, treated as F).
						const float DistF = static_cast<float>(BestDistance);
						const float FF = static_cast<float>(F);
						Weight = FMath::Clamp(0.5f + 0.5f * DistF / FF, 0.5f, 1.0f);
					}
					else
					{
						UV_B_X = UV_A_X;
						UV_B_Y = UV_A_Y;
						Weight = 1.0f;
					}
				}
				else
				{
					UV_B_X = UV_A_X;
					UV_B_Y = UV_A_Y;
					Weight = 1.0f;
				}
			}

			MapRow[X * 4 + 0] = UV_A_X;
			MapRow[X * 4 + 1] = UV_A_Y;
			MapRow[X * 4 + 2] = UV_B_X;
			MapRow[X * 4 + 3] = UV_B_Y;
			WeightRow[X] = FFloat16(Weight).Encoded;
		}
	});

	MipMap.BulkData.Unlock();
	MipWeight.BulkData.Unlock();
	OutputResolveMap->UpdateResource();
	OutputResolveWeight->UpdateResource();
}

UMaterialInterface* UTempoCamera::GetTileMaterial(bool bTileDepthEnabled) const
{
	const UTempoSensorsSettings* Settings = GetDefault<UTempoSensorsSettings>();
	if (!IsSingleTileFastPath())
	{
		// With or without depth: this is the one that replaces the tonemapper. The others run after it, and
		// in the HDR atlas it changes the color before the proxy capture tonemaps the stitched image.
		return Settings->GetCameraPostProcessMaterialWithDepth();
	}
	return bTileDepthEnabled ? Settings->GetCameraPostProcessMaterialWithDepthDirect() : Settings->GetCameraPostProcessMaterialNoDepth();
}

void UTempoCamera::SetTileDepthEnabled(FTempoCameraTile& Tile, bool bTileDepthEnabled)
{
	const UTempoSensorsSettings* TempoSensorsSettings = GetDefault<UTempoSensorsSettings>();
	check(TempoSensorsSettings);

	UMaterialInterface* TargetMat = GetTileMaterial(bTileDepthEnabled);
	if (!TargetMat)
	{
		UE_LOG(LogTempoSensors, Error, TEXT("The camera's post process material %s depth is not set in TempoSensors settings"), bTileDepthEnabled || !IsSingleTileFastPath() ? TEXT("with") : TEXT("without"));
		return;
	}

	// Reuse the existing MID iff its parent matches — avoids creating garbage when nothing
	// material-identity-wise has changed. If the parent differs (depth toggle), retire the old MID
	// into a retention list so it isn't GC'd while render commands still reference it.
	if (!Tile.PostProcessMaterialInstance || Tile.PostProcessMaterialInstance->Parent != TargetMat)
	{
		RetirePPM(Tile.PostProcessMaterialInstance);
		Tile.PostProcessMaterialInstance = UMaterialInstanceDynamic::Create(TargetMat, this);
		UTempoSceneCaptureComponent2D::ApplyDistortionMapToMaterial(Tile.PostProcessMaterialInstance, Tile.DistortionMap);
	}

	// The multi-tile path's material packs depth whether or not anything reads it.
	if (bTileDepthEnabled || !IsSingleTileFastPath())
	{
		Tile.MinDepth = GEngine->NearClipPlane;
		Tile.MaxDepth = TempoSensorsSettings->GetMaxCameraDepth();
		Tile.PostProcessMaterialInstance->SetScalarParameterValue(TEXT("MinDepth"), Tile.MinDepth);
		Tile.PostProcessMaterialInstance->SetScalarParameterValue(TEXT("MaxDepth"), Tile.MaxDepth);

		// F-Theta (BrownConrady, Rational): single-tile, tile axis = camera axis, so SceneDepth is
		// already depth along the camera axis — the historical contract. Equidistant family
		// (KannalaBrandt, DoubleSphere): emit Euclidean distance from the camera
		// origin instead. Radial distance is invariant under per-tile rotation about the shared
		// origin, which also removes the depth discontinuity at tile seams.
		const bool bRadial = LensParameters.IsFisheye();
		Tile.PostProcessMaterialInstance->SetScalarParameterValue(TEXT("UseRadialDistance"), bRadial ? 1.0f : 0.0f);
	}

	ApplyLabelOverrideParameters(Tile.PostProcessMaterialInstance);

	Tile.PostProcessMaterialInstance->EnsureIsComplete();
}

void UTempoCamera::ApplyLabelOverridesToTiles()
{
	for (FTempoCameraTile& Tile : Tiles)
	{
		if (Tile.bActive)
		{
			ApplyLabelOverrideParameters(Tile.PostProcessMaterialInstance);
		}
	}
}

void UTempoCamera::ApplyTilePostProcess(FTempoCameraTile& Tile)
{
	Tile.PostProcessSettings = PostProcessSettings;

	// Tiles must not do any per-tile exposure adaptation — divergent per-tile ViewStates would
	// produce mismatched brightness across the stitched image. Every tile gets the same manual
	// exposure from the shared controller; tonemap runs once on the proxy.
	ApplyTileExposureSettings(Tile);

	// Rebuild blendables from the owner's user-authored list, filter out ProxyTonemapMID (it reads
	// the post-stitch HDR target, and applying it inside a tile would feed last-frame's stitched
	// equidistant output back into the tile's scene color), then append the distortion PPM.
	Tile.PostProcessSettings.WeightedBlendables.Array.RemoveAll([this](const FWeightedBlendable& WB)
	{
		return WB.Object != nullptr && WB.Object == ProxyTonemapMID;
	});
	if (Tile.PostProcessMaterialInstance)
	{
		Tile.PostProcessSettings.WeightedBlendables.Array.Add(FWeightedBlendable(1.0, Tile.PostProcessMaterialInstance));
	}
}

void UTempoCamera::ApplyTileExposureSettings(FTempoCameraTile& Tile) const
{
	FPostProcessSettings& PP = Tile.PostProcessSettings;

	// Manual exposure at the shared bias. With the physical camera off the white point sits at
	// EV100 0, so the tile's exposure — and its PreExposure — is 2^SharedExposureBias / LuminanceMax,
	// identical for every tile.
	PP.bOverride_AutoExposureMethod = true;
	PP.AutoExposureMethod = AEM_Manual;
	PP.bOverride_AutoExposureBias = true;
	PP.AutoExposureBias = SharedExposureBias;

	// The controller reproduces histogram auto exposure, in which the physical camera settings play
	// no part. Left on, manual mode's physical camera would fold ISO, aperture and shutter into the
	// tiles on top of it.
	PP.bOverride_AutoExposureApplyPhysicalCameraExposure = true;
	PP.AutoExposureApplyPhysicalCameraExposure = false;

	// A bias curve keyed on a tile's own, unmetered luminance would add an arbitrary compensation.
	// The controller evaluates the camera's curve against the metered scene instead.
	PP.bOverride_AutoExposureBiasCurve = false;
	PP.AutoExposureBiasCurve = nullptr;
}

void UTempoCamera::UpdateSharedExposure(bool bSingleTileFastPath, FTempoCameraTile* SingleActiveTile)
{
	const UWorld* World = GetWorld();
	if (!World)
	{
		return;
	}

	// A tile at bias B renders at a manual exposure of 2^B / LuminanceMax (ApplyTileExposureSettings).
	const float LuminanceMax = GetLuminanceMax();
	const auto TileExposureFromBias = [LuminanceMax](float Bias)
	{
		return FMath::Exp2(Bias) / LuminanceMax;
	};
	const auto BiasFromTileExposure = [LuminanceMax](float Exposure)
	{
		return FMath::Clamp(FMath::Log2(FMath::Max(Exposure * LuminanceMax, UE_SMALL_NUMBER)), -MaxSharedExposureBias, MaxSharedExposureBias);
	};

	const FTempoAutoExposureSettings AE = ResolveAutoExposureSettings(World, GetComponentLocation(), PostProcessSettings, PostProcessBlendWeight);

	if (bSingleTileFastPath)
	{
		// The tile runs the engine's histogram auto exposure itself. Mirror its result into the
		// controller so a switch into the multi-tile path continues from the same exposure.
		FSceneViewStateInterface* TileViewState = SingleActiveTile ? SingleActiveTile->ViewState.GetReference() : nullptr;
		const float TileExposure = TileViewState ? TileViewState->GetLastEyeAdaptationExposure() : 0.0f;
		if (TileExposure > 0.0f)
		{
			SmoothedSceneLuminance = FMath::Exp2(AE.Bias) / TileExposure;
			SharedExposureBias = BiasFromTileExposure(TileExposure);
			LastSharedExposureUpdateTime = World->GetTimeSeconds();
			// The meter's readings of multi-tile captures before this predate the seed.
			ExposureMeterSeedCaptureId = ExposureMeterCaptureId;
			bHasValidSharedExposure = true;
		}
		return;
	}

	if (!ExposureMeter.IsValid())
	{
		return;
	}

	// Every reading through the capture before the newest one metered, so a capture is exposed from
	// the readings of the captures two and more before it (the first two take the bias the controller
	// starts at); taking whatever happened to be read back made the exposure depend on GPU timing.
	// The newest reading, the previous capture's, is not waited for: it is metered behind that
	// capture's render. This can still wait for the render thread to meter the previous capture, which
	// reads back the one before it.
	TArray<FTempoCameraExposureMeter::FMeasurement> Measurements;
	ExposureMeter->ConsumeThrough(ExposureMeterCaptureId - 1, ExposureMeterCaptureId, Measurements);

	// GetEyeAdaptationParameters + EyeAdaptationCommon: clamp the metered luminance to the configured
	// range, adapt toward it, and expose so that it lands on middle grey times the compensation.
	constexpr float MiddleGrey = 0.18f;
	const float MaxWhitePointLuminance = BrightnessToLuminance(AE.MaxBrightness, LuminanceMax);
	const float MinWhitePointLuminance = FMath::Min(BrightnessToLuminance(AE.MinBrightness, LuminanceMax), MaxWhitePointLuminance);

	// Each measurement is divided by the exposure its own image was rendered with, and they are taken
	// in capture order, adapting over the sim time between their captures; none is ever divided by
	// another's exposure.
	float SceneLuminance = -1.0f;
	float MeteredLuminance = -1.0f;
	for (const FTempoCameraExposureMeter::FMeasurement& Measurement : Measurements)
	{
		if (Measurement.CaptureId <= ExposureMeterSeedCaptureId)
		{
			continue;
		}

		// The meter measured the stitched image, which already carries the bias its tiles rendered
		// with. Undo that to recover the scene luminance the engine's rules are written against.
		SceneLuminance = Measurement.MeasuredLuminance / TileExposureFromBias(Measurement.AppliedBias);
		MeteredLuminance = Measurement.MeasuredLuminance;
		const float TargetLuminance = FMath::Clamp(SceneLuminance, MinWhitePointLuminance * MiddleGrey, MaxWhitePointLuminance * MiddleGrey) / MiddleGrey;

		// The engine snaps to the target on a camera cut, with an empty range, or with invalid speeds.
		const bool bSnapToTarget = !bHasValidSharedExposure
			|| LastSharedExposureUpdateTime < 0.0
			|| !(AE.MinBrightness < AE.MaxBrightness)
			|| AE.SpeedUp < 0.0f
			|| AE.SpeedDown < 0.0f;
		if (bSnapToTarget)
		{
			SmoothedSceneLuminance = TargetLuminance;
		}
		else
		{
			const float DeltaTime = static_cast<float>(Measurement.CaptureTime - LastSharedExposureUpdateTime);
			SmoothedSceneLuminance = ComputeEyeAdaptation(FMath::Max(SmoothedSceneLuminance, UE_SMALL_NUMBER), TargetLuminance, DeltaTime, AE.SpeedUp, AE.SpeedDown);
		}
		SmoothedSceneLuminance = FMath::Clamp(SmoothedSceneLuminance, MinWhitePointLuminance, MaxWhitePointLuminance);
		LastSharedExposureUpdateTime = Measurement.CaptureTime;
		bHasValidSharedExposure = true;

		if (CVarLogExposureMeter.GetValueOnGameThread() != 0)
		{
			UE_LOG(LogTempoSensors, Display,
				TEXT("Exposure meter %s: capture %lld read back by capture %lld (+%lld), consumed at capture %lld (+%lld); rendered at bias %.3f, measured %.5f, scene %.5f."),
				*GetSensorName(), Measurement.CaptureId, Measurement.ReadAtCaptureId, Measurement.ReadAtCaptureId - Measurement.CaptureId,
				ExposureMeterCaptureId, ExposureMeterCaptureId - Measurement.CaptureId,
				Measurement.AppliedBias, Measurement.MeasuredLuminance, SceneLuminance);
		}
	}
	if (SceneLuminance <= 0.0f)
	{
		// Nothing new read back yet: keep the current bias.
		return;
	}

	// GetAutoExposureCompensationFromCurve: the bias curve is keyed on the metered scene's EV100
	// (the unsmoothed average luminance, remapped from middle grey to white) and applied without
	// smoothing, so the exposure compensation responds immediately to what the scene is doing.
	const float CurveCompensation = GetExposureCompensationFromCurve(AE.BiasCurve, SceneLuminance, LuminanceMax);

	const float ExposureScale = FMath::Exp2(AE.Bias) * CurveCompensation / FMath::Max(SmoothedSceneLuminance, 0.0001f);

	// The proxy is pinned to an exposure of 1, but the engine still multiplies that by the bias curve,
	// keyed on the proxy's own histogram of the stitched image; a null override cannot clear a
	// volume's curve, since FSceneView::OverridePostProcessSettings ignores null curves. Model that
	// gain from the reading consumed above, whose meter histograms the same image with the same
	// percentiles and range (but without the view's meter mask, if it has one). That is the gain of
	// the capture that was metered, not of the capture this bias will render: the two differ while
	// the scene's luminance is changing, and the loop settles only for a curve shallower than 1 EV
	// per EV. The proxy's own exposure readback lags the same way but is not tied to a capture, so
	// which one it reflects depends on GPU timing. Only the curve is divided out: anything else that
	// moves the proxy off its pin is not. That includes r.ExposureOffset, which the engine adds to
	// every view's bias: it brightens the output once, as it does a single-tile camera's.
	const float ProxyGain = GetExposureCompensationFromCurve(AE.BiasCurve, MeteredLuminance, LuminanceMax);

	SharedExposureBias = BiasFromTileExposure(ExposureScale / ProxyGain);
}

void UTempoCamera::EnqueueExposureMeter()
{
	if (!SharedStitchHDRTextureTarget)
	{
		return;
	}
	const UWorld* World = GetWorld();
	if (!World)
	{
		return;
	}

	if (!ExposureMeter.IsValid())
	{
		ExposureMeter = MakeShared<FTempoCameraExposureMeter, ESPMode::ThreadSafe>();
	}

	// The proxy's own histogram parameters (GetEyeAdaptationParameters), as resolved for this camera.
	const FTempoAutoExposureSettings AE = ResolveAutoExposureSettings(World, GetComponentLocation(), PostProcessSettings, PostProcessBlendWeight);
	const float LuminanceMax = GetLuminanceMax();
	const bool bExtended = IsExtendedLuminanceRangeEnabled();

	FTempoCameraExposureMeter::FSettings Settings;
	Settings.HighFraction = FMath::Clamp(AE.HighPercent, 1.0f, 99.0f) * 0.01f;
	Settings.LowFraction = FMath::Min(FMath::Clamp(AE.LowPercent, 1.0f, 99.0f) * 0.01f, Settings.HighFraction);
	// EV100ToLog2: a brightness in EV100 is the log2 luminance above LuminanceMax.
	Settings.Histogram.HistogramLogMax = bExtended ? AE.HistogramLogMax + FMath::Log2(LuminanceMax) : AE.HistogramLogMax;
	Settings.Histogram.HistogramLogMin = bExtended ? AE.HistogramLogMin + FMath::Log2(LuminanceMax) : AE.HistogramLogMin;

	static const IConsoleVariable* BlackInfluenceCVar = IConsoleManager::Get().FindConsoleVariable(TEXT("r.EyeAdaptation.BlackHistogramBucketInfluence"));
	Settings.Histogram.BlackBucketInfluence = BlackInfluenceCVar ? BlackInfluenceCVar->GetFloat() : 0.0f;

	static const IConsoleVariable* LuminanceMethodCVar = IConsoleManager::Get().FindConsoleVariable(TEXT("r.AutoExposure.LuminanceMethod"));
	switch (LuminanceMethodCVar ? LuminanceMethodCVar->GetInt() : 0)
	{
	case 1:
		Settings.Histogram.LuminanceWeights = FVector3f(0.3f, 0.59f, 0.11f);
		break;
	case 2:
		Settings.Histogram.LuminanceWeights = FVector3f(UE::Color::FColorSpace::GetWorking().GetLuminanceFactors());
		break;
	default:
		Settings.Histogram.LuminanceWeights = FVector3f(1.0f / 3.0f);
		break;
	}

	ExposureMeter->Enqueue(SharedStitchHDRTextureTarget->GameThread_GetRenderTargetResource(), ++ExposureMeterCaptureId,
		SharedExposureBias, World->GetTimeSeconds(), Settings);
}

void UTempoCamera::ConfigureTile(FTempoCameraTile& Tile, double YawOffset, double PitchOffset, double FOutput, const FIntPoint& TileSizeXY, const FIntPoint& TileDestOffset, const FIntPoint& CoveredOffset, const FIntPoint& OwnedOffset, const FIntPoint& OwnedSize, double AxisShiftXRd, double AxisShiftYRd, ETempoTileFrustumFit FrustumFit, bool bActivate)
{
	if (!bActivate)
	{
		if (Tile.bActive)
		{
			DeactivateTile(Tile);
		}
		return;
	}

	Tile.RelativeRotation = FRotator(PitchOffset, YawOffset, 0.0);
	Tile.TileOutputSizeXY = TileSizeXY;
	Tile.TileDestOffset = TileDestOffset;
	Tile.CoveredOutputOffset = CoveredOffset;
	Tile.OwnedOutputOffset = OwnedOffset;
	Tile.OwnedOutputSize = OwnedSize;
	Tile.OutputFocalLength = FOutput;
	Tile.AxisShiftXRd = AxisShiftXRd;
	Tile.AxisShiftYRd = AxisShiftYRd;
	Tile.SizeXY = TileSizeXY;                 // InitTileDistortionMap will overwrite
	Tile.FOVAngle = 0.0f;                     // InitTileDistortionMap will overwrite

	AllocateTileViewState(Tile);
	SetTileDepthEnabled(Tile, bDepthEnabled);
	InitTileDistortionMap(Tile, FrustumFit);
	ApplyTilePostProcess(Tile);

	// First frame with fresh view state must force a camera cut so TAA doesn't sample uninitialized
	// history.
	Tile.bCameraCut = !Tile.bActive || Tile.bCameraCut;
	Tile.bActive = true;
}

void UTempoCamera::SyncTiles()
{
	ValidateFOV();

	FTempoCameraTile& TL = Tiles[0];
	FTempoCameraTile& TR = Tiles[1];
	FTempoCameraTile& BL = Tiles[2];
	FTempoCameraTile& BR = Tiles[3];

	auto Deactivate = [this](FTempoCameraTile& Tile)
	{
		ConfigureTile(Tile, 0, 0, 0, FIntPoint::ZeroValue, FIntPoint::ZeroValue, FIntPoint::ZeroValue, FIntPoint::ZeroValue, FIntPoint::ZeroValue, 0.0, 0.0, ETempoTileFrustumFit::Bounding, /*bActivate=*/ false);
	};

	// Build a "no-rotation" model used purely for full-image geometry queries (FOutput,
	// pixel-offset → yaw/pitch). The per-tile model used in InitTileDistortionMap is constructed
	// separately with the tile's actual rotation.
	TUniquePtr<FLensModel> Model = CreateLensModel(LensParameters, 0.0, 0.0);
	const double FOutput = Model->ComputeFOutputForFullImage(SizeXY, FOVAngle);

	if (LensParameters.IsSingleCapture())
	{
		// Single capture: use TL, deactivate others. No seams, no feather. Radial models are
		// symmetric around the optical axis — no re-aim shift.
		ConfigureTile(TL, 0.0, 0.0, FOutput, SizeXY, FIntPoint::ZeroValue, FIntPoint::ZeroValue, FIntPoint::ZeroValue, SizeXY, 0.0, 0.0, ETempoTileFrustumFit::Bounding, /*bActivate=*/ true);
		Deactivate(TR);
		Deactivate(BL);
		Deactivate(BR);
		AtlasSize = SizeXY;
	}
	else // Fisheye (Kannala-Brandt or Double Sphere) — multi-tile permitted
	{
		const double VerticalFOV = FOVAngle * static_cast<double>(SizeXY.Y) / static_cast<double>(SizeXY.X);
		const bool bSplitHorizontal = FOVAngle > MaxPerspectiveFOVPerCapture;
		const bool bSplitVertical = VerticalFOV > MaxPerspectiveFOVPerCapture;

		// Layouts come back row-major, which is the Tiles order for every split (a top/bottom split
		// fills TL and TR).
		const TArray<FFisheyeTileLayout> Layouts = ComputeFisheyeTileLayouts(*Model, FOutput, SizeXY,
			LensParameters.GetClampedPrincipalPoint(), FeatherPixels, bSplitHorizontal, bSplitVertical, AtlasSize);
		UE_LOG(LogTempoSensors, Verbose, TEXT("Tile layout owner: %s camera: %s tiles: %d atlas: %dx%d"),
			*GetOwnerName(), *GetSensorName(), Layouts.Num(), AtlasSize.X, AtlasSize.Y);
		const ETempoTileFrustumFit FrustumFit = GetTileFrustumFit(bOptimizeTileFrustums, Layouts.Num());
		for (int32 I = 0; I < UE_ARRAY_COUNT(Tiles); ++I)
		{
			if (!Layouts.IsValidIndex(I))
			{
				Deactivate(Tiles[I]);
				continue;
			}
			const FFisheyeTileLayout& Layout = Layouts[I];
			ConfigureTile(Tiles[I], Layout.Aim.YawDeg, Layout.Aim.PitchDeg, FOutput, Layout.CoveredSizeXY, Layout.AtlasOffset, Layout.CoveredOffset,
				Layout.OwnedOffset, Layout.OwnedSize, Layout.Aim.AxisShiftXRd, Layout.Aim.AxisShiftYRd, FrustumFit, /*bActivate=*/ true);
		}
	}

	// RebuildResolveMaps deliberately not called here. SyncTiles computes new AtlasSize / tile
	// geometry but does not resize OutputResolveMap / OutputResolveWeight — those are recreated
	// by InitRenderTarget. Both call sites (ReconfigureTilesNow, BeginPlay) follow SyncTiles with
	// InitRenderTarget, which calls RebuildResolveMaps on the freshly-sized textures. Filling the
	// stale OLD-size textures with NEW SizeXY iteration bounds would overrun their BulkData.
}

void UTempoCamera::SetDepthEnabled(bool bDepthEnabledIn)
{
	if (bDepthEnabled == bDepthEnabledIn)
	{
		return;
	}

	UE_LOG(LogTempoSensors, Display, TEXT("Setting owner: %s camera: %s depth enabled: %d"), *GetOwnerName(), *GetSensorName(), bDepthEnabledIn);

	bDepthEnabled = bDepthEnabledIn;
	ApplyDepthEnabled();
}

void UTempoCamera::ApplyTileDepthEnabled(FTempoCameraTile& Tile)
{
	SetTileDepthEnabled(Tile, bDepthEnabled);
	UTempoSceneCaptureComponent2D::ApplyDistortionMapToMaterial(Tile.PostProcessMaterialInstance, Tile.DistortionMap);
	// SetTileDepthEnabled swaps the parent material on a depth toggle and so builds a
	// fresh MID; re-push the tile's tan-bounds and filter type, which would otherwise sit
	// at the material's defaults and break radial-distance depth on off-axis tiles.
	ApplyTileMaterialParams(Tile);
	ApplyTilePostProcess(Tile);
}

void UTempoCamera::ApplyDepthEnabled()
{
	const UTempoSensorsSettings* TempoSensorsSettings = GetDefault<UTempoSensorsSettings>();
	check(TempoSensorsSettings);

	MinDepth = GEngine->NearClipPlane;
	MaxDepth = TempoSensorsSettings->GetMaxCameraDepth();

	// Swap the PPM material (with/without depth) on active tiles and re-apply post-process.
	for (FTempoCameraTile& Tile : Tiles)
	{
		if (Tile.bActive)
		{
			ApplyTileDepthEnabled(Tile);
		}
	}

	// Only SharedFinalTextureTarget and its staging textures are depth-dependent. Rebuilding
	// the inherited TextureTarget or the other shared RTs would invalidate the proxy capture's
	// persistent view state (TAA/AE history) and corrupt the tonemapped output.
	if (UTempoCoreUtils::IsGameWorld(this))
	{
		InitFinalRenderTargetAndStaging();
	}
}

#if WITH_EDITOR
void UTempoCamera::PostEditChangeProperty(FPropertyChangedEvent& PropertyChangedEvent)
{
	Super::PostEditChangeProperty(PropertyChangedEvent);

	const FName MemberPropertyName = (PropertyChangedEvent.MemberProperty != nullptr) ? PropertyChangedEvent.MemberProperty->GetFName() : NAME_None;
	if (MemberPropertyName == GET_MEMBER_NAME_CHECKED(USceneCaptureComponent2D, FOVAngle) ||
		MemberPropertyName == GET_MEMBER_NAME_CHECKED(UTempoCamera, LensParameters) ||
		MemberPropertyName == GET_MEMBER_NAME_CHECKED(UTempoCamera, SizeXY) ||
		MemberPropertyName == GET_MEMBER_NAME_CHECKED(UTempoCamera, FeatherPixels) ||
		MemberPropertyName == GET_MEMBER_NAME_CHECKED(UTempoCamera, UpsamplingFactor) ||
		MemberPropertyName == GET_MEMBER_NAME_CHECKED(UTempoCamera, bAutoTextureFilterType) ||
		MemberPropertyName == GET_MEMBER_NAME_CHECKED(UTempoCamera, TextureFilterType) ||
		MemberPropertyName == GET_MEMBER_NAME_CHECKED(USceneCaptureComponent2D, PostProcessSettings) ||
		MemberPropertyName == TEXT("ShowFlagSettings") ||
		MemberPropertyName == GET_MEMBER_NAME_CHECKED(USceneCaptureComponent, bUseRayTracingIfEnabled))
	{
		// Route through the same choke point as the runtime Tick path. In non-PIE editor no
		// captures are running, so this applies immediately. In PIE it is deferred until the
		// next safe window (TickComponent or end of SendMeasurements).
		bReconfigurePending = true;
		TryApplyPendingReconfigure();
	}
}
#endif
