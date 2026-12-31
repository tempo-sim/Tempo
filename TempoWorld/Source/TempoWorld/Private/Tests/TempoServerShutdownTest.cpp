// Copyright Tempo Simulation, LLC. All Rights Reserved

#include "TempoCoreSettings.h"
#include "TempoServer.h"

#include "TempoWorld/WorldState.grpc.pb.h"

#include "Misc/AutomationTest.h"
#include "UObject/UnrealType.h"

#include <chrono>

// Tests that the Tempo gRPC server shuts down, by restarting the editor's own as a changed server setting does.
// Here rather than in TempoCore because TempoCore has no streaming RPC. No world and no RHI:
//   Scripts/Test.sh Tempo.Core.Server
// If the server's shutdown deadlocks, so does this test: it runs on the game thread, as the shutdown must.

#if WITH_DEV_AUTOMATION_TESTS && WITH_EDITOR

namespace
{
	// Restarts the server on Port, through the settings change that does so in the editor.
	void RestartServerOnPort(int32 Port)
	{
		UTempoCoreSettings* Settings = GetMutableDefault<UTempoCoreSettings>();
		FIntProperty* PortProperty = FindFProperty<FIntProperty>(
			UTempoCoreSettings::StaticClass(), UTempoCoreSettings::GetServerPortMemberName());
		check(PortProperty);
		PortProperty->SetPropertyValue_InContainer(Settings, Port);
		FPropertyChangedEvent Event(PortProperty);
		Settings->PostEditChangeProperty(Event);
	}

	std::shared_ptr<grpc::Channel> ConnectToServer(int32 Port, int32 TimeoutSeconds = 10)
	{
		const std::shared_ptr<grpc::Channel> Channel = grpc::CreateChannel(
			TCHAR_TO_UTF8(*FString::Printf(TEXT("127.0.0.1:%d"), Port)), grpc::InsecureChannelCredentials());
		return Channel->WaitForConnected(std::chrono::system_clock::now() + std::chrono::seconds(TimeoutSeconds)) ? Channel : nullptr;
	}
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FTempoServerShutdownTest, "Tempo.Core.Server.Shutdown",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FTempoServerShutdownTest::RunTest(const FString& Parameters)
{
	const UTempoCoreSettings* Settings = GetDefault<UTempoCoreSettings>();
	if (Settings->GetServerTransport() != EServerTransport::Tcp)
	{
		AddInfo(TEXT("Skipped: the server is not on the Tcp transport."));
		return true;
	}

	const int32 OriginalPort = Settings->GetServerPort();
	// Away from the default, which another sim on this machine may hold.
	const int32 TestPort = 20000 + FPlatformProcess::GetCurrentProcessId() % 20000;

	// Twice, so that the second shuts down a server the first is known to have started.
	RestartServerOnPort(TestPort);
	RestartServerOnPort(TestPort);

	if (const std::shared_ptr<grpc::Channel> Channel = ConnectToServer(TestPort))
	{
		// A streaming request the server has received and not yet handled: nothing ticks it during this test.
		const std::unique_ptr<TempoWorld::WorldStateService::Stub> Stub = TempoWorld::WorldStateService::NewStub(Channel);
		grpc::ClientContext Context;
		Context.set_deadline(std::chrono::system_clock::now() + std::chrono::seconds(30));
		const std::unique_ptr<grpc::ClientReader<TempoWorld::ActorState>> Reader =
			Stub->StreamActorState(&Context, TempoWorld::ActorStateRequest());
		FPlatformProcess::Sleep(0.5f);

		RestartServerOnPort(TestPort);

		TempoWorld::ActorState State;
		TestFalse(TEXT("The stream ends with the server"), Reader->Read(&State));
		const grpc::Status Status = Reader->Finish();
		TestFalse(TEXT("The stream ends with an error"), Status.ok());
		TestNotEqual(TEXT("The server ended the stream, not its deadline"),
			static_cast<int32>(Status.error_code()), static_cast<int32>(grpc::StatusCode::DEADLINE_EXCEEDED));

		TestTrue(TEXT("The restarted server accepts a client"), ConnectToServer(TestPort) != nullptr);
	}
	else
	{
		AddError(FString::Printf(TEXT("Could not connect to the server on port %d"), TestPort));
	}

	// Expected below, and possibly from the last restart: another sim on this machine may hold the original port, as
	// it may have when the editor started.
	AddExpectedErrorPlain(TEXT("Could not start Tempo gRPC server"), EAutomationExpectedErrorFlags::Contains, -1);

	// A start that fails because its port is taken must leave the server able to start on another.
	{
		int32 TakenPort = 0;
		grpc::ServerBuilder Builder;
		Builder.AddListeningPort("0.0.0.0:0", grpc::InsecureServerCredentials(), &TakenPort);
		Builder.AddChannelArgument(GRPC_ARG_ALLOW_REUSEPORT, 0);
		const std::unique_ptr<grpc::Server> PortHolder = Builder.BuildAndStart();
		if (TestTrue(TEXT("Another server holds a port"), PortHolder && TakenPort > 0))
		{
			RestartServerOnPort(TakenPort);
			TestTrue(TEXT("The server did not start on the old port"), ConnectToServer(TestPort, 1) == nullptr);
			RestartServerOnPort(TestPort);
			TestTrue(TEXT("The server starts after a failed start"), ConnectToServer(TestPort) != nullptr);
		}
	}

	RestartServerOnPort(OriginalPort);
	return true;
}

#endif
