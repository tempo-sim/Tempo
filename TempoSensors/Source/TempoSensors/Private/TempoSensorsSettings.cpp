// Copyright Tempo Simulation, LLC. All Rights Reserved

#include "TempoSensorsSettings.h"

#include "Engine/DataTable.h"
#include "UObject/UnrealType.h"

UTempoSensorsSettings::UTempoSensorsSettings()
{
	CategoryName = TEXT("Tempo");

	// Set default soft-asset paths in the constructor so the CDO carries them as its true
	// defaults — that's what Project Settings' "Reset to Default" snapshots and what
	// SaveConfig elides against. PostInitProperties below is a backstop for projects whose
	// DefaultPlugins.ini has stale `=None` entries that would otherwise null these out at
	// LoadConfig time.
	CameraPostProcessMaterialNoDepth = FSoftObjectPath(TEXT("/TempoSensors/Materials/M_TempoCamera_Distort_NoDepth.M_TempoCamera_Distort_NoDepth"));
	CameraPostProcessMaterialWithDepth = FSoftObjectPath(TEXT("/TempoSensors/Materials/M_TempoCamera_Distort_WithDepth.M_TempoCamera_Distort_WithDepth"));
	CameraPostProcessMaterialWithDepthDirect = FSoftObjectPath(TEXT("/TempoSensors/Materials/M_TempoCamera_Distort_WithDepth_Direct.M_TempoCamera_Distort_WithDepth_Direct"));
	CameraStitchAuxMaterial = FSoftObjectPath(TEXT("/TempoSensors/Materials/M_TempoStitch_Aux.M_TempoStitch_Aux"));
	CameraStitchColorFeatherMaterial = FSoftObjectPath(TEXT("/TempoSensors/Materials/M_TempoStitch_ColorFeather.M_TempoStitch_ColorFeather"));
	CameraStitchMergeMaterialWithDepth = FSoftObjectPath(TEXT("/TempoSensors/Materials/M_TempoStitch_Merge_WithDepth.M_TempoStitch_Merge_WithDepth"));
	CameraStitchMergeMaterialNoDepth = FSoftObjectPath(TEXT("/TempoSensors/Materials/M_TempoStitch_Merge_NoDepth.M_TempoStitch_Merge_NoDepth"));
	CameraProxyTonemapMaterial = FSoftObjectPath(TEXT("/TempoSensors/Materials/M_TempoStitch_Proxy.M_TempoStitch_Proxy"));
	LidarPostProcessMaterial = FSoftObjectPath(TEXT("/TempoSensors/Materials/M_LidarPostProcess.M_LidarPostProcess"));
	LidarPostProcessMaterialWithColor = FSoftObjectPath(TEXT("/TempoSensors/Materials/M_LidarPostProcess_WithColor.M_LidarPostProcess_WithColor"));
}

void UTempoSensorsSettings::PostInitProperties()
{
	Super::PostInitProperties();

	// Restore defaults for any path that LoadConfig nulled out via a `=None` entry in
	// DefaultPlugins.ini. Constructor-set defaults handle the no-entry case; this handles
	// the explicit-None case (e.g., stale entries from older plugin versions).
	auto SetIfNull = [](TSoftObjectPtr<UMaterialInterface>& Ptr, const TCHAR* Path)
	{
		if (Ptr.IsNull())
		{
			Ptr = FSoftObjectPath(Path);
		}
	};

	SetIfNull(CameraPostProcessMaterialNoDepth, TEXT("/TempoSensors/Materials/M_TempoCamera_Distort_NoDepth.M_TempoCamera_Distort_NoDepth"));
	SetIfNull(CameraPostProcessMaterialWithDepth, TEXT("/TempoSensors/Materials/M_TempoCamera_Distort_WithDepth.M_TempoCamera_Distort_WithDepth"));
	SetIfNull(CameraPostProcessMaterialWithDepthDirect, TEXT("/TempoSensors/Materials/M_TempoCamera_Distort_WithDepth_Direct.M_TempoCamera_Distort_WithDepth_Direct"));
	SetIfNull(CameraStitchAuxMaterial, TEXT("/TempoSensors/Materials/M_TempoStitch_Aux.M_TempoStitch_Aux"));
	SetIfNull(CameraStitchColorFeatherMaterial, TEXT("/TempoSensors/Materials/M_TempoStitch_ColorFeather.M_TempoStitch_ColorFeather"));
	SetIfNull(CameraStitchMergeMaterialWithDepth, TEXT("/TempoSensors/Materials/M_TempoStitch_Merge_WithDepth.M_TempoStitch_Merge_WithDepth"));
	SetIfNull(CameraStitchMergeMaterialNoDepth, TEXT("/TempoSensors/Materials/M_TempoStitch_Merge_NoDepth.M_TempoStitch_Merge_NoDepth"));
	SetIfNull(CameraProxyTonemapMaterial, TEXT("/TempoSensors/Materials/M_TempoStitch_Proxy.M_TempoStitch_Proxy"));
	SetIfNull(LidarPostProcessMaterial, TEXT("/TempoSensors/Materials/M_LidarPostProcess.M_LidarPostProcess"));
	SetIfNull(LidarPostProcessMaterialWithColor, TEXT("/TempoSensors/Materials/M_LidarPostProcess_WithColor.M_LidarPostProcess_WithColor"));

#if WITH_EDITOR
	// The cooker only cooks soft references it has been told about. FSoftObjectPath::ImportTextItem reports
	// each path it reads from config to GRedirectCollector, and the cooker seeds its requests from that, so a
	// path set in DefaultPlugins.ini gets its package cooked. Paths assigned from C++ (the constructor
	// defaults and the fallbacks above) never pass through ImportTextItem, so nothing would cook the
	// plugin's materials and a packaged build would fail to load them. Report every soft reference this
	// object holds, whatever its source, the same way a config-loaded one is reported.
	for (TFieldIterator<FSoftObjectProperty> It(GetClass()); It; ++It)
	{
		It->GetPropertyValue_InContainer(this).ToSoftObjectPath().PostLoadPath(nullptr);
	}
#endif
}

void UTempoSensorsSettings::SetRuntimeSemanticLabelTable(UDataTable* SemanticLabelTableIn)
{
	if (RuntimeSemanticLabelTable == SemanticLabelTableIn)
	{
		return;
	}

	// The table is held by this CDO, and in a cooked build a native class's CDO is in the GC's
	// disregard set: its references are never traced, so they keep nothing alive, and GC
	// verification fatals on one that points at an unrooted object. A table loaded at runtime is a
	// fresh transient object nothing else holds, so root it for as long as it is installed, and
	// release the one it replaces.
	if (RuntimeSemanticLabelTable)
	{
		RuntimeSemanticLabelTable->RemoveFromRoot();
	}
	if (SemanticLabelTableIn)
	{
		SemanticLabelTableIn->AddToRoot();
	}
	RuntimeSemanticLabelTable = SemanticLabelTableIn;

	TempoSensorsLabelSettingsChangedEvent.Broadcast();
	// The overridable/overriding row names are unchanged, but the rows they name now live in a
	// different table and may resolve to different label IDs.
	TempoSensorsLabelOverridesChangedEvent.Broadcast();
}

void UTempoSensorsSettings::SetLabelType(ELabelType LabelTypeIn)
{
	if (LabelType == LabelTypeIn)
	{
		return;
	}

	LabelType = LabelTypeIn;

	TempoSensorsLabelSettingsChangedEvent.Broadcast();
}

void UTempoSensorsSettings::SetGloballyUniqueInstanceLabels(bool bGloballyUniqueInstanceLabelsIn)
{
	// Read live by the labeler as objects go away, so this only governs objects destroyed from here
	// on. Instance IDs already reclaimed stay reclaimed.
	bGloballyUniqueInstanceLabels = bGloballyUniqueInstanceLabelsIn;
}

void UTempoSensorsSettings::SetInstantaneouslyUniqueInstanceLabels(bool bInstantaneouslyUniqueInstanceLabelsIn)
{
	bInstantaneouslyUniqueInstanceLabels = bInstantaneouslyUniqueInstanceLabelsIn;
}

void UTempoSensorsSettings::SetLabelRowNameOverrides(FName OverridableLabelRowNameIn, FName OverridingLabelRowNameIn)
{
	if (OverridableLabelRowName == OverridableLabelRowNameIn && OverridingLabelRowName == OverridingLabelRowNameIn)
	{
		return;
	}

	OverridableLabelRowName = OverridableLabelRowNameIn;
	OverridingLabelRowName = OverridingLabelRowNameIn;

	TempoSensorsLabelOverridesChangedEvent.Broadcast();
}

void UTempoSensorsSettings::SetPipelinedRendering(bool bPipelinedRenderingIn)
{
	// Read live everywhere it matters (the FixedStep readback barrier), so no listeners to notify.
	bPipelinedRendering = bPipelinedRenderingIn;
}

void UTempoSensorsSettings::SetMaxCamerasPerViewFamily(int32 MaxCamerasPerViewFamilyIn)
{
	// Read at every frame's captures, so no listeners to notify.
	MaxCamerasPerViewFamily = FMath::Clamp(MaxCamerasPerViewFamilyIn, 0, MaxCamerasPerViewFamilyLimit);
}

void UTempoSensorsSettings::SetMaxTiledCamerasPerViewFamily(int32 MaxTiledCamerasPerViewFamilyIn)
{
	// Read at every frame's captures, so no listeners to notify.
	MaxTiledCamerasPerViewFamily = FMath::Clamp(MaxTiledCamerasPerViewFamilyIn, 0, MaxCamerasPerViewFamilyLimit);
}

void UTempoSensorsSettings::SetMaxGroupedCameraSeparation(double MaxGroupedCameraSeparationIn)
{
	// Read at every frame's captures, so no listeners to notify.
	MaxGroupedCameraSeparation = FMath::Max(MaxGroupedCameraSeparationIn, 0.0);
}

#if WITH_EDITOR
FText UTempoSensorsSettings::GetSectionText() const
{
	return FText::FromString(FString(TEXT("Sensors")));
}
#endif

#if WITH_EDITOR
void UTempoSensorsSettings::PostEditChangeProperty(FPropertyChangedEvent& PropertyChangedEvent)
{
	Super::PostEditChangeProperty(PropertyChangedEvent);

	if (!PropertyChangedEvent.Property)
	{
		return;
	}

	const FName PropertyChangedName = PropertyChangedEvent.Property->GetFName();
	if (PropertyChangedName == GET_MEMBER_NAME_CHECKED(UTempoSensorsSettings, LabelType)
		|| PropertyChangedName == GET_MEMBER_NAME_CHECKED(UTempoSensorsSettings, SemanticLabelTable))
	{
		TempoSensorsLabelSettingsChangedEvent.Broadcast();
	}
	if (PropertyChangedName == GET_MEMBER_NAME_CHECKED(UTempoSensorsSettings, SemanticLabelTable)
		|| PropertyChangedName == GET_MEMBER_NAME_CHECKED(UTempoSensorsSettings, OverridableLabelRowName)
		|| PropertyChangedName == GET_MEMBER_NAME_CHECKED(UTempoSensorsSettings, OverridingLabelRowName))
	{
		TempoSensorsLabelOverridesChangedEvent.Broadcast();
	}
}
#endif
