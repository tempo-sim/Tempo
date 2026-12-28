// Copyright Tempo Simulation, LLC. All Rights Reserved

#include "TempoCarlaBridgeSettings.h"

#include "Misc/CommandLine.h"
#include "Misc/Parse.h"

#if WITH_EDITOR
FText UTempoCarlaBridgeSettings::GetSectionText() const
{
	return FText::FromString(FString(TEXT("Tempo Carla Bridge")));
}
#endif

bool UTempoCarlaBridgeSettings::GetReplaceCarlaSensors() const
{
	return bReplaceCarlaSensors || FParse::Param(FCommandLine::Get(), TEXT("TempoCarlaReplaceSensors"));
}
