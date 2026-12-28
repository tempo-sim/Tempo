// Copyright Tempo Simulation, LLC. All Rights Reserved

#pragma once

#include "CoreMinimal.h"
#include "Containers/StaticArray.h"

struct FTempoLidarSegment;

// Turns TempoSensors's measurements into what CARLA's sensors send. No CARLA type appears here, so that
// this can be tested without CARLA.
namespace TempoCarlaBridge
{
	// The distance CARLA's depth image encodes as all ones, in meters.
	inline constexpr float MaxCarlaDepth = 1000.0f;

	// CARLA's depth encoding: 24 bits of depth / MaxCarlaDepth, least significant byte in R, then G, then B.
	FColor EncodeDepth(float DepthMeters);

	void EncodeDepthImage(const float* DepthsMeters, int32 Width, int32 Height, TArray<FColor>& PixelsOut);

	// CARLA's semantic segmentation encoding: the class in R.
	void EncodeLabelImage(const uint8* Labels, int32 Width, int32 Height, const TStaticArray<uint8, 256>& ClassOfLabel, TArray<FColor>& PixelsOut);

	// The part of a lidar's rotation it covers in one tick. CARLA's lidar turns through its horizontal
	// field of view at its rotation frequency, and each measurement has only the points of its tick.
	struct FLidarSweep
	{
		// Degrees from the start of the field of view, which is behind a 360 degree lidar.
		double Start = 0.0;
		double Size = 0.0;
		double HorizontalFOV = 360.0;

		static FLidarSweep Make(double Start, double RotationFrequency, double HorizontalFOV, double DeltaSeconds);

		// Where the next tick's sweep starts.
		double GetEnd() const;

		// How far into the sweep the beam at AzimuthDegrees (Unreal's yaw, relative to the sensor) is
		// fired. Unset if it is not in this sweep. Every beam is in exactly one of the sweeps of a rotation.
		TOptional<double> GetOffset(double AzimuthDegrees) const;
	};

	// The attributes of CARLA's lidar that act on the points its rays hit.
	struct FLidarEffects
	{
		bool bUseCarlaIntensity = true;
		// Per meter.
		float AtmosphereAttenuationRate = 0.0f;
		// The fraction of points dropped at random.
		float DropOffGeneralRate = 0.0f;
		// Points at least this intense are not dropped for their intensity.
		float DropOffIntensityLimit = 0.0f;
		// The probability that a point of no intensity is dropped.
		float DropOffAtZeroIntensity = 0.0f;
		// Meters, along the ray.
		float NoiseStdDev = 0.0f;
		int32 Seed = 0;
	};

	// CARLA's layout: meters, left-handed, relative to the sensor.
	struct FLidarPoint
	{
		float X = 0.0f;
		float Y = 0.0f;
		float Z = 0.0f;
		float Intensity = 0.0f;
	};

	// The directions of a lidar's beams, segment by segment. They are the same scan after scan, and take
	// longer to work out than all the rest of turning ranges into points. Thread safe.
	class FLidarBeamTables
	{
	public:
		struct FTable
		{
			int32 HorizontalBeams = 0;
			int32 VerticalBeams = 0;
			// What it was made from, by the segment's index.
			TArray<float> Azimuths;
			TArray<float> Elevations;
			// The rest by channel, then in the order a sweep fires them. SourceIndices are the segment's.
			TArray<int32> SourceIndices;
			TArray<FVector3f> Directions;
			// Unreal's yaw, relative to the sensor.
			TArray<double> AzimuthDegrees;
		};

		// The table for a segment's beams, made if there isn't one.
		TSharedRef<const FTable> Get(const FTempoLidarSegment& Segment);

	private:
		static constexpr int32 MaxTables = 16;
		FCriticalSection Mutex;
		TArray<TSharedRef<const FTable>> Tables;
	};

	// Collects one tick's sweep from the segments of a whole scan. Not thread safe.
	class FLidarSweepBuilder
	{
	public:
		// Pass the same tables for every scan of a lidar.
		FLidarSweepBuilder(int32 NumChannelsIn, const FLidarSweep& SweepIn, const FLidarEffects& EffectsIn,
			const TSharedRef<FLidarBeamTables>& BeamTablesIn = MakeShared<FLidarBeamTables>());

		// Returns true once every segment of the scan has been added.
		bool AddSegment(const FTempoLidarSegment& Segment);

		// The returns by channel, each in the order they were fired, with the effects applied. Call once.
		TArray<TArray<FLidarPoint>> Finish();

	private:
		struct FReturn
		{
			FLidarPoint Point;
			float SweepOffset = 0.0f;
		};
		// Channel's returns are the first NumReturns[Channel] from Channel * MaxReturns.
		struct FSegmentReturns
		{
			int32 MaxReturns = 0;
			TArray<int32> NumReturns;
			TArray<FReturn> Returns;
		};
		int32 NumChannels;
		TArray<FSegmentReturns> Segments;
		TSharedRef<FLidarBeamTables> BeamTables;
		FLidarSweep Sweep;
		FLidarEffects Effects;
	};
}
