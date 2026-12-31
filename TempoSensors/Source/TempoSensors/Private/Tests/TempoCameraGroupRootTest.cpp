// Copyright Tempo Simulation, LLC. All Rights Reserved

#include "TempoSensorServiceSubsystem.h"

#include "Components/SceneComponent.h"
#include "Engine/Engine.h"
#include "Engine/World.h"
#include "GameFramework/Actor.h"
#include "Misc/AutomationTest.h"
#include "Misc/ScopeExit.h"

#if WITH_DEV_AUTOMATION_TESTS

// Which cameras may render in one view family: those whose owners share a group root.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FTempoCameraGroupRootTest, "Tempo.Sensors.CameraGrouping.GroupRoot",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::ClientContext | EAutomationTestFlags::EngineFilter)
bool FTempoCameraGroupRootTest::RunTest(const FString& Parameters)
{
	UWorld* World = UWorld::CreateWorld(EWorldType::Game, /*bInformEngineOfWorld=*/false);
	FWorldContext& WorldContext = GEngine->CreateNewWorldContext(EWorldType::Game);
	WorldContext.SetCurrentWorld(World);
	ON_SCOPE_EXIT
	{
		GEngine->DestroyWorldContext(World);
		World->DestroyWorld(/*bInformEngineOfWorld=*/false);
	};

	const auto SpawnActor = [World]
	{
		AActor* Actor = World->SpawnActor<AActor>();
		USceneComponent* Root = NewObject<USceneComponent>(Actor);
		Actor->SetRootComponent(Root);
		Root->RegisterComponent();
		return Actor;
	};
	const auto GroupRoot = [](const AActor* Owner) { return UTempoSensorServiceSubsystem::GetGroupRoot(Owner); };

	AActor* Vehicle = SpawnActor();
	AActor* OtherVehicle = SpawnActor();
	AActor* Mount = SpawnActor();
	AActor* Front = SpawnActor();
	AActor* Rear = SpawnActor();

	TestTrue(TEXT("No owner has no root"), GroupRoot(nullptr) == nullptr);
	TestTrue(TEXT("An actor attached to nothing is its own root"), GroupRoot(Front) == Front);
	TestTrue(TEXT("Actors attached to nothing share no root"), GroupRoot(Front) != GroupRoot(Rear));

	Front->AttachToActor(Vehicle, FAttachmentTransformRules::KeepRelativeTransform);
	Mount->AttachToActor(Vehicle, FAttachmentTransformRules::KeepRelativeTransform);
	Rear->AttachToActor(Mount, FAttachmentTransformRules::KeepRelativeTransform);
	TestTrue(TEXT("An attached actor's root is what it is attached to"), GroupRoot(Front) == Vehicle);
	TestTrue(TEXT("Through any number of attachments"), GroupRoot(Rear) == Vehicle);
	TestTrue(TEXT("The vehicle's own cameras share it"), GroupRoot(Vehicle) == Vehicle);

	Rear->AttachToActor(OtherVehicle, FAttachmentTransformRules::KeepRelativeTransform);
	TestTrue(TEXT("Attached to another vehicle, its root is that one"), GroupRoot(Rear) == OtherVehicle);
	Front->DetachFromActor(FDetachmentTransformRules::KeepRelativeTransform);
	TestTrue(TEXT("Detached, it is its own root again"), GroupRoot(Front) == Front);
	return true;
}

#endif // WITH_DEV_AUTOMATION_TESTS
