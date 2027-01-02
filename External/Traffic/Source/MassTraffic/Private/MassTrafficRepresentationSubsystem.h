// Copyright Epic Games, Inc. All Rights Reserved.

#pragma once

#include "MassRepresentationFragments.h"
#include "Misc/EngineVersionComparison.h"

namespace UE::MassTraffic
{
	/** The fragment's representation subsystem, which UE 5.9 holds weakly and behind an accessor. */
	inline UMassRepresentationSubsystem* GetRepresentationSubsystem(const FMassRepresentationSubsystemSharedFragment& Fragment)
	{
#if UE_VERSION_OLDER_THAN(5, 9, 0)
		return Fragment.RepresentationSubsystem.Get();
#else
		return Fragment.GetRepresentationSubsystem();
#endif
	}
}
