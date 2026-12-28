// Copyright Tempo Simulation, LLC. All Rights Reserved

#pragma once

#include "TempoSensorsTypes.h"

#include "Containers/StaticArray.h"
#include "CoreMinimal.h"
#include "Delegates/IDelegateInstance.h"

// What a sensor is asked for and what it answers with, in plain C++, for code in the simulator that
// wants measurements without gRPC messages. A request made with a gRPC message is turned into one of
// these (TempoSensorsProtoMeasurements.h).
//
// A sensor writes a measurement's bytes straight into storage its requester supplies (AllocateData,
// AllocateField), so a requester that needs them in a buffer of its own kind pays for no extra copy.

// Metadata common to every measurement.
struct FTempoMeasurementHeader
{
	// Monotonic per sensor. The segments of one lidar scan share one.
	int32 SequenceId = 0;
	// Simulation times, in seconds.
	double CaptureTime = 0.0;
	double TransmissionTime = 0.0;
	FString OwnerName;
	FString SensorName;
	// The sensor's world transform at capture time, in Unreal's units and handedness.
	FTransform SensorTransform = FTransform::Identity;
};

enum class ETempoMeasurementError : uint8
{
	None,
	// The request can never be answered, on any machine.
	Unsupported,
	// This machine cannot answer it, whatever is asked.
	FailedPrecondition,
	// It cannot be answered now, but a later request might be.
	Unavailable,
};

struct FTempoMeasurementStatus
{
	ETempoMeasurementError Error = ETempoMeasurementError::None;
	FString Message;

	bool IsOk() const { return Error == ETempoMeasurementError::None; }
};

struct FTempoMeasurement
{
	virtual ~FTempoMeasurement() = default;

	FTempoMeasurementHeader Header;
};

// A row-major image. Subclass and override AllocateData to have the pixels written elsewhere.
struct FTempoImage : FTempoMeasurement
{
	int32 Width = 0;
	int32 Height = 0;

	FTempoImage() = default;
	// Its data pointer may be into its own storage.
	UE_NONCOPYABLE(FTempoImage);

	// Called once, by the sensor, before it writes the pixels.
	uint8* Allocate(int64 NumBytesIn)
	{
		NumBytes = NumBytesIn;
		Data = AllocateData(NumBytesIn);
		return Data;
	}

	uint8* GetData() { return Data; }
	const uint8* GetData() const { return Data; }
	int64 GetNumBytes() const { return NumBytes; }

protected:
	// Storage for NumBytes bytes, at least 4-byte aligned, that lives as long as this image. It
	// may be uninitialized: the sensor writes every byte.
	virtual uint8* AllocateData(int64 NumBytesIn)
	{
		Storage.SetNumUninitialized(NumBytesIn);
		return Storage.GetData();
	}

private:
	TArray64<uint8> Storage;
	uint8* Data = nullptr;
	int64 NumBytes = 0;
};

enum class ETempoColorFormat : uint8
{
	// Three bytes per pixel, in memory order.
	RGB8,
	BGR8,
	// Four bytes per pixel in memory order, alpha 255: FColor's layout.
	BGRA8,
};

inline int32 GetTempoColorFormatBytes(ETempoColorFormat Format)
{
	return Format == ETempoColorFormat::BGRA8 ? 4 : 3;
}

struct FTempoColorImage : FTempoImage
{
	ETempoColorFormat Format = ETempoColorFormat::BGR8;
};

// Depth along the camera's axis for every pixel, in meters, as floats.
struct FTempoDepthImage : FTempoImage
{
	const float* GetDepths() const { return reinterpret_cast<const float*>(GetData()); }
};

// One label per pixel, a byte each: a semantic or an instance ID, per the label type setting.
struct FTempoLabelImage : FTempoImage
{
};

enum class ETempoEncodedImageKind : uint8
{
	// Alpha 255.
	Color,
	// 24 bits, linear in depth, the least significant byte in R and the most in B.
	Depth,
	// One byte, in R.
	Label,
};

// An image the GPU has encoded for sending. Its pixels are in the GPU's readback buffer: they are only
// there until the request's Respond returns.
struct FTempoEncodedImage : FTempoMeasurement
{
	int32 Width = 0;
	int32 Height = 0;
	TConstArrayView<FColor> Pixels;
};

struct FTempoBoundingBox2D
{
	// Pixels, inclusive.
	int32 MinX = 0;
	int32 MinY = 0;
	int32 MaxX = 0;
	int32 MaxY = 0;
	int32 InstanceId = 0;
	int32 SemanticId = 0;
};

struct FTempoBoundingBoxes : FTempoMeasurement
{
	// Of the image the boxes are in.
	int32 Width = 0;
	int32 Height = 0;
	TArray<FTempoBoundingBox2D> Boxes;
};

// A codec a request names by a value not listed here is unsupported, which the encoder reports.
enum class ETempoVideoCodec : int32
{
	H264 = 0,
};

enum class ETempoH264Profile : int32
{
	Baseline = 0,
	Main = 1,
	High = 2,
};

struct FTempoVideoFrame : FTempoMeasurement
{
	int32 Width = 0;
	int32 Height = 0;
	ETempoVideoCodec Codec = ETempoVideoCodec::H264;
	bool bIsKeyframe = false;
	// Annex-B NAL units.
	TArray<uint8> Data;
};

// The arrays of a lidar segment. Each has one entry per beam, horizontal outer and vertical inner:
// beam (H, V) is at index H * VerticalBeams + V.
enum class ETempoLidarField : uint8
{
	// float, meters. 0 is no return.
	Distances,
	// float, in [0, 1].
	Intensities,
	// uint32.
	Labels,
	// float, radians, right-handed.
	Azimuths,
	Elevations,
	// uint8.
	Reflectivities,
	// Three bytes, ordered by ColorFormat. Only when the lidar renders color.
	Colors,
	// The second echo, in Dual return mode only.
	SecondDistances,
	SecondIntensities,
	SecondLabels,
	SecondReflectivities,

	Num
};

enum class ETempoLidarReturnMode : uint8;

// One tile of a lidar scan. Subclass and override AllocateField to have the arrays written elsewhere.
struct FTempoLidarSegment : FTempoMeasurement
{
	// How many segments make up the scan.
	int32 ScanCount = 0;
	int32 HorizontalBeams = 0;
	int32 VerticalBeams = 0;
	ETempoLidarReturnMode ReturnMode = static_cast<ETempoLidarReturnMode>(0);
	ETempoColorFormat ColorFormat = ETempoColorFormat::BGR8;
	// Meters.
	FFloatInterval DistanceRange = FFloatInterval(0.0f, 0.0f);
	// Radians, right-handed.
	FFloatInterval AzimuthRange = FFloatInterval(0.0f, 0.0f);
	FFloatInterval ElevationRange = FFloatInterval(0.0f, 0.0f);

	FTempoLidarSegment() = default;
	// As FTempoImage.
	UE_NONCOPYABLE(FTempoLidarSegment);

	template <typename T>
	T* Allocate(ETempoLidarField Field, int32 Num)
	{
		uint8*& Data = FieldData[static_cast<int32>(Field)];
		Data = AllocateField(Field, static_cast<int64>(Num) * sizeof(T));
		return reinterpret_cast<T*>(Data);
	}

	// Null for an array this segment does not have.
	template <typename T>
	const T* Get(ETempoLidarField Field) const
	{
		return reinterpret_cast<const T*>(FieldData[static_cast<int32>(Field)]);
	}

protected:
	// As FTempoImage::AllocateData.
	virtual uint8* AllocateField(ETempoLidarField Field, int64 NumBytes)
	{
		TArray64<uint8>& Array = Storage[static_cast<int32>(Field)];
		Array.SetNumUninitialized(NumBytes);
		return Array.GetData();
	}

private:
	TArray64<uint8> Storage[static_cast<int32>(ETempoLidarField::Num)];
	uint8* FieldData[static_cast<int32>(ETempoLidarField::Num)] = {};
};

// One request for one measurement (or, from a lidar, for every segment of one scan).
template <typename MeasurementType>
struct TTempoMeasurementRequest
{
	using FMeasurement = MeasurementType;
	using FFactory = TUniquePtr<MeasurementType>(*)();

	static TUniquePtr<MeasurementType> MakeDefaultMeasurement() { return MakeUnique<MeasurementType>(); }

	// Makes the object the measurement is written into. Requests that share a factory share one
	// measurement, decoded once, so everything that takes measurements the same way should pass the
	// same function.
	FFactory MakeMeasurement = &MakeDefaultMeasurement;

	// Called with the measurement, or with an empty one and the reason there is none. Usually called
	// on a worker thread. The measurement is destroyed once every request has been answered.
	TFunction<void(const MeasurementType&, const FTempoMeasurementStatus&)> Respond;

	// Identifies a requester that asks again after every answer, so that it can be given every
	// capture in turn. Leave it unset for a one-off request, which gets the next capture.
	FDelegateHandle Stream;
};

// MinSequenceId, set by the camera, is the oldest capture that may answer an image request (see
// UTempoCamera::GetMinSequenceId_Locked).
struct FColorImageRequest : TTempoMeasurementRequest<FTempoColorImage>
{
	// Unset: the project's color image encoding setting.
	TOptional<ETempoColorFormat> Format;
	int32 MinSequenceId = 0;
};

struct FLabelImageRequest : TTempoMeasurementRequest<FTempoLabelImage>
{
	int32 MinSequenceId = 0;
};

struct FDepthImageRequest : TTempoMeasurementRequest<FTempoDepthImage>
{
	int32 MinSequenceId = 0;
};

// Answered straight from the readback, by the very next capture, without a decode on the CPU. MakeMeasurement
// is not used.
struct FEncodedImageRequest : TTempoMeasurementRequest<FTempoEncodedImage>
{
	ETempoEncodedImageKind Kind = ETempoEncodedImageKind::Color;
	// For depth: that of the largest 24-bit value.
	float DepthRangeMeters = 1000.0f;
	// For labels: the byte to write for each.
	TStaticArray<uint8, 256> LabelMap = TStaticArray<uint8, 256>(InPlace, 0);
};

struct FBoundingBoxesRequest : TTempoMeasurementRequest<FTempoBoundingBoxes>
{
	int32 MinSequenceId = 0;
};

struct FTempoVideoSettings
{
	ETempoVideoCodec Codec = ETempoVideoCodec::H264;
	// 0 uses a default.
	uint32 BitrateKbps = 0;
	uint32 KeyframeInterval = 0;
	ETempoH264Profile H264Profile = ETempoH264Profile::Main;
};

struct FVideoRequest : TTempoMeasurementRequest<FTempoVideoFrame>
{
	FTempoVideoSettings Settings;
	// Set by the camera: the encoder's generation when this request arrived
	// (FTempoCameraVideoEncoder::OnRequest). An encoder failure ends only the requests whose
	// generation is at most the failing open's.
	uint64 EncoderGeneration = 0;
};

struct FLidarScanRequest : TTempoMeasurementRequest<FTempoLidarSegment>
{
	// Render color, at a real GPU cost, while such a request is pending.
	bool bIncludeColor = false;
	// The requester does not read labels. While every request says so, none are rendered.
	bool bExcludeLabels = false;
	// The requester reads neither reflectivities nor intensities that depend on them. While every request
	// says so, and excludes labels, the lidar can stop rendering after the depth pass.
	bool bExcludeReflectivities = false;
	// Set by the lidar: the oldest scan that may answer a request with no Stream, which is the next one. A
	// stream may take any scan it has not had.
	int32 MinSequenceId = 0;
};
