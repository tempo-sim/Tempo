// Copyright Tempo Simulation, LLC. All Rights Reserved

#pragma once

#include "TempoCamera.h"

struct FTempoCameraInfo
{
	FTempoCameraInfo(const FTempoCameraIntrinsics& IntrinsicsIn, const FTempoLensParameters& LensIn, const FString& FrameIdIn, double TimestampIn)
		: Intrinsics(IntrinsicsIn), Lens(LensIn), FrameId(FrameIdIn), Timestamp(TimestampIn) {}

	FTempoCameraIntrinsics Intrinsics;
	// Becomes the distortion model and coefficients of the CameraInfo.
	FTempoLensParameters Lens;
	// The camera's optical frame, as in the images' headers.
	FString FrameId;
	// The capture time of the image this accompanies, so consumers can pair the two by exact stamp.
	double Timestamp;
};
