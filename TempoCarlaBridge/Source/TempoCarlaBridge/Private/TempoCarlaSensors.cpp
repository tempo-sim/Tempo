// Copyright Tempo Simulation, LLC. All Rights Reserved

#include "TempoCarlaSensors.h"

#include "TempoCarlaBridge.h"
#include "TempoCarlaComponents.h"
#include "TempoCarlaConversions.h"
#include "TempoCarlaBridgeSettings.h"
#include "TempoCarlaBridgeSubsystem.h"

#include "Engine/World.h"
#include "Misc/App.h"
#include "Misc/ScopeLock.h"

#include <vector>

namespace
{
	// Which capture a request is for. A request made before a capture is normally answered by that
	// capture, but by the next one if that capture was dropped. That one has a request of its own, and
	// would be sent twice, once as a frame it is not.
	struct FCaptureId
	{
		explicit FCaptureId(const AActor& Sensor) : CaptureTime(Sensor.GetWorld()->GetTimeSeconds()) {}

		bool Matches(const FTempoMeasurement& Measurement, const FTempoMeasurementStatus& Status) const
		{
			if (!Status.IsOk())
			{
				UE_LOG(LogTempoCarlaBridge, Warning, TEXT("Dropped a frame: %s"), *Status.Message);
				return false;
			}
			return FMath::IsNearlyEqual(Measurement.Header.CaptureTime, CaptureTime, 1e-6);
		}

		// World time does not advance between a sensor's tick and the capture at the end of the same world tick.
		double CaptureTime;
	};

	void TriggerCapture(ASensor& Sensor, UTempoSceneCaptureComponent2D& TempoSensor)
	{
		TempoSensor.TriggerCapture();
		if (UTempoCarlaBridgeSubsystem* const Subsystem = Sensor.GetWorld()->GetSubsystem<UTempoCarlaBridgeSubsystem>())
		{
			Subsystem->OnCaptureTriggered(Sensor);
		}
	}

	// A lidar scan being answered, a segment at a time and from any thread.
	struct FPendingScan
	{
		FPendingScan(int32 NumChannels, const TempoCarlaBridge::FLidarSweep& Sweep, const TempoCarlaBridge::FLidarEffects& Effects)
			: Builder(NumChannels, Sweep, Effects) {}

		FCriticalSection Mutex;
		TempoCarlaBridge::FLidarSweepBuilder Builder;
	};

	template <typename ComponentType>
	ComponentType* CreateTempoSensor(AActor& Sensor, const TCHAR* Name)
	{
		ComponentType* const Component = Sensor.CreateDefaultSubobject<ComponentType>(Name);
		Component->SetupAttachment(Sensor.GetRootComponent());
		return Component;
	}
}

// ------------------------------------------------------------------------------------
// Color camera
// ------------------------------------------------------------------------------------

ATempoCarlaCamera::ATempoCarlaCamera(const FObjectInitializer& ObjectInitializer)
	: Super(ObjectInitializer)
{
	TempoCamera = CreateTempoSensor<UTempoCarlaCameraComponent>(*this, TEXT("TempoCamera"));
}

void ATempoCarlaCamera::Set(const FActorDescription& ActorDescription)
{
	Super::Set(ActorDescription);
	// CARLA calls this before the spawn finishes, so before the component allocates anything.
	TempoCamera->Configure(*this);
}

void ATempoCarlaCamera::BeginPlay()
{
	Super::BeginPlay();
	TempoCamera->ApplyPostProcess(*this);
}

void ATempoCarlaCamera::PostPhysTick(UWorld* World, ELevelTick TickType, float DeltaSeconds)
{
	// Past CARLA's cameras, which would render here.
	ASensor::PostPhysTick(World, TickType, DeltaSeconds);

	if (!FApp::CanEverRender() || !AreClientsListening())
	{
		return;
	}

	FColorImageRequest Request;
	Request.Format = ETempoColorFormat::BGRA8;
	// Responses can come on a worker thread. The component waits for them as it ends play, which is before
	// CARLA closes the sensor's stream, so this and the stream outlive them.
	Request.Respond = [this, CaptureId = FCaptureId(*this), Context = MakeCaptureContext(*this)](const FTempoColorImage& Image, const FTempoMeasurementStatus& Status)
	{
		if (CaptureId.Matches(Image, Status))
		{
			SendDataToClient(static_cast<ASceneCaptureCamera&>(*this),
				TArrayView<const FColor>(reinterpret_cast<const FColor*>(Image.GetData()), Image.Width * Image.Height), Context);
		}
	};
	TempoCamera->RequestMeasurement(MoveTemp(Request));
	TriggerCapture(*this, *TempoCamera);
}

// ------------------------------------------------------------------------------------
// Depth camera
// ------------------------------------------------------------------------------------

ATempoCarlaDepthCamera::ATempoCarlaDepthCamera(const FObjectInitializer& ObjectInitializer)
	: Super(ObjectInitializer)
{
	TempoCamera = CreateTempoSensor<UTempoCarlaCameraComponent>(*this, TEXT("TempoCamera"));
}

void ATempoCarlaDepthCamera::Set(const FActorDescription& ActorDescription)
{
	Super::Set(ActorDescription);
	TempoCamera->Configure(*this);
}

void ATempoCarlaDepthCamera::BeginPlay()
{
	Super::BeginPlay();
	TempoCamera->ApplyPostProcess(*this);
}

void ATempoCarlaDepthCamera::PostPhysTick(UWorld* World, ELevelTick TickType, float DeltaSeconds)
{
	ASensor::PostPhysTick(World, TickType, DeltaSeconds);

	if (!FApp::CanEverRender() || !AreClientsListening())
	{
		return;
	}

	FDepthImageRequest Request;
	Request.Respond = [this, CaptureId = FCaptureId(*this), Context = MakeCaptureContext(*this)](const FTempoDepthImage& Image, const FTempoMeasurementStatus& Status)
	{
		if (CaptureId.Matches(Image, Status))
		{
			TArray<FColor> Pixels;
			TempoCarlaBridge::EncodeDepthImage(Image.GetDepths(), Image.Width, Image.Height, Pixels);
			SendDataToClient(static_cast<ADepthCamera&>(*this), TArrayView<const FColor>(Pixels), Context);
		}
	};
	TempoCamera->RequestMeasurement(MoveTemp(Request));
	TriggerCapture(*this, *TempoCamera);
}

// ------------------------------------------------------------------------------------
// Lidar
// ------------------------------------------------------------------------------------

ATempoCarlaLidar::ATempoCarlaLidar(const FObjectInitializer& ObjectInitializer)
	: Super(ObjectInitializer)
{
	TempoLidar = CreateTempoSensor<UTempoCarlaLidarComponent>(*this, TEXT("TempoLidar"));
}

void ATempoCarlaLidar::Set(const FActorDescription& ActorDescription)
{
	// Reads the attributes and calls the other Set.
	Super::Set(ActorDescription);
}

void ATempoCarlaLidar::Set(const FLidarDescription& LidarDescription)
{
	Super::Set(LidarDescription);
	// "embree" would have CARLA keep an Embree copy of the world up to date for this sensor.
	Description.RayBackend = TEXT("chaos");
	TempoLidar->Configure(Description);
}

void ATempoCarlaLidar::SkipSimulation(const float DeltaTime)
{
	// The lidar turns whether or not anyone is listening.
	SweepStart = TempoCarlaBridge::FLidarSweep::Make(SweepStart, Description.RotationFrequency, Description.HorizontalFov, DeltaTime).GetEnd();
}

void ATempoCarlaLidar::SendData(const float DeltaTime)
{
	const TempoCarlaBridge::FLidarSweep Sweep = TempoCarlaBridge::FLidarSweep::Make(SweepStart, Description.RotationFrequency, Description.HorizontalFov, DeltaTime);
	SweepStart = Sweep.GetEnd();

	if (!FApp::CanEverRender() || !AreClientsListening())
	{
		return;
	}

	const FSensorCaptureContext Context = MakeCaptureContext(*this);

	TempoCarlaBridge::FLidarEffects Effects;
	Effects.bUseCarlaIntensity = GetDefault<UTempoCarlaBridgeSettings>()->GetUseCarlaIntensity();
	Effects.AtmosphereAttenuationRate = Description.AtmospAttenRate;
	Effects.DropOffGeneralRate = Description.DropOffGenRate;
	Effects.DropOffIntensityLimit = Description.DropOffIntensityLimit;
	Effects.DropOffAtZeroIntensity = Description.DropOffAtZeroIntensity;
	Effects.NoiseStdDev = Description.NoiseStdDev;
	Effects.Seed = static_cast<int32>(HashCombine(GetTypeHash(Seed), GetTypeHash(static_cast<uint64>(Context.FrameIndex))));

	const uint32 NumChannels = Description.Channels;
	const float EndAngle = static_cast<float>(FMath::DegreesToRadians(SweepStart));

	FLidarScanRequest Request;
	Request.bExcludeLabels = true;
	// CARLA's intensity is worked out from the distance.
	Request.bExcludeReflectivities = Effects.bUseCarlaIntensity;
	Request.Respond = [this, CaptureId = FCaptureId(*this), Context, NumChannels, EndAngle,
		Scan = MakeShared<FPendingScan>(NumChannels, Sweep, Effects)](const FTempoLidarSegment& Segment, const FTempoMeasurementStatus& Status)
	{
		if (!CaptureId.Matches(Segment, Status))
		{
			return;
		}
		FScopeLock Lock(&Scan->Mutex);
		if (!Scan->Builder.AddSegment(Segment))
		{
			return;
		}

		using FDetection = carla::sensor::data::LidarDetection;
		static_assert(sizeof(FDetection) == sizeof(TempoCarlaBridge::FLidarPoint), "A lidar detection is x, y, z, intensity");
		const TArray<TArray<TempoCarlaBridge::FLidarPoint>> Points = Scan->Builder.Finish();
		std::vector<uint32_t> PointsPerChannel;
		for (const TArray<TempoCarlaBridge::FLidarPoint>& Channel : Points)
		{
			PointsPerChannel.push_back(static_cast<uint32_t>(Channel.Num()));
		}
		carla::sensor::data::LidarData Data(NumChannels);
		Data.SetHorizontalAngle(EndAngle);
		Data.ResetMemory(PointsPerChannel);
		for (const TArray<TempoCarlaBridge::FLidarPoint>& Channel : Points)
		{
			const FDetection* const First = reinterpret_cast<const FDetection*>(Channel.GetData());
			Data.WritePoints(std::vector<FDetection>(First, First + Channel.Num()));
		}
		Data.WriteChannelCount(PointsPerChannel);

		// As ASensor::SendDataToClient, which only takes arrays of elements: the stream stamps a message
		// with the present, and this was captured earlier.
		ARayCastLidar& Self = *this;
		auto DataStream = GetDataStream(Self);
		DataStream.SetFrameNumber(Context.FrameIndex);
		DataStream.SetTimestamp(Context.Timestamp);
		DataStream.SetTransform(Context.Transform);
		DataStream.SerializeAndSend(Self, Data, DataStream.PopBufferFromPool());
	};
	TempoLidar->RequestMeasurement(MoveTemp(Request));
	TriggerCapture(*this, *TempoLidar);
}
