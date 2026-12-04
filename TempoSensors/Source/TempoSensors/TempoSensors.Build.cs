// Copyright Tempo Simulation, LLC. All Rights Reserved

using System.IO;
using UnrealBuildTool;

public class TempoSensors : TempoModuleRules
{
	public TempoSensors(ReadOnlyTargetRules Target) : base(Target)
	{
		PCHUsage = ModuleRules.PCHUsageMode.UseExplicitOrSharedPCHs;

		// Hack to reach private members of FRayTracingScene in TempoSceneCaptureComponent.
		// See comment in UTempoSceneCaptureComponent::UpdateSceneCaptureContents.
		// Also needed in 5.6 to reach FSceneViewState::GetLastAverageSceneLuminance via downcast —
		// the method only became virtual on FSceneViewStateInterface in 5.7. See call site in
		// TempoCamera.cpp.
		PrivateIncludePaths.Add(Path.Combine(GetModuleDirectory("Renderer"), "Private"));
		PrivateIncludePaths.Add(Path.Combine(GetModuleDirectory("Renderer"), "Internal"));

		PublicDependencyModuleNames.AddRange(
			new string[]
			{
				// Unreal
				"Core",
				"Engine",
				// Tempo
				"TempoCore",
				// Global shaders (motion vector rewarp, lidar participating media). Separate module so
				// they load at PostConfigInit. Public because TempoMultiViewCapture.h, which TempoCamera.h
				// includes, exposes its types.
				"TempoSensorsShaders",
			}
		);

		PrivateDependencyModuleNames.AddRange(
			new string[]
			{
				// Unreal
				"CoreUObject",
				"DeveloperSettings",
				// The label table is exported as JSON for clients to edit and load back.
				// UDataTable's own JSON export is editor-only.
				"Json",
				"RenderCore",
				"RHI",
				"Slate",
				"SlateCore",
				// Niagara mesh renderers instance static meshes the labeler resolves labels from.
				"Niagara",
				// AVCodecs (H.264 video encoder for VideoFrame measurements). Vendor backends
				// (NVENC, VTCodecs, AMF, WMF) are loaded via TempoSensors.uplugin's plugin list.
				"AVCodecsCore",
				"AVCodecsCoreRHI",
			}
		);

		if (Target.Platform == UnrealTargetPlatform.Mac)
		{
			// CoreMedia, for the timestamps VideoToolbox puts on its packets (TempoCameraVideoEncoder.cpp).
			PublicFrameworks.Add("CoreMedia");
		}
	}
}
