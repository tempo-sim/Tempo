// Copyright Tempo Simulation, LLC. All Rights Reserved

using System.IO;
using UnrealBuildTool;

// Depends on TempoSensors and on the host project's CARLA plugin. The settings below follow CARLA's own
// dependent module, CarlaTools: CARLA's headers include LibCarla's, which need exceptions, RTTI, and the
// definitions and include paths CARLA's CMake build writes to *.def files.
public class TempoCarlaBridge : TempoModuleRules
{
	public TempoCarlaBridge(ReadOnlyTargetRules Target) : base(Target)
	{
		PCHUsage = PCHUsageMode.UseExplicitOrSharedPCHs;
		bEnableExceptions = true;
		bUseRTTI = true;
		// CARLA's headers shadow variables, which UE 5.8 makes an error.
		CppCompileWarningSettings.ShadowVariableWarningLevel = WarningLevel.Warning;

		PublicDependencyModuleNames.AddRange(
			new string[]
			{
				"Core",
				"CoreUObject",
				"DeveloperSettings",
				"Engine",
				"TempoCore",
				"TempoSensors",
				"Carla",
			}
		);

		PrivateDependencyModuleNames.AddRange(
			new string[]
			{
				// What CARLA's headers include from the modules CARLA itself depends on only privately.
				"AssetRegistry",
				"Chaos",
				"ChaosVehicles",
				"Foliage",
				"HTTP",
				"ImageWriteQueue",
				"InputCore",
				"Json",
				"JsonUtilities",
				"Landscape",
				"NavigationSystem",
				"PhysicsCore",
				"Slate",
				"SlateCore",
				"StaticMeshDescription",
				"RenderCore",
				"RHI",
			}
		);

		string CarlaModuleDirectory = GetModuleDirectory("Carla");
		// CARLA's headers include each other as "Carla/...".
		PublicIncludePaths.Add(Path.GetFullPath(Path.Combine(CarlaModuleDirectory, "..")));

		string CarlaPluginDirectory = Path.GetFullPath(Path.Combine(CarlaModuleDirectory, "..", ".."));
		PrivateDefinitions.AddRange(ReadDef(CarlaPluginDirectory, "Definitions.def"));
		PublicIncludePaths.AddRange(ReadDef(CarlaPluginDirectory, "Includes.def"));
		PublicAdditionalLibraries.AddRange(ReadDef(CarlaPluginDirectory, "Libraries.def"));

		// Sending on a CARLA sensor's stream reads CARLA's frame counter, which CARLA does not export
		// from its module. Only a monolithic (packaged) build can link it as it is.
		string CarlaEngineHeader = Path.Combine(CarlaModuleDirectory, "Game", "CarlaEngine.h");
		ExternalDependencies.Add(CarlaEngineHeader);
		if (Target.LinkType != TargetLinkType.Monolithic
			&& !File.ReadAllText(CarlaEngineHeader).Contains("static CARLA_API uint64_t FrameCounter;"))
		{
			throw new BuildException("TempoCarlaBridge needs CARLA to export its frame counter. Run Tempo's Scripts/PatchCarla.sh (or .bat), "
				+ "which changes one line of {0}, then build again.", CarlaEngineHeader);
		}
	}

	private string[] ReadDef(string Directory, string FileName)
	{
		string DefPath = Path.Combine(Directory, FileName);
		if (!File.Exists(DefPath))
		{
			throw new BuildException("TempoCarlaBridge: {0} does not exist. CARLA's CMake configure step writes it; build CARLA first.", DefPath);
		}
		FileSystemInfo LinkTarget = new FileInfo(DefPath).ResolveLinkTarget(true);
		ExternalDependencies.Add(LinkTarget != null ? LinkTarget.FullName : DefPath);
		return File.ReadAllText(DefPath).Split(';', System.StringSplitOptions.RemoveEmptyEntries | System.StringSplitOptions.TrimEntries);
	}
}
