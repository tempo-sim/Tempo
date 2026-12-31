// Copyright Tempo Simulation, LLC. All Rights Reserved.

using Microsoft.Extensions.Logging;
using System.Diagnostics;
using System.IO;
using UnrealBuildTool;

public class TempoAgentsEditor : TempoModuleRules
{
	public TempoAgentsEditor(ReadOnlyTargetRules Target) : base(Target)
	{
		PCHUsage = ModuleRules.PCHUsageMode.UseExplicitOrSharedPCHs;

		PublicIncludePaths.AddRange(
			new string[]
			{
			}
			);


		PrivateIncludePaths.AddRange(
			new string[]
			{
			}
			);


		PublicDependencyModuleNames.AddRange(
			new string[]
			{
				"Core",
				"Engine",
			}
			);


		PrivateDependencyModuleNames.AddRange(
			new string[]
			{
				// Unreal
				"CoreUObject",
				"DeveloperSettings",
				"EditorFramework",
				"InputCore",
				"Projects",
				"UnrealEd",
				"MassEntity",
				"MassTraffic",
				"Slate",
				"SlateCore",
				"ToolMenus",
				"ZoneGraph",
				// Tempo
				"TempoAgents",
				"TempoCore",
			}
			);

		// UE 5.8 split the core Mass types out of the MassEntity plugin into a new MassCore module.
		if (Target.Version.MajorVersion == 5 && Target.Version.MinorVersion >= 8)
		{
			PrivateDependencyModuleNames.Add("MassCore");
		}

		DynamicallyLoadedModuleNames.AddRange(
			new string[]
			{
			}
			);

		GenerateEngineDerivedSources();
	}

	// The same interpreter TempoCore/Scripts/FindEnginePython.sh finds.
	private string GetEnginePython()
	{
#if UE_5_9_OR_LATER
		// UE 5.9 put the Python version in the path.
		string Platform = BuildHostPlatform.Current.Platform.ToString();
		return EnginePythonLocation.GetInterpreter(Platform)?.FullName ?? "";
#else
		string PythonDirectory = Path.Combine(EngineDirectory, "Binaries", "ThirdParty", "Python3");
		if (BuildHostPlatform.Current.Platform == UnrealTargetPlatform.Win64)
		{
			return Path.Combine(PythonDirectory, "Win64", "python.exe");
		}
		if (BuildHostPlatform.Current.Platform == UnrealTargetPlatform.Mac)
		{
			return Path.Combine(PythonDirectory, "Mac", "bin", "python3");
		}
		return Path.Combine(PythonDirectory, "Linux", "bin", "python3");
#endif
	}

	// Part of this module's source is generated from the engine's (see EngineDerived/README.md).
	// The plugin's pre-build step is what keeps it up to date and fails the build when it cannot be.
	// But UBT skips a pre-build step in the build that first learns of it (one whose cached makefile
	// predates it), and these rules always run before UBT looks for this module's source files, so
	// the sources are also generated here. A failure here only warns: these rules also run where a
	// failure must not end things, such as project file generation.
	private void GenerateEngineDerivedSources()
	{
		string PluginDirectory = Path.GetFullPath(Path.Combine(ModuleDirectory, "..", ".."));
		ProcessStartInfo StartInfo = new ProcessStartInfo
		{
			FileName = GetEnginePython(),
			UseShellExecute = false,
			RedirectStandardOutput = true,
			RedirectStandardError = true,
		};
		StartInfo.ArgumentList.Add(Path.Combine(PluginDirectory, "Content", "Python", "gen_engine_derived.py"));
		StartInfo.ArgumentList.Add(EngineDirectory);
		StartInfo.ArgumentList.Add(PluginDirectory);

		try
		{
			using (Process GenerateProcess = Process.Start(StartInfo))
			{
				// Drain stdout asynchronously so the script can never block on a full pipe while
				// this thread reads stderr to its end.
				GenerateProcess.OutputDataReceived += (Sender, Line) => { };
				GenerateProcess.BeginOutputReadLine();
				string Errors = GenerateProcess.StandardError.ReadToEnd();
				GenerateProcess.WaitForExit();
				if (GenerateProcess.ExitCode != 0)
				{
					Logger.LogWarning("Generating TempoAgentsEditor's engine-derived sources failed. Without them this module does not link.\n{Errors}", Errors.Trim());
				}
			}
		}
		catch (System.Exception Ex)
		{
			Logger.LogWarning("Could not run gen_engine_derived.py to generate TempoAgentsEditor's engine-derived sources: {Message}", Ex.Message);
		}
	}
}
