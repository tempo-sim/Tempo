// Copyright Tempo Simulation, LLC. All Rights Reserved

#include "TempoActorLabeler.h"
#include "TempoSensorsSettings.h"

#include "TempoSensors/Labels.grpc.pb.h"

#include "Components/StaticMeshComponent.h"
#include "Engine/Engine.h"
#include "Engine/StaticMesh.h"
#include "Engine/StaticMeshActor.h"
#include "Engine/World.h"
#include "Misc/AutomationTest.h"
#include "Misc/ScopeExit.h"

#if WITH_DEV_AUTOMATION_TESTS

// A project need not have a label table. Its API-assigned labels must still reach the stencil.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FTempoActorLabelerWithoutTableTest,
	"Tempo.Sensors.Labels.OverridesWithoutTable",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FTempoActorLabelerWithoutTableTest::RunTest(const FString& Parameters)
{
	// Take the host project's table away for the test.
	UTempoSensorsSettings* Settings = GetMutableDefault<UTempoSensorsSettings>();
	const FSoftObjectProperty* TableProperty = FindFProperty<FSoftObjectProperty>(UTempoSensorsSettings::StaticClass(), TEXT("SemanticLabelTable"));
	if (!TestNotNull(TEXT("SemanticLabelTable setting"), TableProperty))
	{
		return false;
	}
	const FSoftObjectPtr ConfiguredTable = TableProperty->GetPropertyValue_InContainer(Settings);
	TableProperty->SetPropertyValue_InContainer(Settings, FSoftObjectPtr());
	ON_SCOPE_EXIT
	{
		TableProperty->SetPropertyValue_InContainer(Settings, ConfiguredTable);
	};
	if (!TestNull(TEXT("Active label table"), Settings->GetSemanticLabelTable().Get()))
	{
		return false;
	}

	UWorld* World = UWorld::CreateWorld(EWorldType::Game, /*bInformEngineOfWorld=*/false);
	FWorldContext& WorldContext = GEngine->CreateNewWorldContext(EWorldType::Game);
	WorldContext.SetCurrentWorld(World);
	ON_SCOPE_EXIT
	{
		GEngine->DestroyWorldContext(World);
		World->DestroyWorld(false);
	};

	UTempoActorLabeler* Labeler = World->GetSubsystem<UTempoActorLabeler>();
	UStaticMesh* Cube = LoadObject<UStaticMesh>(nullptr, TEXT("/Engine/BasicShapes/Cube.Cube"));
	if (!TestNotNull(TEXT("Labeler"), Labeler) || !TestNotNull(TEXT("Cube"), Cube))
	{
		return false;
	}

	// Reported once for the world, however many actors it has.
	AddExpectedError(TEXT("No semantic label table is set"), EAutomationExpectedErrorFlags::Contains, 1);
	Labeler->OnWorldBeginPlay(*World);

	const auto SpawnCube = [World, Cube]
	{
		AStaticMeshActor* Actor = World->SpawnActor<AStaticMeshActor>();
		Actor->SetMobility(EComponentMobility::Movable);
		Actor->GetStaticMeshComponent()->SetStaticMesh(Cube);
		return Actor->GetStaticMeshComponent();
	};
	const auto SetCubeLabel = [this, Labeler, Cube](int32 SemanticId)
	{
		TempoSensors::SetStaticMeshTypeSemanticIdRequest Request;
		Request.set_static_mesh_path(TCHAR_TO_UTF8(*Cube->GetPathName()));
		Request.set_semantic_id(SemanticId);
		bool bSucceeded = false;
		Labeler->HandleSetStaticMeshTypeSemanticId(Request, TResponseDelegate<TempoCore::Empty>::CreateLambda(
			[&bSucceeded](const TempoCore::Empty&, grpc::Status Status) { bSucceeded = Status.ok(); }));
		TestTrue(TEXT("SetStaticMeshTypeSemanticId succeeded"), bSucceeded);
	};

	const UStaticMeshComponent* Before = SpawnCube();
	TestEqual(TEXT("Stencil with no label"), Before->CustomDepthStencilValue, 0);

	// The stencil holds an instance ID or the semantic ID, by the label type: never 0 when labeled.
	SetCubeLabel(7);
	TestTrue(TEXT("A labeled mesh renders custom depth"), Before->bRenderCustomDepth);
	TestNotEqual(TEXT("Stencil of a mesh labeled over the API"), Before->CustomDepthStencilValue, 0);

	const UStaticMeshComponent* After = SpawnCube();
	TestNotEqual(TEXT("Stencil of a mesh spawned after its label was set"), After->CustomDepthStencilValue, 0);

	SetCubeLabel(-1);
	TestEqual(TEXT("Stencil once the label is cleared"), Before->CustomDepthStencilValue, 0);

	return true;
}

#endif // WITH_DEV_AUTOMATION_TESTS
