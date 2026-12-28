// Copyright Tempo Simulation, LLC. All Rights Reserved

#include "TempoCarlaConversions.h"

#include "TempoMeasurements.h"

#include "Async/ParallelFor.h"
#include "Math/RandomStream.h"

namespace TempoCarlaBridge
{
	namespace
	{
		// Beams often lie exactly where one sweep ends and the next starts. Moving the boundary by this
		// many degrees keeps rounding from putting such a beam in both sweeps, or in neither.
		constexpr double SweepBoundaryTolerance = 1e-3;

		double PositiveMod(double Value, double Modulus)
		{
			const double Result = FMath::Fmod(Value, Modulus);
			return Result < 0.0 ? Result + Modulus : Result;
		}

		// Box-Muller. FRandomStream has no normal distribution.
		float GetNormal(FRandomStream& Random)
		{
			const float Radius = FMath::Sqrt(-2.0f * FMath::Loge(FMath::Max(1.0f - Random.GetFraction(), UE_SMALL_NUMBER)));
			return Radius * FMath::Cos(2.0f * UE_PI * Random.GetFraction());
		}
	}

	FColor EncodeDepth(float DepthMeters)
	{
		// Doubles: a float has just enough bits for the largest code, and none to round it with.
		const double Fraction = FMath::Clamp(static_cast<double>(DepthMeters) / MaxCarlaDepth, 0.0, 1.0);
		const uint32 Code = static_cast<uint32>(Fraction * 16777215.0 + 0.5);
		return FColor(Code & 0xFF, (Code >> 8) & 0xFF, (Code >> 16) & 0xFF, 255);
	}

	void EncodeDepthImage(const float* DepthsMeters, int32 Width, int32 Height, TArray<FColor>& PixelsOut)
	{
		PixelsOut.SetNumUninitialized(Width * Height);
		FColor* const Pixels = PixelsOut.GetData();
		ParallelFor(Height, [=](int32 Row)
		{
			for (int32 Index = Row * Width; Index < (Row + 1) * Width; ++Index)
			{
				Pixels[Index] = EncodeDepth(DepthsMeters[Index]);
			}
		});
	}
	void EncodeLabelImage(const uint8* Labels, int32 Width, int32 Height, const TMap<uint8, uint8>& ClassOfLabel, TArray<FColor>& PixelsOut)
	{
		FColor Colors[256];
		for (int32 Label = 0; Label < 256; ++Label)
		{
			const uint8 Class = ClassOfLabel.IsEmpty() ? static_cast<uint8>(Label) : ClassOfLabel.FindRef(static_cast<uint8>(Label));
			Colors[Label] = FColor(Class, 0, 0, 255);
		}
		PixelsOut.SetNumUninitialized(Width * Height);
		FColor* const Pixels = PixelsOut.GetData();
		ParallelFor(Height, [&Colors, Labels, Pixels, Width](int32 Row)
		{
			for (int32 Index = Row * Width; Index < (Row + 1) * Width; ++Index)
			{
				Pixels[Index] = Colors[Labels[Index]];
			}
		});
	}


	FLidarSweep FLidarSweep::Make(double Start, double RotationFrequency, double HorizontalFOV, double DeltaSeconds)
	{
		FLidarSweep Sweep;
		Sweep.Start = Start;
		Sweep.HorizontalFOV = HorizontalFOV;
		// A tick longer than a rotation still has each beam once.
		Sweep.Size = FMath::Min(RotationFrequency * HorizontalFOV * DeltaSeconds, HorizontalFOV);
		return Sweep;
	}

	double FLidarSweep::GetEnd() const
	{
		return PositiveMod(Start + Size, HorizontalFOV);
	}

	TOptional<double> FLidarSweep::GetOffset(double AzimuthDegrees) const
	{
		const double Offset = PositiveMod(AzimuthDegrees + HorizontalFOV / 2.0 - Start + SweepBoundaryTolerance, HorizontalFOV);
		return Size >= HorizontalFOV || Offset < Size ? TOptional<double>(Offset) : TOptional<double>();
	}

	FLidarSweepBuilder::FLidarSweepBuilder(int32 NumChannelsIn, const FLidarSweep& SweepIn, const FLidarEffects& EffectsIn)
		: Sweep(SweepIn), Effects(EffectsIn)
	{
		Channels.SetNum(NumChannelsIn);
	}

	bool FLidarSweepBuilder::AddSegment(const FTempoLidarSegment& Segment)
	{
		const float* const Distances = Segment.Get<float>(ETempoLidarField::Distances);
		const float* const Intensities = Segment.Get<float>(ETempoLidarField::Intensities);
		const float* const Azimuths = Segment.Get<float>(ETempoLidarField::Azimuths);
		const float* const Elevations = Segment.Get<float>(ETempoLidarField::Elevations);
		const int32 NumChannels = FMath::Min(Channels.Num(), Segment.VerticalBeams);
		for (int32 HorizontalBeam = 0; HorizontalBeam < Segment.HorizontalBeams; ++HorizontalBeam)
		{
			for (int32 Channel = 0; Channel < NumChannels; ++Channel)
			{
				const int32 Index = HorizontalBeam * Segment.VerticalBeams + Channel;
				const float Distance = Distances[Index];
				if (!(Distance > 0.0f))
				{
					continue;
				}
				// Tempo's azimuth is right-handed, Unreal's yaw and CARLA's points left-handed.
				const double Azimuth = -static_cast<double>(Azimuths[Index]);
				const TOptional<double> SweepOffset = Sweep.GetOffset(FMath::RadiansToDegrees(Azimuth));
				if (!SweepOffset.IsSet())
				{
					continue;
				}
				const double Elevation = Elevations[Index];
				const double HorizontalDistance = Distance * FMath::Cos(Elevation);
				FReturn Return;
				Return.Point.X = static_cast<float>(HorizontalDistance * FMath::Cos(Azimuth));
				Return.Point.Y = static_cast<float>(HorizontalDistance * FMath::Sin(Azimuth));
				Return.Point.Z = static_cast<float>(Distance * FMath::Sin(Elevation));
				Return.Point.Intensity = Effects.bUseCarlaIntensity
					? FMath::Exp(-Effects.AtmosphereAttenuationRate * Distance) : Intensities[Index];
				Return.SweepOffset = static_cast<float>(SweepOffset.GetValue());
				Channels[Channel].Add(Return);
			}
		}
		return ++NumSegments == Segment.ScanCount;
	}

	TArray<TArray<FLidarPoint>> FLidarSweepBuilder::Finish()
	{
		TArray<TArray<FLidarPoint>> Points;
		Points.SetNum(Channels.Num());
		ParallelFor(Channels.Num(), [this, &Points](int32 Channel)
		{
			TArray<FReturn>& Returns = Channels[Channel];
			// The segments arrive in any order, and a sweep can wrap around within one.
			Returns.Sort([](const FReturn& A, const FReturn& B) { return A.SweepOffset < B.SweepOffset; });

			// A stream for each channel, so what is drawn does not depend on the order they run in.
			FRandomStream Random(static_cast<int32>(HashCombine(static_cast<uint32>(Effects.Seed), static_cast<uint32>(Channel))));
			Points[Channel].Reserve(Returns.Num());
			for (const FReturn& Return : Returns)
			{
				FLidarPoint Point = Return.Point;
				if (Effects.DropOffGeneralRate > 0.0f && Random.GetFraction() < Effects.DropOffGeneralRate)
				{
					continue;
				}
				if (Point.Intensity <= Effects.DropOffIntensityLimit && Effects.DropOffAtZeroIntensity > 0.0f)
				{
					// Falls linearly from DropOffAtZeroIntensity to nothing at DropOffIntensityLimit.
					const float DropOff = Effects.DropOffIntensityLimit > 0.0f
						? Effects.DropOffAtZeroIntensity * (1.0f - Point.Intensity / Effects.DropOffIntensityLimit)
						: Effects.DropOffAtZeroIntensity;
					if (Random.GetFraction() < DropOff)
					{
						continue;
					}
				}
				if (Effects.NoiseStdDev > 0.0f)
				{
					const float Distance = FMath::Sqrt(Point.X * Point.X + Point.Y * Point.Y + Point.Z * Point.Z);
					const float Scale = 1.0f + Effects.NoiseStdDev * GetNormal(Random) / Distance;
					Point.X *= Scale;
					Point.Y *= Scale;
					Point.Z *= Scale;
				}
				Points[Channel].Add(Point);
			}
		});
		return Points;
	}
}
