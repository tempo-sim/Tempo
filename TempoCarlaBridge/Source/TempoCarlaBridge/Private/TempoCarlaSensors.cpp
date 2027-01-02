// Copyright Tempo Simulation, LLC. All Rights Reserved

#include "TempoCarlaSensors.h"

#include "TempoCarlaBridge.h"
#include "TempoCarlaComponents.h"
#include "TempoCarlaConversions.h"
#include "TempoCarlaBridgeSettings.h"
#include "TempoCarlaBridgeSubsystem.h"

#include "TempoCarlaMacros.h"
#include "Carla/Sensor/UE4_Overridden/SceneCaptureComponent2D_CARLA.h"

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

	TAutoConsoleVariable<int32> CVarEncodeOnGPU(
		TEXT("Tempo.CarlaBridge.EncodeOnGPU"), 1,
		TEXT("Whether the GPU writes cameras' images as CARLA sends them (1), or the CPU converts them (0). 2 does ")
		TEXT("both from the same capture, sends the GPU's, and logs how they differ."));

	// The two encodings of one image, for the comparison.
	struct FImagePair
	{
		explicit FImagePair(const TCHAR* InName) : Name(InName) {}

		void Add(int32 Index, TConstArrayView<FColor> Image)
		{
			FScopeLock Lock(&Mutex);
			Images[Index] = TArray<FColor>(Image);
			if (Images[0].IsEmpty() || Images[0].Num() != Images[1].Num())
			{
				return;
			}
			int32 NumDifferent = 0;
			int32 Largest = 0;
			for (int32 Pixel = 0; Pixel < Images[0].Num(); ++Pixel)
			{
				const FColor A = Images[0][Pixel];
				const FColor B = Images[1][Pixel];
				if (A != B)
				{
					++NumDifferent;
					const auto Value = [](FColor Color) { return Color.R + (Color.G << 8) + (Color.B << 16); };
					Largest = FMath::Max(Largest, A.A != B.A ? MAX_int32 : FMath::Abs(Value(A) - Value(B)));
				}
			}
			UE_LOG(LogTempoCarlaBridge, Display, TEXT("GPU and CPU %s: %d of %d pixels differ, by at most %d"), Name, NumDifferent, Images[0].Num(), Largest);
		}

		const TCHAR* Name;
		FCriticalSection Mutex;
		TArray<FColor> Images[2];
	};

	TSharedPtr<FImagePair> MakePair(int32 Mode, const TCHAR* Name)
	{
		return Mode == 2 ? MakeShared<FImagePair>(Name) : TSharedPtr<FImagePair>();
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

	// CarlaCapture is what CARLA would have rendered with, or null for it to have no say in the look.
	void BeginCamera(ASensor& Sensor, UTempoCarlaCameraComponent& Camera, const USceneCaptureComponent2D* CarlaCapture, bool bColor)
	{
		if (CarlaCapture)
		{
			Camera.ApplyPostProcess(CarlaCapture->PostProcessSettings);
		}
		if (UTempoCarlaBridgeSubsystem* const Bridge = GetBridge(Sensor))
		{
			Bridge->AddCamera(Sensor, Camera, bColor);
		}
	}

	void EndCamera(const ASensor& Sensor, FTempoCarlaReceiver& Receiver)
	{
		Receiver.Close();
		if (UTempoCarlaBridgeSubsystem* const Bridge = GetBridge(Sensor))
		{
			Bridge->RemoveCamera(Sensor);
		}
	}

	const USceneCaptureComponent2D* GetCarlaCapture(const ASceneCaptureSensor& Sensor)
	{
		return Sensor.ArePostProcessingEffectsEnabled() ? Sensor.GetCaptureComponent() : nullptr;
	}

	// Gives Camera the lens of Sensor, or says why Sensor is left to CARLA.
	bool ConfigureFisheye(const ASceneCaptureSensor_WideAngleLens& Sensor, UTempoCarlaCameraComponent& Camera)
	{
		const TCHAR* const Problem = Camera.Configure(Sensor);
		if (Problem)
		{
			UE_LOG(LogTempoCarlaBridge, Warning, TEXT("%s: CARLA renders this fisheye camera, not Tempo, because %s"), *Sensor.GetName(), Problem);
		}
		return !Problem;
	}

	// The following ask for the image of each kind of camera for this tick. Send is called with its pixels, as
	// CARLA sends them, and the context to send them with. Pixels is only touched inside Receiver->Receive.
	template <typename SendType>
	void RequestColorImage(ASensor& Sensor, UTempoCarlaCameraComponent& Camera, const TSharedRef<FTempoCarlaReceiver>& Receiver, const SendType& Send)
	{
		const int32 Mode = CVarEncodeOnGPU.GetValueOnGameThread();
		const TSharedPtr<FImagePair> Pair = MakePair(Mode, TEXT("color"));
		if (Mode != 0)
		{
			FEncodedImageRequest Request;
			Request.Kind = ETempoEncodedImageKind::Color;
			RequestFrom(Camera, Sensor, Receiver, MoveTemp(Request), [Send, Pair](const FTempoEncodedImage& Image, const FSensorCaptureContext& Context)
			{
				Send(Image.Pixels, Context);
				if (Pair)
				{
					Pair->Add(0, Image.Pixels);
				}
			});
		}
		if (Mode != 1)
		{
			FColorImageRequest Request;
			Request.Format = ETempoColorFormat::BGRA8;
			RequestFrom(Camera, Sensor, Receiver, MoveTemp(Request), [Send, Pair](const FTempoColorImage& Image, const FSensorCaptureContext& Context)
			{
				const TConstArrayView<FColor> Encoded(reinterpret_cast<const FColor*>(Image.GetData()), Image.Width * Image.Height);
				if (Pair)
				{
					Pair->Add(1, Encoded);
				}
				else
				{
					Send(Encoded, Context);
				}
			});
		}
	}

	template <typename SendType>
	void RequestDepthImage(ASensor& Sensor, UTempoCarlaCameraComponent& OwnCamera, const TSharedRef<FTempoCarlaReceiver>& Receiver, TArray<FColor>& Pixels, const SendType& Send)
	{
		const int32 Mode = CVarEncodeOnGPU.GetValueOnGameThread();
		const TSharedPtr<FImagePair> Pair = MakePair(Mode, TEXT("depth"));
		UTempoCarlaCameraComponent& Camera = GetCameraToShare(Sensor, OwnCamera);
		if (Mode != 0)
		{
			FEncodedImageRequest Request;
			Request.Kind = ETempoEncodedImageKind::Depth;
			Request.DepthRangeMeters = TempoCarlaBridge::MaxCarlaDepth;
			RequestFrom(Camera, Sensor, Receiver, MoveTemp(Request), [Send, Pair](const FTempoEncodedImage& Image, const FSensorCaptureContext& Context)
			{
				Send(Image.Pixels, Context);
				if (Pair)
				{
					Pair->Add(0, Image.Pixels);
				}
			});
		}
		if (Mode != 1)
		{
			RequestFrom(Camera, Sensor, Receiver, FDepthImageRequest(), [Send, Pair, &Pixels](const FTempoDepthImage& Image, const FSensorCaptureContext& Context)
			{
				TempoCarlaBridge::EncodeDepthImage(Image.GetDepths(), Image.Width, Image.Height, Pixels);
				const TConstArrayView<FColor> Encoded(Pixels);
				if (Pair)
				{
					Pair->Add(1, Encoded);
				}
				else
				{
					Send(Encoded, Context);
				}
			});
		}
	}

	template <typename SendType>
	void RequestLabelImage(ASensor& Sensor, UTempoCarlaCameraComponent& OwnCamera, const TSharedRef<FTempoCarlaReceiver>& Receiver, TArray<FColor>& Pixels, const SendType& Send)
	{
		UTempoCarlaBridgeSubsystem* const Bridge = GetBridge(Sensor);
		if (!Bridge)
		{
			return;
		}
		Bridge->LabelNewActors();

		const int32 Mode = CVarEncodeOnGPU.GetValueOnGameThread();
		const TSharedPtr<FImagePair> Pair = MakePair(Mode, TEXT("labels"));
		UTempoCarlaCameraComponent& Camera = GetCameraToShare(Sensor, OwnCamera);
		const TStaticArray<uint8, 256> ClassOfLabel = Bridge->GetClassOfLabel();
		if (Mode != 0)
		{
			FEncodedImageRequest Request;
			Request.Kind = ETempoEncodedImageKind::Label;
			Request.LabelMap = ClassOfLabel;
			RequestFrom(Camera, Sensor, Receiver, MoveTemp(Request), [Send, Pair](const FTempoEncodedImage& Image, const FSensorCaptureContext& Context)
			{
				Send(Image.Pixels, Context);
				if (Pair)
				{
					Pair->Add(0, Image.Pixels);
				}
			});
		}
		if (Mode != 1)
		{
			RequestFrom(Camera, Sensor, Receiver, FLabelImageRequest(), [Send, Pair, ClassOfLabel, &Pixels](const FTempoLabelImage& Image, const FSensorCaptureContext& Context)
			{
				TempoCarlaBridge::EncodeLabelImage(Image.GetData(), Image.Width, Image.Height, ClassOfLabel, Pixels);
				const TConstArrayView<FColor> Encoded(Pixels);
				if (Pair)
				{
					Pair->Add(1, Encoded);
				}
				else
				{
					Send(Encoded, Context);
				}
			});
		}
	}

	// A lidar scan being answered, a segment at a time and from any thread.
	struct FPendingScan
	{
		FPendingScan(int32 NumChannels, const TempoCarlaBridge::FLidarSweep& Sweep, const TempoCarlaBridge::FLidarEffects& Effects,
			const TSharedRef<TempoCarlaBridge::FLidarBeamTables>& BeamTables)
			: Builder(NumChannels, Sweep, Effects, BeamTables) {}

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
	BeginCamera(*this, *TempoCamera, GetCarlaCapture(*this), /*bColor=*/true);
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

	RequestColorImage(*this, *TempoCamera, Receiver, [this](TConstArrayView<FColor> Image, const FSensorCaptureContext& Context)
	{
		SendDataToClient(static_cast<ASceneCaptureCamera&>(*this), Image, Context);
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
	BeginCamera(*this, *TempoCamera, GetCarlaCapture(*this), /*bColor=*/false);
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

	RequestDepthImage(*this, *TempoCamera, Receiver, Pixels, [this](TConstArrayView<FColor> Image, const FSensorCaptureContext& Context)
	{
		SendDataToClient(static_cast<ADepthCamera&>(*this), Image, Context);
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
	BeginCamera(*this, *TempoCamera, GetCarlaCapture(*this), /*bColor=*/false);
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

	RequestLabelImage(*this, *TempoCamera, Receiver, Pixels, [this](TConstArrayView<FColor> Image, const FSensorCaptureContext& Context)
	{
		SendDataToClient(static_cast<ASemanticSegmentationCamera&>(*this), Image, Context);
	});
}

// ------------------------------------------------------------------------------------
// Fisheye color camera
// ------------------------------------------------------------------------------------

ATempoCarlaFisheyeCamera::ATempoCarlaFisheyeCamera(const FObjectInitializer& ObjectInitializer)
	: Super(ObjectInitializer)
{
	TempoCamera = CreateTempoSensor<UTempoCarlaCameraComponent>(*this, TEXT("TempoCamera"));
}

void ATempoCarlaFisheyeCamera::Set(const FActorDescription& ActorDescription)
{
	Super::Set(ActorDescription);
	// CARLA calls this before the spawn finishes, so before the component allocates anything.
	bTempoRenders = ConfigureFisheye(*this, *TempoCamera);
}

void ATempoCarlaFisheyeCamera::BeginPlay()
{
	Super::BeginPlay();
	if (!bTempoRenders)
	{
		return;
	}
	// CARLA's faces all have the same settings.
	BeginCamera(*this, *TempoCamera, bEnablePostProcessingEffects ? FaceCaptures[0] : nullptr, /*bColor=*/true);
}

void ATempoCarlaFisheyeCamera::EndPlay(const EEndPlayReason::Type EndPlayReason)
{
	EndCamera(*this, *Receiver);
	Super::EndPlay(EndPlayReason);
}

void ATempoCarlaFisheyeCamera::PostPhysTick(UWorld* World, ELevelTick TickType, float DeltaSeconds)
{
	if (!bTempoRenders)
	{
		Super::PostPhysTick(World, TickType, DeltaSeconds);
		return;
	}
	// Past CARLA's cameras, which would render here.
	ASensor::PostPhysTick(World, TickType, DeltaSeconds);

	if (!FApp::CanEverRender() || !AreClientsListening())
	{
		return;
	}

	RequestColorImage(*this, *TempoCamera, Receiver, [this](TConstArrayView<FColor> Image, const FSensorCaptureContext& Context)
	{
		SendDataToClient(static_cast<ASceneCaptureCamera_WideAngleLens&>(*this), Image, Context);
	});
}

// ------------------------------------------------------------------------------------
// Fisheye depth camera
// ------------------------------------------------------------------------------------

ATempoCarlaFisheyeDepthCamera::ATempoCarlaFisheyeDepthCamera(const FObjectInitializer& ObjectInitializer)
	: Super(ObjectInitializer)
{
	TempoCamera = CreateTempoSensor<UTempoCarlaCameraComponent>(*this, TEXT("TempoCamera"));
}

void ATempoCarlaFisheyeDepthCamera::Set(const FActorDescription& ActorDescription)
{
	Super::Set(ActorDescription);
	// CARLA calls this before the spawn finishes, so before the component allocates anything.
	bTempoRenders = ConfigureFisheye(*this, *TempoCamera);
}

void ATempoCarlaFisheyeDepthCamera::BeginPlay()
{
	Super::BeginPlay();
	if (!bTempoRenders)
	{
		return;
	}
	// CARLA's faces all have the same settings.
	BeginCamera(*this, *TempoCamera, bEnablePostProcessingEffects ? FaceCaptures[0] : nullptr, /*bColor=*/false);
}

void ATempoCarlaFisheyeDepthCamera::EndPlay(const EEndPlayReason::Type EndPlayReason)
{
	EndCamera(*this, *Receiver);
	Super::EndPlay(EndPlayReason);
}

void ATempoCarlaFisheyeDepthCamera::PostPhysTick(UWorld* World, ELevelTick TickType, float DeltaSeconds)
{
	if (!bTempoRenders)
	{
		Super::PostPhysTick(World, TickType, DeltaSeconds);
		return;
	}
	// Past CARLA's cameras, which would render here.
	ASensor::PostPhysTick(World, TickType, DeltaSeconds);

	if (!FApp::CanEverRender() || !AreClientsListening())
	{
		return;
	}

	RequestDepthImage(*this, *TempoCamera, Receiver, Pixels, [this](TConstArrayView<FColor> Image, const FSensorCaptureContext& Context)
	{
		SendDataToClient(static_cast<ADepthCamera_WideAngleLens&>(*this), Image, Context);
	});
}

// ------------------------------------------------------------------------------------
// Fisheye semantic segmentation camera
// ------------------------------------------------------------------------------------

ATempoCarlaFisheyeSemanticSegmentationCamera::ATempoCarlaFisheyeSemanticSegmentationCamera(const FObjectInitializer& ObjectInitializer)
	: Super(ObjectInitializer)
{
	TempoCamera = CreateTempoSensor<UTempoCarlaCameraComponent>(*this, TEXT("TempoCamera"));
}

void ATempoCarlaFisheyeSemanticSegmentationCamera::Set(const FActorDescription& ActorDescription)
{
	Super::Set(ActorDescription);
	// CARLA calls this before the spawn finishes, so before the component allocates anything.
	bTempoRenders = ConfigureFisheye(*this, *TempoCamera);
}

void ATempoCarlaFisheyeSemanticSegmentationCamera::BeginPlay()
{
	Super::BeginPlay();
	if (!bTempoRenders)
	{
		return;
	}
	// CARLA's faces all have the same settings.
	BeginCamera(*this, *TempoCamera, bEnablePostProcessingEffects ? FaceCaptures[0] : nullptr, /*bColor=*/false);
	if (UTempoCarlaBridgeSubsystem* const Bridge = GetBridge(*this))
	{
		Bridge->UseCarlaLabels();
	}
}

void ATempoCarlaFisheyeSemanticSegmentationCamera::EndPlay(const EEndPlayReason::Type EndPlayReason)
{
	EndCamera(*this, *Receiver);
	Super::EndPlay(EndPlayReason);
}

void ATempoCarlaFisheyeSemanticSegmentationCamera::PostPhysTick(UWorld* World, ELevelTick TickType, float DeltaSeconds)
{
	if (!bTempoRenders)
	{
		Super::PostPhysTick(World, TickType, DeltaSeconds);
		return;
	}
	// Past CARLA's cameras, which would render here.
	ASensor::PostPhysTick(World, TickType, DeltaSeconds);

	if (!FApp::CanEverRender() || !AreClientsListening())
	{
		return;
	}

	RequestLabelImage(*this, *TempoCamera, Receiver, Pixels, [this](TConstArrayView<FColor> Image, const FSensorCaptureContext& Context)
	{
		SendDataToClient(static_cast<ASemanticSegmentationCamera_WideAngleLens&>(*this), Image, Context);
	});
}

// ------------------------------------------------------------------------------------
// Lidar
// ------------------------------------------------------------------------------------

ATempoCarlaLidar::ATempoCarlaLidar(const FObjectInitializer& ObjectInitializer)
	: Super(ObjectInitializer)
{
	TempoLidar = CreateTempoSensor<UTempoCarlaLidarComponent>(*this, TEXT("TempoLidar"));
	BeamTables = MakeShared<TempoCarlaBridge::FLidarBeamTables>();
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
		Scan = MakeShared<FPendingScan>(NumChannels, Sweep, Effects, BeamTables.ToSharedRef())](const FTempoLidarSegment& Segment, const FTempoMeasurementStatus& Status)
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
