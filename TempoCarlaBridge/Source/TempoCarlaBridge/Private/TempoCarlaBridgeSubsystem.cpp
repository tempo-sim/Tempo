// Copyright Tempo Simulation, LLC. All Rights Reserved

#include "TempoCarlaBridgeSubsystem.h"

#include "TempoCarlaBridge.h"
#include "TempoCarlaComponents.h"
#include "TempoCarlaSensorFactory.h"
#include "TempoCarlaBridgeSettings.h"

#include "TempoActorLabeler.h"
#include "TempoLabelTypes.h"
#include "TempoSensorServiceSubsystem.h"
#include "TempoSensorsSettings.h"

#include "TempoCarlaMacros.h"
#include "Carla/Actor/ActorDispatcher.h"
#include "Carla/Game/CarlaEpisode.h"
#include "Carla/Game/CarlaGameModeBase.h"
#include "Carla/Game/Tagger.h"
#include "Carla/Sensor/SceneCaptureSensor.h"

#include "Engine/DataTable.h"
#include "Engine/Level.h"
#include "Engine/World.h"

namespace
{
	// What the label table gives everything CARLA has no class for, so that it can be told from where there
	// is nothing at all. CARLA sends 0 for the first, and Sky for the second.
	constexpr uint8 UnclassifiedLabel = static_cast<uint8>(carla::rpc::CityObjectLabel::Rock) + 1;

	bool HasInstanceIds()
	{
		return GetDefault<UTempoSensorsSettings>()->GetLabelType() != ELabelType::Semantic;
	}
}

void UTempoCarlaBridgeSubsystem::OnWorldBeginPlay(UWorld& InWorld)
{
	Super::OnWorldBeginPlay(InWorld);

	// This runs after CARLA's game mode has registered its own sensors, and before it opens the episode
	// to clients, so they never see a list without Tempo's.
	const ACarlaGameModeBase* const GameMode = InWorld.GetAuthGameMode<ACarlaGameModeBase>();
	if (!GameMode)
	{
		UE_LOG(LogTempoCarlaBridge, Log, TEXT("%s has no CARLA game mode; not adding Tempo's sensors"), *InWorld.GetName());
		return;
	}

	SensorFactory = InWorld.SpawnActor<ATempoCarlaSensorFactory>();
	if (!SensorFactory)
	{
		UE_LOG(LogTempoCarlaBridge, Error, TEXT("Failed to spawn the sensor factory; not adding Tempo's sensors"));
		return;
	}
	// What the episode's own RegisterActorFactory does, which is private to CARLA's game modes.
	const FObjectProperty* const DispatcherProperty = FindFProperty<FObjectProperty>(UCarlaEpisode::StaticClass(), TEXT("ActorDispatcher"));
	UActorDispatcher* const Dispatcher = DispatcherProperty
		? Cast<UActorDispatcher>(DispatcherProperty->GetObjectPropertyValue_InContainer(&GameMode->GetCarlaEpisode())) : nullptr;
	if (!Dispatcher)
	{
		UE_LOG(LogTempoCarlaBridge, Error, TEXT("CARLA's episode has no actor dispatcher; not adding Tempo's sensors"));
		return;
	}
	Dispatcher->Bind(*SensorFactory);
	UE_LOG(LogTempoCarlaBridge, Log, TEXT("Added Tempo's sensors to CARLA%s"),
		GetDefault<UTempoCarlaBridgeSettings>()->GetReplaceCarlaSensors() ? TEXT(", in place of its own rgb, depth, semantic_segmentation and ray_cast") : TEXT(""));

	if (UTempoSensorServiceSubsystem* const Sensors = InWorld.GetSubsystem<UTempoSensorServiceSubsystem>())
	{
		Sensors->OnCapturesSubmitted.AddUObject(this, &UTempoCarlaBridgeSubsystem::OnCapturesSubmitted);
	}
}

void UTempoCarlaBridgeSubsystem::OnCaptureTriggered(const ASensor& Sensor)
{
	bFlushNextCaptures |= Sensor.GetEpisode().GetSettings().bSynchronousMode;
}

void UTempoCarlaBridgeSubsystem::AddCamera(ASceneCaptureSensor& Sensor, UTempoCarlaCameraComponent& Camera, bool bColor)
{
	Cameras.Add({ &Sensor, &Camera, bColor });
}

void UTempoCarlaBridgeSubsystem::RemoveCamera(const ASceneCaptureSensor& Sensor)
{
	Cameras.RemoveAll([&Sensor](const FCamera& Camera) { return Camera.Sensor.Get(/*bEvenIfPendingKill=*/true) == &Sensor; });
}

UTempoCarlaCameraComponent& UTempoCarlaBridgeSubsystem::GetCameraToShare(UTempoCarlaCameraComponent& Camera) const
{
	if (!GetDefault<UTempoCarlaBridgeSettings>()->GetShareCameraRenders())
	{
		return Camera;
	}
	// The first color camera, or else the first camera, so that every sensor in the same place gets the
	// same answer. One nobody listens to may be there for something else, with settings that cost more.
	UTempoCarlaCameraComponent* First = nullptr;
	for (const FCamera& Other : Cameras)
	{
		UTempoCarlaCameraComponent* const Component = Other.Component.Get();
		ASceneCaptureSensor* const Sensor = Other.Sensor.Get();
		if (!Component || !Sensor || !Sensor->AreClientsListening() || !Component->SeesSameAs(Camera))
		{
			continue;
		}
		if (Other.bColor)
		{
			return *Component;
		}
		if (!First)
		{
			First = Component;
		}
	}
	return First ? *First : Camera;
}

void UTempoCarlaBridgeSubsystem::UseCarlaLabels()
{
	if (bUsesCarlaLabels || !GetDefault<UTempoCarlaBridgeSettings>()->GetUseCarlaLabels())
	{
		return;
	}
	bUsesCarlaLabels = true;

	using ELabel = carla::rpc::CityObjectLabel;
	UDataTable* const Table = NewObject<UDataTable>(GetTransientPackage(), NAME_None, RF_Transient);
	Table->RowStruct = FSemanticLabel::StaticStruct();
	Table->AddRow(GNoLabelRowName, FSemanticLabel());
	for (int32 Id = 1; Id <= static_cast<int32>(ELabel::Rock); ++Id)
	{
		const ELabel Label = static_cast<ELabel>(Id);
		const FName Tag(*ATagger::GetTagAsString(Label));
		FSemanticLabel Row;
		Row.Label = Id;
		Row.bPanopticInstanced = ATagger::IsThing(Label);
		Row.ComponentTags.Add(Tag);
		Table->AddRow(Tag, Row);
	}
	// Not with instance IDs, of which there are too few to give one to every actor.
	if (!HasInstanceIds())
	{
		FSemanticLabel Row;
		Row.Label = UnclassifiedLabel;
		Row.ActorTypes.Add(AActor::StaticClass());
		Table->AddRow(TEXT("Unclassified"), Row);
	}
	UE_LOG(LogTempoCarlaBridge, Log, TEXT("Labeling the world with CARLA's classes"));
	// Labels everything there is.
	GetMutableDefault<UTempoSensorsSettings>()->SetRuntimeSemanticLabelTable(Table);

	GetWorld()->AddOnActorSpawnedHandler(FOnActorSpawned::FDelegate::CreateWeakLambda(this, [this](AActor* Actor)
	{
		NewActors.Add(Actor);
	}));
	FWorldDelegates::LevelAddedToWorld.AddWeakLambda(this, [this](ULevel* Level, UWorld* World)
	{
		if (Level && World == GetWorld())
		{
			for (AActor* const Actor : Level->Actors)
			{
				NewActors.Add(Actor);
			}
		}
	});
}

TStaticArray<uint8, 256> UTempoCarlaBridgeSubsystem::GetClassOfLabel() const
{
	TStaticArray<uint8, 256> ClassOfLabel;
	const bool bInstanceIds = HasInstanceIds();
	for (int32 Label = 0; Label < 256; ++Label)
	{
		ClassOfLabel[Label] = bInstanceIds ? 0 : static_cast<uint8>(Label);
	}
	if (bInstanceIds)
	{
		if (const UTempoActorLabeler* const Labeler = GetWorld()->GetSubsystem<UTempoActorLabeler>())
		{
			for (const auto& [InstanceId, SemanticId] : Labeler->GetInstanceToSemanticIdMap())
			{
				ClassOfLabel[InstanceId] = SemanticId;
			}
		}
	}
	if (bUsesCarlaLabels)
	{
		ClassOfLabel[0] = static_cast<uint8>(carla::rpc::CityObjectLabel::Sky);
		if (!bInstanceIds)
		{
			ClassOfLabel[UnclassifiedLabel] = 0;
		}
	}
	return ClassOfLabel;
}

void UTempoCarlaBridgeSubsystem::LabelNewActors()
{
	if (NewActors.IsEmpty())
	{
		return;
	}
	const TArray<TWeakObjectPtr<AActor>> Actors = MoveTemp(NewActors);
	NewActors.Reset();
	if (UTempoActorLabeler* const Labeler = GetWorld()->GetSubsystem<UTempoActorLabeler>())
	{
		for (const TWeakObjectPtr<AActor>& Actor : Actors)
		{
			if (Actor.IsValid())
			{
				Labeler->OnComponentTagsChanged(Actor.Get());
			}
		}
	}
}

void UTempoCarlaBridgeSubsystem::OnCapturesSubmitted()
{
	// Also when no camera asked, so that the list does not grow.
	LabelNewActors();

	if (!bFlushNextCaptures)
	{
		return;
	}
	bFlushNextCaptures = false;

	// A synchronous client waits for this tick's data before it sends the next tick, and CARLA holds the
	// game thread at the start of that tick until it does. Nothing would send the data meanwhile.
	GetWorld()->GetSubsystem<UTempoSensorServiceSubsystem>()->FlushMeasurements();
}
