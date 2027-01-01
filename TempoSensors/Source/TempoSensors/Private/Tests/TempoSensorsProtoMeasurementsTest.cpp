// Copyright Tempo Simulation, LLC. All Rights Reserved

#include "TempoSensorsProtoMeasurements.h"

#include "Misc/AutomationTest.h"

// Unit tests for the conversion between a client's messages and the sensors' native requests and
// measurements. Each stands in for the sensor: it makes a measurement with the request's factory,
// fills it in as the sensor would, and answers. No RHI; run via Scripts/Test.sh Tempo.Sensors.

#if WITH_DEV_AUTOMATION_TESTS

namespace
{
	constexpr EAutomationTestFlags TempoProtoMeasurementsTestFlags =
		EAutomationTestFlags::EditorContext | EAutomationTestFlags::ClientContext | EAutomationTestFlags::EngineFilter;

	// The last response, and how many there have been.
	template <typename ResponseType>
	struct TCollected
	{
		ResponseType Response;
		grpc::Status Status;
		int32 Num = 0;

		TResponseDelegate<ResponseType> MakeDelegate()
		{
			return TResponseDelegate<ResponseType>::CreateLambda([this](const ResponseType& ResponseIn, grpc::Status StatusIn)
			{
				Response = ResponseIn;
				Status = StatusIn;
				++Num;
			});
		}
	};
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FTempoProtoColorImageTest,
	"Tempo.Sensors.ProtoMeasurements.ColorImage", TempoProtoMeasurementsTestFlags)
bool FTempoProtoColorImageTest::RunTest(const FString& Parameters)
{
	TCollected<TempoSensors::ColorImage> A, B;
	const TResponseDelegate<TempoSensors::ColorImage> DelegateA = A.MakeDelegate();
	const FColorImageRequest RequestA = TempoSensorsProto::MakeMeasurementRequest(TempoSensors::ColorImageRequest(), DelegateA);
	const FColorImageRequest RequestB = TempoSensorsProto::MakeMeasurementRequest(TempoSensors::ColorImageRequest(), B.MakeDelegate());

	TestTrue(TEXT("clients' requests share an image"), RequestA.MakeMeasurement == RequestB.MakeMeasurement);
	TestTrue(TEXT("a request's stream is its delegate"), RequestA.Stream == DelegateA.GetHandle());
	TestFalse(TEXT("the project's encoding decides the format"), RequestA.Format.IsSet());

	const TUniquePtr<FTempoColorImage> Image = RequestA.MakeMeasurement();
	Image->Width = 2;
	Image->Height = 1;
	Image->Format = ETempoColorFormat::RGB8;
	Image->Header.SequenceId = 7;
	Image->Header.CaptureTime = 1.5;
	Image->Header.OwnerName = TEXT("Car");
	Image->Header.SensorName = TEXT("Front");
	Image->Header.SensorTransform = FTransform(FRotator(0.0, 90.0, 0.0), FVector(100.0, 200.0, 300.0));
	uint8* const Pixels = Image->Allocate(6);
	for (int32 Index = 0; Index < 6; ++Index)
	{
		Pixels[Index] = static_cast<uint8>(250 + Index);
	}
	RequestA.Respond(*Image, FTempoMeasurementStatus());
	RequestB.Respond(*Image, FTempoMeasurementStatus());

	TestEqual(TEXT("the first request was answered"), A.Num, 1);
	TestEqual(TEXT("and the second"), B.Num, 1);
	TestTrue(TEXT("with the same message"), A.Response.SerializeAsString() == B.Response.SerializeAsString());
	TestTrue(TEXT("and no error"), A.Status.ok() && B.Status.ok());
	TestEqual(TEXT("width"), static_cast<int32>(A.Response.width_px()), 2);
	TestEqual(TEXT("height"), static_cast<int32>(A.Response.height_px()), 1);
	TestTrue(TEXT("encoding"), A.Response.encoding() == TempoSensors::ColorEncoding::CE_RGB8);
	TestTrue(TEXT("pixels"), A.Response.data() == std::string("\xFA\xFB\xFC\xFD\xFE\xFF", 6));
	TestEqual(TEXT("sequence id"), static_cast<int32>(A.Response.header().sequence_id()), 7);
	TestTrue(TEXT("owner"), A.Response.header().owner() == "Car");
	TestTrue(TEXT("sensor"), A.Response.header().sensor() == "Front");

	// Meters and right-handed.
	const TempoCore::Transform& Transform = A.Response.header().capture_transform();
	TestEqual(TEXT("x"), static_cast<float>(Transform.location().x()), 1.0f, 1e-4f);
	TestEqual(TEXT("y"), static_cast<float>(Transform.location().y()), -2.0f, 1e-4f);
	TestEqual(TEXT("z"), static_cast<float>(Transform.location().z()), 3.0f, 1e-4f);
	TestEqual(TEXT("yaw"), static_cast<float>(Transform.rotation().y()), static_cast<float>(-UE_PI / 2.0), 1e-4f);
	TestEqual(TEXT("scale"), static_cast<float>(Transform.scale().x()), 1.0f, 1e-4f);

	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FTempoProtoRecycledBytesTest,
	"Tempo.Sensors.ProtoMeasurements.RecycledBytes", TempoProtoMeasurementsTestFlags)
bool FTempoProtoRecycledBytesTest::RunTest(const FString& Parameters)
{
	// Large images take over each other's storage. Each message must still be the size and the bytes of its
	// own image, whatever the one before it was, and must not change when the next one is written.
	TArray<TempoSensors::LabelImage> Responses;
	const TArray<int32> Sizes = { 300000, 300000, 200000, 300000, 100, 299999, 600000 };
	for (int32 Index = 0; Index < Sizes.Num(); ++Index)
	{
		TCollected<TempoSensors::LabelImage> Collected;
		const FLabelImageRequest Request = TempoSensorsProto::MakeMeasurementRequest(TempoSensors::LabelImageRequest(), Collected.MakeDelegate());
		const TUniquePtr<FTempoLabelImage> Image = Request.MakeMeasurement();
		FMemory::Memset(Image->Allocate(Sizes[Index]), static_cast<uint8>(Index + 1), Sizes[Index]);
		Request.Respond(*Image, FTempoMeasurementStatus());
		Responses.Add(Collected.Response);
	}
	for (int32 Index = 0; Index < Sizes.Num(); ++Index)
	{
		TestTrue(TEXT("its own bytes"), Responses[Index].data() == std::string(Sizes[Index], static_cast<char>(Index + 1)));
	}
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FTempoProtoErrorTest,
	"Tempo.Sensors.ProtoMeasurements.Errors", TempoProtoMeasurementsTestFlags)
bool FTempoProtoErrorTest::RunTest(const FString& Parameters)
{
	TCollected<TempoSensors::VideoFrame> Collected;
	TempoSensors::VideoRequest ProtoRequest;
	ProtoRequest.set_bitrate_kbps(1234);
	ProtoRequest.set_keyframe_interval(5);
	ProtoRequest.set_profile(TempoSensors::H264Profile::H264_HIGH);
	const FVideoRequest Request = TempoSensorsProto::MakeMeasurementRequest(ProtoRequest, Collected.MakeDelegate());
	TestEqual(TEXT("bitrate"), static_cast<int32>(Request.Settings.BitrateKbps), 1234);
	TestEqual(TEXT("keyframe interval"), static_cast<int32>(Request.Settings.KeyframeInterval), 5);
	TestTrue(TEXT("profile"), Request.Settings.H264Profile == ETempoH264Profile::High);

	// A sensor with nothing to send passes a plain measurement, not one the factory made.
	const TPair<ETempoMeasurementError, grpc::StatusCode> Cases[] = {
		{ ETempoMeasurementError::Unsupported, grpc::StatusCode::UNIMPLEMENTED },
		{ ETempoMeasurementError::FailedPrecondition, grpc::StatusCode::FAILED_PRECONDITION },
		{ ETempoMeasurementError::Unavailable, grpc::StatusCode::UNAVAILABLE },
	};
	for (const TPair<ETempoMeasurementError, grpc::StatusCode>& Case : Cases)
	{
		Request.Respond(FTempoVideoFrame(), FTempoMeasurementStatus{ Case.Key, TEXT("why") });
		TestTrue(TEXT("status code"), Collected.Status.error_code() == Case.Value);
		TestTrue(TEXT("status message"), Collected.Status.error_message() == "why");
	}
	TestEqual(TEXT("every case was answered"), Collected.Num, 3);

	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FTempoProtoLidarSegmentTest,
	"Tempo.Sensors.ProtoMeasurements.LidarSegment", TempoProtoMeasurementsTestFlags)
bool FTempoProtoLidarSegmentTest::RunTest(const FString& Parameters)
{
	TCollected<TempoSensors::LidarScanSegment> Collected;
	TempoSensors::LidarScanRequest ProtoRequest;
	ProtoRequest.set_exclude_labels(true);
	const FLidarScanRequest Request = TempoSensorsProto::MakeMeasurementRequest(ProtoRequest, Collected.MakeDelegate());
	TestTrue(TEXT("exclude labels"), Request.bExcludeLabels);
	TestFalse(TEXT("include color"), Request.bIncludeColor);

	const TUniquePtr<FTempoLidarSegment> Segment = Request.MakeMeasurement();
	Segment->ScanCount = 3;
	Segment->HorizontalBeams = 1;
	Segment->VerticalBeams = 2;
	Segment->AzimuthRange = FFloatInterval(-0.5f, 0.5f);
	float* const Distances = Segment->Allocate<float>(ETempoLidarField::Distances, 2);
	Distances[0] = 1.0f;
	Distances[1] = 2.0f;
	TestTrue(TEXT("a field reads back"), Segment->Get<float>(ETempoLidarField::Distances) == Distances);
	TestTrue(TEXT("one never written is null"), Segment->Get<uint32>(ETempoLidarField::Labels) == nullptr);
	Request.Respond(*Segment, FTempoMeasurementStatus());

	TestEqual(TEXT("scan count"), static_cast<int32>(Collected.Response.scan_count()), 3);
	TestEqual(TEXT("distance bytes"), static_cast<int32>(Collected.Response.distances_m().size()), 8);
	TestTrue(TEXT("distances"), FMemory::Memcmp(Collected.Response.distances_m().data(), Distances, 8) == 0);
	TestEqual(TEXT("azimuth range"), Collected.Response.azimuth_range_rad().max(), 0.5f, 1e-6f);
	TestTrue(TEXT("no labels"), Collected.Response.labels().empty());
	TestTrue(TEXT("no color, so no encoding"), Collected.Response.color_encoding() == TempoSensors::ColorEncoding::CE_UNKNOWN);

	return true;
}

#endif // WITH_DEV_AUTOMATION_TESTS
