// Copyright Tempo Simulation, LLC. All Rights Reserved

#pragma once

#include "CoreMinimal.h"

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

	// CARLA's semantic segmentation encoding: the class in R. ClassOfLabel, if not empty, maps the labels.
	void EncodeLabelImage(const uint8* Labels, int32 Width, int32 Height, const TMap<uint8, uint8>& ClassOfLabel, TArray<FColor>& PixelsOut);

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

	// Collects one tick's sweep from the segments of a whole scan. Not thread safe.
	class FLidarSweepBuilder
	{
	public:
		FLidarSweepBuilder(int32 NumChannelsIn, const FLidarSweep& SweepIn, const FLidarEffects& EffectsIn);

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
		TArray<TArray<FReturn>> Channels;
		FLidarSweep Sweep;
		FLidarEffects Effects;
		int32 NumSegments = 0;
	};
}
