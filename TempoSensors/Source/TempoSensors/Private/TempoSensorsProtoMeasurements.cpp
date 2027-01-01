// Copyright Tempo Simulation, LLC. All Rights Reserved

#include "TempoSensorsProtoMeasurements.h"

#include "TempoConversion.h"
#include "TempoLidar.h"

#include "Misc/ScopeLock.h"

#include <string>
#include <vector>

namespace
{
grpc::Status ToGrpcStatus(const FTempoMeasurementStatus& Status)
{
	grpc::StatusCode Code = grpc::StatusCode::OK;
	switch (Status.Error)
	{
	case ETempoMeasurementError::None:
		return grpc::Status_OK;
	case ETempoMeasurementError::Unsupported:
		Code = grpc::StatusCode::UNIMPLEMENTED;
		break;
	case ETempoMeasurementError::FailedPrecondition:
		Code = grpc::StatusCode::FAILED_PRECONDITION;
		break;
	case ETempoMeasurementError::Unavailable:
	default:
		Code = grpc::StatusCode::UNAVAILABLE;
		break;
	}
	return grpc::Status(Code, TCHAR_TO_UTF8(*Status.Message));
}

TempoSensors::ColorEncoding ToProto(ETempoColorFormat Format)
{
	switch (Format)
	{
	case ETempoColorFormat::BGR8:
		return TempoSensors::ColorEncoding::CE_BGR8;
	case ETempoColorFormat::RGB8:
		return TempoSensors::ColorEncoding::CE_RGB8;
	default:
		// No client can ask for it.
		checkf(false, TEXT("Color format %d has no proto encoding"), static_cast<int32>(Format));
		return TempoSensors::ColorEncoding::CE_UNKNOWN;
	}
}

TempoSensors::LidarReturnMode ToProto(ETempoLidarReturnMode ReturnMode)
{
	switch (ReturnMode)
	{
	case ETempoLidarReturnMode::First:
		return TempoSensors::LidarReturnMode::LRM_FIRST;
	case ETempoLidarReturnMode::Last:
		return TempoSensors::LidarReturnMode::LRM_LAST;
	case ETempoLidarReturnMode::Dual:
		return TempoSensors::LidarReturnMode::LRM_DUAL;
	case ETempoLidarReturnMode::Strongest:
	default:
		return TempoSensors::LidarReturnMode::LRM_STRONGEST;
	}
}

void ToProto(const FFloatInterval& Interval, TempoSensors::Range& Out)
{
	Out.set_min(Interval.Min);
	Out.set_max(Interval.Max);
}

// The storage of large bytes fields, kept for the next measurement's. A new string that size is pages the
// system has yet to map, and is zeroed before the sensor writes every byte of it.
class FBytesPool
{
public:
	static FBytesPool& Get()
	{
		// Never destroyed: a measurement can outlive the module's statics.
		static FBytesPool* const Pool = new FBytesPool();
		return *Pool;
	}

	std::string Take(size_t NumBytes)
	{
		std::string Bytes;
		if (NumBytes >= MinBytes)
		{
			FScopeLock Lock(&Mutex);
			size_t Best = Free.size();
			for (size_t Index = 0; Index < Free.size(); ++Index)
			{
				if (Free[Index].size() >= NumBytes && Free[Index].size() <= 2 * NumBytes
					&& (Best == Free.size() || Free[Index].size() < Free[Best].size()))
				{
					Best = Index;
				}
			}
			if (Best != Free.size())
			{
				Bytes = MoveTemp(Free[Best]);
				Free.erase(Free.begin() + Best);
				NumFreeBytes -= Bytes.capacity();
			}
		}
		Bytes.resize(NumBytes);
		return Bytes;
	}

	void Return(std::string&& Bytes)
	{
		if (Bytes.size() < MinBytes)
		{
			return;
		}
		std::vector<std::string> Dropped;
		FScopeLock Lock(&Mutex);
		NumFreeBytes += Bytes.capacity();
		Free.push_back(MoveTemp(Bytes));
		// Oldest first: the sizes no sensor asks for any more.
		while (NumFreeBytes > MaxFreeBytes)
		{
			NumFreeBytes -= Free[0].capacity();
			Dropped.push_back(MoveTemp(Free[0]));
			Free.erase(Free.begin());
		}
	}

private:
	static constexpr size_t MinBytes = 64 * 1024;
	static constexpr size_t MaxFreeBytes = 128 * 1024 * 1024;

	FCriticalSection Mutex;
	// Not a TArray, which would move the strings bytewise.
	std::vector<std::string> Free;
	size_t NumFreeBytes = 0;
};

// The size of a bytes field, whose storage the sensor then writes in place.
uint8* Resize(std::string& Bytes, int64 NumBytes)
{
	Bytes = FBytesPool::Get().Take(static_cast<size_t>(NumBytes));
	return reinterpret_cast<uint8*>(Bytes.data());
}

// Each measurement below is the native one with the message it becomes. GetProto fills in what isn't
// written in place, once: a measurement is complete when it answers its first request, and it answers
// them all from one thread.
template <typename NativeType, typename ProtoType>
struct TProtoMeasurement : NativeType
{
	const ProtoType& GetProto() const
	{
		if (!bFilled)
		{
			TempoSensorsProto::ToProto(this->Header, *Proto.mutable_header());
			Fill();
			bFilled = true;
		}
		return Proto;
	}

protected:
	virtual void Fill() const = 0;

	mutable ProtoType Proto;

private:
	mutable bool bFilled = false;
};

struct FProtoColorImage final : TProtoMeasurement<FTempoColorImage, TempoSensors::ColorImage>
{
	virtual ~FProtoColorImage() override { FBytesPool::Get().Return(MoveTemp(*Proto.mutable_data())); }

protected:
	virtual uint8* AllocateData(int64 InNumBytes) override { return Resize(*Proto.mutable_data(), InNumBytes); }
	virtual void Fill() const override
	{
		Proto.set_width_px(Width);
		Proto.set_height_px(Height);
		Proto.set_encoding(ToProto(Format));
	}
};

struct FProtoDepthImage final : TProtoMeasurement<FTempoDepthImage, TempoSensors::DepthImage>
{
	virtual ~FProtoDepthImage() override { FBytesPool::Get().Return(MoveTemp(*Proto.mutable_depths_m())); }

protected:
	virtual uint8* AllocateData(int64 InNumBytes) override { return Resize(*Proto.mutable_depths_m(), InNumBytes); }
	virtual void Fill() const override
	{
		Proto.set_width_px(Width);
		Proto.set_height_px(Height);
	}
};

struct FProtoLabelImage final : TProtoMeasurement<FTempoLabelImage, TempoSensors::LabelImage>
{
	virtual ~FProtoLabelImage() override { FBytesPool::Get().Return(MoveTemp(*Proto.mutable_data())); }

protected:
	virtual uint8* AllocateData(int64 InNumBytes) override { return Resize(*Proto.mutable_data(), InNumBytes); }
	virtual void Fill() const override
	{
		Proto.set_width_px(Width);
		Proto.set_height_px(Height);
	}
};

struct FProtoBoundingBoxes final : TProtoMeasurement<FTempoBoundingBoxes, TempoSensors::BoundingBoxes>
{
protected:
	virtual void Fill() const override
	{
		Proto.set_width_px(Width);
		Proto.set_height_px(Height);
		for (const FTempoBoundingBox2D& Box : Boxes)
		{
			TempoSensors::BoundingBox2D* const ProtoBox = Proto.add_bounding_boxes();
			ProtoBox->set_min_x_px(Box.MinX);
			ProtoBox->set_min_y_px(Box.MinY);
			ProtoBox->set_max_x_px(Box.MaxX);
			ProtoBox->set_max_y_px(Box.MaxY);
			ProtoBox->set_instance_id(Box.InstanceId);
			ProtoBox->set_semantic_id(Box.SemanticId);
		}
	}
};

struct FProtoVideoFrame final : TProtoMeasurement<FTempoVideoFrame, TempoSensors::VideoFrame>
{
protected:
	virtual void Fill() const override
	{
		// A video frame carries no owner or capture transform (see UTempoCamera::SendMeasurements), so
		// leave the transform unset rather than report the origin.
		Proto.mutable_header()->clear_capture_transform();
		Proto.set_width(Width);
		Proto.set_height(Height);
		Proto.set_codec(static_cast<TempoSensors::VideoCodec>(Codec));
		Proto.set_key_frame(bIsKeyframe);
		Proto.set_data(reinterpret_cast<const char*>(Data.GetData()), Data.Num());
	}
};

struct FProtoLidarSegment final : TProtoMeasurement<FTempoLidarSegment, TempoSensors::LidarScanSegment>
{
	virtual ~FProtoLidarSegment() override
	{
		for (int32 Field = 0; Field < static_cast<int32>(ETempoLidarField::Num); ++Field)
		{
			if (Get<uint8>(static_cast<ETempoLidarField>(Field)))
			{
				FBytesPool::Get().Return(MoveTemp(*GetBytes(static_cast<ETempoLidarField>(Field))));
			}
		}
	}

protected:
	virtual uint8* AllocateField(ETempoLidarField Field, int64 NumBytes) override
	{
		return Resize(*GetBytes(Field), NumBytes);
	}
	virtual void Fill() const override
	{
		Proto.set_scan_count(ScanCount);
		Proto.set_horizontal_beams(HorizontalBeams);
		Proto.set_vertical_beams(VerticalBeams);
		Proto.set_return_mode(ToProto(ReturnMode));
		if (Get<uint8>(ETempoLidarField::Colors))
		{
			Proto.set_color_encoding(ToProto(ColorFormat));
		}
		ToProto(DistanceRange, *Proto.mutable_distance_range_m());
		ToProto(AzimuthRange, *Proto.mutable_azimuth_range_rad());
		ToProto(ElevationRange, *Proto.mutable_elevation_range_rad());
	}

private:
	std::string* GetBytes(ETempoLidarField Field)
	{
		switch (Field)
		{
		case ETempoLidarField::Distances: return Proto.mutable_distances_m();
		case ETempoLidarField::Intensities: return Proto.mutable_intensities();
		case ETempoLidarField::Labels: return Proto.mutable_labels();
		case ETempoLidarField::Azimuths: return Proto.mutable_azimuths_rad();
		case ETempoLidarField::Elevations: return Proto.mutable_elevations_rad();
		case ETempoLidarField::Reflectivities: return Proto.mutable_reflectivities();
		case ETempoLidarField::Colors: return Proto.mutable_colors();
		case ETempoLidarField::SecondDistances: return Proto.mutable_second_distances_m();
		case ETempoLidarField::SecondIntensities: return Proto.mutable_second_intensities();
		case ETempoLidarField::SecondLabels: return Proto.mutable_second_labels();
		case ETempoLidarField::SecondReflectivities: return Proto.mutable_second_reflectivities();
		default: break;
		}
		checkf(false, TEXT("Unhandled lidar field %d"), static_cast<int32>(Field));
		return nullptr;
	}
};

template <typename ProtoMeasurementType, typename RequestType, typename ResponseType>
RequestType MakeRequest(const TResponseDelegate<ResponseType>& ResponseContinuation)
{
	using FMeasurement = typename RequestType::FMeasurement;

	RequestType Request;
	Request.MakeMeasurement = []() -> TUniquePtr<FMeasurement> { return MakeUnique<ProtoMeasurementType>(); };
	Request.Stream = ResponseContinuation.GetHandle();
	Request.Respond = [ResponseContinuation](const FMeasurement& Measurement, const FTempoMeasurementStatus& Status)
	{
		if (Status.IsOk())
		{
			// Made by MakeMeasurement, above.
			ResponseContinuation.ExecuteIfBound(static_cast<const ProtoMeasurementType&>(Measurement).GetProto(), grpc::Status_OK);
		}
		else
		{
			ResponseContinuation.ExecuteIfBound(ResponseType(), ToGrpcStatus(Status));
		}
	};
	return Request;
}
}

void TempoSensorsProto::ToProto(const FTempoMeasurementHeader& Header, TempoSensors::MeasurementHeader& Out)
{
	Out.set_sequence_id(Header.SequenceId);
	Out.set_capture_time_s(Header.CaptureTime);
	Out.set_transmission_time_s(Header.TransmissionTime);
	Out.set_owner(TCHAR_TO_UTF8(*Header.OwnerName));
	Out.set_sensor(TCHAR_TO_UTF8(*Header.SensorName));
	TempoCore::Transform& Transform = *Out.mutable_capture_transform();
	const FVector Location = QuantityConverter<CM2M, L2R>::Convert(Header.SensorTransform.GetLocation());
	const FRotator Rotation = QuantityConverter<Deg2Rad, L2R>::Convert(Header.SensorTransform.Rotator());
	Transform.mutable_location()->set_x(Location.X);
	Transform.mutable_location()->set_y(Location.Y);
	Transform.mutable_location()->set_z(Location.Z);
	Transform.mutable_rotation()->set_p(Rotation.Pitch);
	Transform.mutable_rotation()->set_r(Rotation.Roll);
	Transform.mutable_rotation()->set_y(Rotation.Yaw);
	// Unitless, so unconverted.
	const FVector Scale = Header.SensorTransform.GetScale3D();
	Transform.mutable_scale()->set_x(Scale.X);
	Transform.mutable_scale()->set_y(Scale.Y);
	Transform.mutable_scale()->set_z(Scale.Z);
}

FColorImageRequest TempoSensorsProto::MakeMeasurementRequest(const TempoSensors::ColorImageRequest& Request, const TResponseDelegate<TempoSensors::ColorImage>& ResponseContinuation)
{
	return MakeRequest<FProtoColorImage, FColorImageRequest>(ResponseContinuation);
}

FDepthImageRequest TempoSensorsProto::MakeMeasurementRequest(const TempoSensors::DepthImageRequest& Request, const TResponseDelegate<TempoSensors::DepthImage>& ResponseContinuation)
{
	return MakeRequest<FProtoDepthImage, FDepthImageRequest>(ResponseContinuation);
}

FLabelImageRequest TempoSensorsProto::MakeMeasurementRequest(const TempoSensors::LabelImageRequest& Request, const TResponseDelegate<TempoSensors::LabelImage>& ResponseContinuation)
{
	return MakeRequest<FProtoLabelImage, FLabelImageRequest>(ResponseContinuation);
}

FBoundingBoxesRequest TempoSensorsProto::MakeMeasurementRequest(const TempoSensors::BoundingBoxesRequest& Request, const TResponseDelegate<TempoSensors::BoundingBoxes>& ResponseContinuation)
{
	return MakeRequest<FProtoBoundingBoxes, FBoundingBoxesRequest>(ResponseContinuation);
}

FVideoRequest TempoSensorsProto::MakeMeasurementRequest(const TempoSensors::VideoRequest& Request, const TResponseDelegate<TempoSensors::VideoFrame>& ResponseContinuation)
{
	FVideoRequest NativeRequest = MakeRequest<FProtoVideoFrame, FVideoRequest>(ResponseContinuation);
	// The values match, and one from a client newer than this server stays unknown: the encoder reports
	// a codec it doesn't have, and takes Main for a profile it doesn't know.
	NativeRequest.Settings.Codec = static_cast<ETempoVideoCodec>(Request.codec());
	NativeRequest.Settings.H264Profile = static_cast<ETempoH264Profile>(Request.profile());
	NativeRequest.Settings.BitrateKbps = Request.bitrate_kbps();
	NativeRequest.Settings.KeyframeInterval = Request.keyframe_interval();
	return NativeRequest;
}

FLidarScanRequest TempoSensorsProto::MakeMeasurementRequest(const TempoSensors::LidarScanRequest& Request, const TResponseDelegate<TempoSensors::LidarScanSegment>& ResponseContinuation)
{
	FLidarScanRequest NativeRequest = MakeRequest<FProtoLidarSegment, FLidarScanRequest>(ResponseContinuation);
	NativeRequest.bIncludeColor = Request.include_color();
	NativeRequest.bExcludeLabels = Request.exclude_labels();
	NativeRequest.bExcludeReflectivities = Request.exclude_reflectivities();
	return NativeRequest;
}

static_assert(static_cast<int32>(ETempoVideoCodec::H264) == TempoSensors::VideoCodec::H264);
static_assert(static_cast<int32>(ETempoH264Profile::Baseline) == TempoSensors::H264Profile::H264_BASELINE);
static_assert(static_cast<int32>(ETempoH264Profile::Main) == TempoSensors::H264Profile::H264_MAIN);
static_assert(static_cast<int32>(ETempoH264Profile::High) == TempoSensors::H264Profile::H264_HIGH);
