// Copyright Tempo Simulation, LLC. All Rights Reserved

#pragma once

#include "TempoMeasurements.h"

#include "TempoServer.h"

#include "TempoSensors/Camera.pb.h"
#include "TempoSensors/Common.pb.h"
#include "TempoSensors/Lidar.pb.h"

#include "CoreMinimal.h"

// Turns a client's request for a measurement into the native one a sensor takes, which answers with
// the gRPC message.
namespace TempoSensorsProto
{
	// Tempo's API is in SI units and right-handed, where the native header is as Unreal has it.
	TEMPOSENSORS_API void ToProto(const FTempoMeasurementHeader& Header, TempoSensors::MeasurementHeader& Out);

	TEMPOSENSORS_API FColorImageRequest MakeMeasurementRequest(const TempoSensors::ColorImageRequest& Request, const TResponseDelegate<TempoSensors::ColorImage>& ResponseContinuation);
	TEMPOSENSORS_API FDepthImageRequest MakeMeasurementRequest(const TempoSensors::DepthImageRequest& Request, const TResponseDelegate<TempoSensors::DepthImage>& ResponseContinuation);
	TEMPOSENSORS_API FLabelImageRequest MakeMeasurementRequest(const TempoSensors::LabelImageRequest& Request, const TResponseDelegate<TempoSensors::LabelImage>& ResponseContinuation);
	TEMPOSENSORS_API FBoundingBoxesRequest MakeMeasurementRequest(const TempoSensors::BoundingBoxesRequest& Request, const TResponseDelegate<TempoSensors::BoundingBoxes>& ResponseContinuation);
	TEMPOSENSORS_API FVideoRequest MakeMeasurementRequest(const TempoSensors::VideoRequest& Request, const TResponseDelegate<TempoSensors::VideoFrame>& ResponseContinuation);
	TEMPOSENSORS_API FLidarScanRequest MakeMeasurementRequest(const TempoSensors::LidarScanRequest& Request, const TResponseDelegate<TempoSensors::LidarScanSegment>& ResponseContinuation);
}
