// Copyright Tempo Simulation, LLC. All Rights Reserved

#include "TempoCarlaBridge.h"

#include "TempoCoreSettings.h"

#include "CoreGlobals.h"
#include "Modules/ModuleManager.h"

DEFINE_LOG_CATEGORY(LogTempoCarlaBridge);

class FTempoCarlaBridgeModule : public IModuleInterface
{
public:
	virtual void StartupModule() override
	{
		// By default a packaged, headless sim exits if Tempo's server can't have its port. This one has
		// CARLA's clients to serve, and CARLA users run several servers on a machine, each with its own
		// CARLA port. The server starts after every module has loaded, so this is in time. An editor
		// never exits, and might save the change to the project's config.
		if (!GIsEditor)
		{
			GetMutableDefault<UTempoCoreSettings>()->SetExitOnServerStartFailure(false);
		}
	}
};

IMPLEMENT_MODULE(FTempoCarlaBridgeModule, TempoCarlaBridge)
