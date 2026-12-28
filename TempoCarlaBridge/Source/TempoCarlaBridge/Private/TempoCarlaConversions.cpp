// Copyright Tempo Simulation, LLC. All Rights Reserved

#include "TempoCarlaConversions.h"

#include "TempoMeasurements.h"

#include "Async/ParallelFor.h"
#include "Math/RandomStream.h"
#include "Misc/ScopeLock.h"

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
	void EncodeLabelImage(const uint8* Labels, int32 Width, int32 Height, const TStaticArray<uint8, 256>& ClassOfLabel, TArray<FColor>& PixelsOut)
	{
		FColor Colors[256];
		for (int32 Label = 0; Label < 256; ++Label)
		{
			Colors[Label] = FColor(ClassOfLabel[Label], 0, 0, 255);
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
		double Offset = AzimuthDegrees + HorizontalFOV / 2.0 - Start + SweepBoundaryTolerance;
		// Nearly always within one turn, where this is what PositiveMod gives without the division.
		Offset += Offset < 0.0 ? HorizontalFOV : Offset >= HorizontalFOV ? -HorizontalFOV : 0.0;
		if (Offset < 0.0 || Offset >= HorizontalFOV)
		{
			Offset = PositiveMod(Offset, HorizontalFOV);
		}
		return Size >= HorizontalFOV || Offset < Size ? TOptional<double>(Offset) : TOptional<double>();
	}

	TSharedRef<const FLidarBeamTables::FTable> FLidarBeamTables::Get(const FTempoLidarSegment& Segment)
	{
		const float* const Azimuths = Segment.Get<float>(ETempoLidarField::Azimuths);
		const float* const Elevations = Segment.Get<float>(ETempoLidarField::Elevations);
		const int32 NumBeams = Segment.HorizontalBeams * Segment.VerticalBeams;

		FScopeLock Lock(&Mutex);
		for (const TSharedRef<const FTable>& Table : Tables)
		{
			// Comparing every angle costs a small part of converting them, and needs no one to say when a
			// lidar was configured differently.
			if (Table->HorizontalBeams == Segment.HorizontalBeams && Table->VerticalBeams == Segment.VerticalBeams
				&& FMemory::Memcmp(Table->Azimuths.GetData(), Azimuths, NumBeams * sizeof(float)) == 0
				&& FMemory::Memcmp(Table->Elevations.GetData(), Elevations, NumBeams * sizeof(float)) == 0)
			{
				return Table;
			}
		}

		const TSharedRef<FTable> Table = MakeShared<FTable>();
		Table->HorizontalBeams = Segment.HorizontalBeams;
		Table->VerticalBeams = Segment.VerticalBeams;
		Table->Azimuths = TArray<float>(Azimuths, NumBeams);
		Table->Elevations = TArray<float>(Elevations, NumBeams);
		Table->SourceIndices.Reserve(NumBeams);
		Table->Directions.Reserve(NumBeams);
		Table->AzimuthDegrees.Reserve(NumBeams);
		// Tempo's azimuth is right-handed, Unreal's yaw and CARLA's points left-handed.
		const bool bReverse = NumBeams > Segment.VerticalBeams && Azimuths[Segment.VerticalBeams] > Azimuths[0];
		for (int32 Channel = 0; Channel < Segment.VerticalBeams; ++Channel)
		{
			for (int32 Beam = 0; Beam < Segment.HorizontalBeams; ++Beam)
			{
				const int32 HorizontalBeam = bReverse ? Segment.HorizontalBeams - 1 - Beam : Beam;
				const int32 Index = HorizontalBeam * Segment.VerticalBeams + Channel;
				const double Azimuth = -static_cast<double>(Azimuths[Index]);
				const double Elevation = Elevations[Index];
				Table->SourceIndices.Add(Index);
				Table->Directions.Add(FVector3f(FVector(FMath::Cos(Elevation) * FMath::Cos(Azimuth), FMath::Cos(Elevation) * FMath::Sin(Azimuth), FMath::Sin(Elevation))));
				Table->AzimuthDegrees.Add(FMath::RadiansToDegrees(Azimuth));
			}
		}
		if (Tables.Num() >= MaxTables)
		{
			Tables.RemoveAt(0);
		}
		Tables.Add(Table);
		return Table;
	}

	FLidarSweepBuilder::FLidarSweepBuilder(int32 NumChannelsIn, const FLidarSweep& SweepIn, const FLidarEffects& EffectsIn,
		const TSharedRef<FLidarBeamTables>& BeamTablesIn)
		: NumChannels(NumChannelsIn), BeamTables(BeamTablesIn), Sweep(SweepIn), Effects(EffectsIn)
	{
	}

	bool FLidarSweepBuilder::AddSegment(const FTempoLidarSegment& Segment)
	{
		const float* const Distances = Segment.Get<float>(ETempoLidarField::Distances);
		const float* const Intensities = Segment.Get<float>(ETempoLidarField::Intensities);
		const TSharedRef<const FLidarBeamTables::FTable> Table = BeamTables->Get(Segment);
		const int32 HorizontalBeams = Segment.HorizontalBeams;

		FSegmentReturns& Out = Segments.AddDefaulted_GetRef();
		Out.MaxReturns = HorizontalBeams;
		Out.NumReturns.SetNumZeroed(FMath::Min(NumChannels, Segment.VerticalBeams));
		Out.Returns.SetNumUninitialized(Out.NumReturns.Num() * HorizontalBeams);
		ParallelFor(TEXT("TempoCarlaLidarPoints"), Out.NumReturns.Num(), 8, [this, &Out, &Table, Distances, Intensities, HorizontalBeams](int32 Channel)
		{
			FReturn* const Returns = Out.Returns.GetData() + Channel * HorizontalBeams;
			int32 NumReturns = 0;
			for (int32 Beam = Channel * HorizontalBeams; Beam < (Channel + 1) * HorizontalBeams; ++Beam)
			{
				const int32 Index = Table->SourceIndices[Beam];
				const float Distance = Distances[Index];
				if (!(Distance > 0.0f))
				{
					continue;
				}
				const TOptional<double> SweepOffset = Sweep.GetOffset(Table->AzimuthDegrees[Beam]);
				if (!SweepOffset.IsSet())
				{
					continue;
				}
				const FVector3f Position = Table->Directions[Beam] * Distance;
				FReturn& Return = Returns[NumReturns++];
				Return.Point.X = Position.X;
				Return.Point.Y = Position.Y;
				Return.Point.Z = Position.Z;
				Return.Point.Intensity = Effects.bUseCarlaIntensity
					? FMath::Exp(-Effects.AtmosphereAttenuationRate * Distance) : Intensities[Index];
				Return.SweepOffset = static_cast<float>(SweepOffset.GetValue());
			}
			Out.NumReturns[Channel] = NumReturns;
		});
		return Segments.Num() == Segment.ScanCount;
	}

	TArray<TArray<FLidarPoint>> FLidarSweepBuilder::Finish()
	{
		TArray<TArray<FLidarPoint>> Points;
		Points.SetNum(NumChannels);
		ParallelFor(TEXT("TempoCarlaLidarFinish"), NumChannels, 8, [this, &Points](int32 Channel)
		{
			// The segments arrive in any order, and a sweep can wrap around within one, but each is a run or
			// two already in the order they were fired.
			TArray<TConstArrayView<FReturn>, TInlineAllocator<16>> Runs;
			int32 NumReturns = 0;
			for (const FSegmentReturns& Segment : Segments)
			{
				if (Channel >= Segment.NumReturns.Num())
				{
					continue;
				}
				const TConstArrayView<FReturn> All(Segment.Returns.GetData() + Channel * Segment.MaxReturns, Segment.NumReturns[Channel]);
				NumReturns += All.Num();
				int32 Begin = 0;
				for (int32 Index = 1; Index <= All.Num(); ++Index)
				{
					if (Index == All.Num() || All[Index].SweepOffset < All[Index - 1].SweepOffset)
					{
						Runs.Add(All.Slice(Begin, Index - Begin));
						Begin = Index;
					}
				}
			}
			const auto ByOffset = [](const FReturn& A, const FReturn& B) { return A.SweepOffset < B.SweepOffset; };
			Runs.Sort([](const TConstArrayView<FReturn>& A, const TConstArrayView<FReturn>& B) { return A[0].SweepOffset < B[0].SweepOffset; });
			TArray<FReturn> Returns;
			Returns.Reserve(NumReturns);
			bool bSorted = true;
			for (const TConstArrayView<FReturn>& Run : Runs)
			{
				bSorted &= Returns.IsEmpty() || !ByOffset(Run[0], Returns.Last());
				Returns.Append(Run.GetData(), Run.Num());
			}
			if (!bSorted)
			{
				// The runs overlap: a beam pattern that isn't a grid.
				Returns.StableSort(ByOffset);
			}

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
