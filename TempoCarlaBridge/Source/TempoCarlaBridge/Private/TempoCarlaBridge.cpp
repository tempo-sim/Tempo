// Copyright Tempo Simulation, LLC. All Rights Reserved

#include "TempoCarlaBridge.h"

#include "TempoCoreSettings.h"

#include "TempoCarlaMacros.h"
#include "Carla/Settings/CarlaSettings.h"

#include "CoreGlobals.h"
#include "Misc/CommandLine.h"
#include "Misc/Parse.h"
#include "Modules/ModuleManager.h"

DEFINE_LOG_CATEGORY(LogTempoCarlaBridge);

namespace
{
	// The CARLA port at which Tempo's is the one in its settings.
	constexpr int32 DefaultCarlaPort = 2000;
}

class FTempoCarlaBridgeModule : public IModuleInterface
{
public:
	virtual void StartupModule() override
	{
		// Servers that share a machine each have a CARLA port of their own, so Tempo's follows it, and nobody
		// has to choose a second one. The server starts after every module has loaded, so this is in time. Not
		// in an editor, which might save the change to the project's config.
		int32 CommandLineServerPort;
		if (GIsEditor || FParse::Value(FCommandLine::Get(), TEXT("ServerPort="), CommandLineServerPort))
		{
			return;
		}
		// As CARLA loads them, from its settings files and its command line.
		UCarlaSettings* const CarlaSettings = NewObject<UCarlaSettings>();
		CarlaSettings->LoadSettings();
		UTempoCoreSettings* const TempoSettings = GetMutableDefault<UTempoCoreSettings>();
		TempoSettings->SetServerPort(TempoSettings->GetServerPort() + static_cast<int32>(CarlaSettings->RPCPort) - DefaultCarlaPort);
	}
};

IMPLEMENT_MODULE(FTempoCarlaBridgeModule, TempoCarlaBridge)
