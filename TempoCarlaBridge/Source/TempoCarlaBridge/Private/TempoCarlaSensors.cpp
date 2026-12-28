// Copyright Tempo Simulation, LLC. All Rights Reserved

#include "TempoCarlaSensors.h"

#include "TempoCarlaBridge.h"
#include "TempoCarlaComponents.h"
#include "TempoCarlaConversions.h"
#include "TempoCarlaBridgeSettings.h"
#include "TempoCarlaBridgeSubsystem.h"

#include "TempoActorLabeler.h"
#include "TempoSensorsSettings.h"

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

	UTempoCarlaBridgeSubsystem* GetBridge(const AActor& Sensor)
	{
		return Sensor.GetWorld()->GetSubsystem<UTempoCarlaBridgeSubsystem>();
	}

	// Asks Camera for a measurement of this tick, which Send gets on any thread, if Sensor is still in play.
	template <typename RequestType, typename SendType>
	void RequestFrom(UTempoCarlaCameraComponent& Camera, ASensor& Sensor, const TSharedRef<FTempoCarlaReceiver>& Receiver, RequestType Request, SendType Send)
	{
		using FMeasurement = typename RequestType::FMeasurement;
		Request.Respond = [Receiver, CaptureId = FCaptureId(Sensor), Context = ASensor::MakeCaptureContext(Sensor), Send = MoveTemp(Send)]
			(const FMeasurement& Measurement, const FTempoMeasurementStatus& Status)
		{
			if (CaptureId.Matches(Measurement, Status))
			{
				Receiver->Receive([&] { Send(Measurement, Context); });
			}
		};
		Camera.RequestMeasurement(MoveTemp(Request));
		// Any number of these before the end of the tick make one capture.
		TriggerCapture(Sensor, Camera);
	}

	UTempoCarlaCameraComponent& GetCameraToShare(const AActor& Sensor, UTempoCarlaCameraComponent& Camera)
	{
		const UTempoCarlaBridgeSubsystem* const Bridge = GetBridge(Sensor);
		return Bridge ? Bridge->GetCameraToShare(Camera) : Camera;
	}

	void BeginCamera(ASceneCaptureSensor& Sensor, UTempoCarlaCameraComponent& Camera, bool bColor)
	{
		Camera.ApplyPostProcess(Sensor);
		if (UTempoCarlaBridgeSubsystem* const Bridge = GetBridge(Sensor))
		{
			Bridge->AddCamera(Sensor, Camera, bColor);
		}
	}

	void EndCamera(const ASceneCaptureSensor& Sensor, FTempoCarlaReceiver& Receiver)
	{
		Receiver.Close();
		if (UTempoCarlaBridgeSubsystem* const Bridge = GetBridge(Sensor))
		{
			Bridge->RemoveCamera(Sensor);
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
	BeginCamera(*this, *TempoCamera, /*bColor=*/true);
}

void ATempoCarlaCamera::EndPlay(const EEndPlayReason::Type EndPlayReason)
{
	EndCamera(*this, *Receiver);
	Super::EndPlay(EndPlayReason);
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
	RequestFrom(*TempoCamera, *this, Receiver, MoveTemp(Request), [this](const FTempoColorImage& Image, const FSensorCaptureContext& Context)
	{
		SendDataToClient(static_cast<ASceneCaptureCamera&>(*this),
			TArrayView<const FColor>(reinterpret_cast<const FColor*>(Image.GetData()), Image.Width * Image.Height), Context);
	});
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
	// CARLA calls this before the spawn finishes, so before the component allocates anything.
	TempoCamera->Configure(*this);
}

void ATempoCarlaDepthCamera::BeginPlay()
{
	Super::BeginPlay();
	BeginCamera(*this, *TempoCamera, /*bColor=*/false);
}

void ATempoCarlaDepthCamera::EndPlay(const EEndPlayReason::Type EndPlayReason)
{
	EndCamera(*this, *Receiver);
	Super::EndPlay(EndPlayReason);
}

void ATempoCarlaDepthCamera::PostPhysTick(UWorld* World, ELevelTick TickType, float DeltaSeconds)
{
	// Past CARLA's cameras, which would render here.
	ASensor::PostPhysTick(World, TickType, DeltaSeconds);

	if (!FApp::CanEverRender() || !AreClientsListening())
	{
		return;
	}

	RequestFrom(GetCameraToShare(*this, *TempoCamera), *this, Receiver, FDepthImageRequest(), [this](const FTempoDepthImage& Image, const FSensorCaptureContext& Context)
	{
		TArray<FColor> Pixels;
		TempoCarlaBridge::EncodeDepthImage(Image.GetDepths(), Image.Width, Image.Height, Pixels);
		SendDataToClient(static_cast<ADepthCamera&>(*this), TArrayView<const FColor>(Pixels), Context);
	});
}

// ------------------------------------------------------------------------------------
// Semantic segmentation camera
// ------------------------------------------------------------------------------------

ATempoCarlaSemanticSegmentationCamera::ATempoCarlaSemanticSegmentationCamera(const FObjectInitializer& ObjectInitializer)
	: Super(ObjectInitializer)
{
	TempoCamera = CreateTempoSensor<UTempoCarlaCameraComponent>(*this, TEXT("TempoCamera"));
}

void ATempoCarlaSemanticSegmentationCamera::Set(const FActorDescription& ActorDescription)
{
	Super::Set(ActorDescription);
	// CARLA calls this before the spawn finishes, so before the component allocates anything.
	TempoCamera->Configure(*this);
}

void ATempoCarlaSemanticSegmentationCamera::BeginPlay()
{
	Super::BeginPlay();
	BeginCamera(*this, *TempoCamera, /*bColor=*/false);
	if (UTempoCarlaBridgeSubsystem* const Bridge = GetBridge(*this))
	{
		Bridge->UseCarlaLabels();
	}
}

void ATempoCarlaSemanticSegmentationCamera::EndPlay(const EEndPlayReason::Type EndPlayReason)
{
	EndCamera(*this, *Receiver);
	Super::EndPlay(EndPlayReason);
}

void ATempoCarlaSemanticSegmentationCamera::PostPhysTick(UWorld* World, ELevelTick TickType, float DeltaSeconds)
{
	// Past CARLA's cameras, which would render here.
	ASensor::PostPhysTick(World, TickType, DeltaSeconds);

	if (!FApp::CanEverRender() || !AreClientsListening())
	{
		return;
	}

	if (UTempoCarlaBridgeSubsystem* const Bridge = GetBridge(*this))
	{
		Bridge->LabelNewActors();
	}

	// In the other label modes the image has instance IDs, which these are the classes of.
	TMap<uint8, uint8> ClassOfLabel;
	if (GetDefault<UTempoSensorsSettings>()->GetLabelType() != ELabelType::Semantic)
	{
		if (const UTempoActorLabeler* const Labeler = World->GetSubsystem<UTempoActorLabeler>())
		{
			ClassOfLabel = Labeler->GetInstanceToSemanticIdMap();
		}
		// Never empty, which would mean the labels are classes.
		ClassOfLabel.Add(0, 0);
	}

	RequestFrom(GetCameraToShare(*this, *TempoCamera), *this, Receiver, FLabelImageRequest(),
		[this, ClassOfLabel = MoveTemp(ClassOfLabel)](const FTempoLabelImage& Image, const FSensorCaptureContext& Context)
	{
		TArray<FColor> Pixels;
		TempoCarlaBridge::EncodeLabelImage(Image.GetData(), Image.Width, Image.Height, ClassOfLabel, Pixels);
		SendDataToClient(static_cast<ASemanticSegmentationCamera&>(*this), TArrayView<const FColor>(Pixels), Context);
	});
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
