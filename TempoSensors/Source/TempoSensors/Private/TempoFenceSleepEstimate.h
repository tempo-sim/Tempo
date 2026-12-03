// Copyright Tempo Simulation, LLC. All Rights Reserved

#pragma once

#include "CoreMinimal.h"

// How long after its handover a sensor's render fence has been signalling, and so how long the
// readback watcher may sleep before waiting on the next one. The watcher can't see a fence signal
// while it sleeps, so a sleep that ran past the signal gives no measurement, only an upper bound.
struct FTempoFenceSleepEstimate
{
	// How long before the estimate the sleep ends, so a fence that signals a little early is still
	// waited for rather than slept through.
	static constexpr double SpinMargin = 0.0005;

	// How far a longer measurement raises the estimate: a fraction of the difference per read.
	static constexpr double Rise = 0.02;

	// What an overslept read multiplies the estimate by.
	static constexpr double OversleptShrink = 0.5;

	// Seconds after the handover to sleep until. Zero: don't sleep.
	double SleepUntil() const { return FMath::Max(Seconds - SpinMargin, 0.0); }

	// The wait blocked, so SignalledAfter is when the fence signalled.
	void Measured(double SignalledAfter)
	{
		Seconds = (Seconds <= 0.0 || SignalledAfter < Seconds)
			? SignalledAfter
			: Seconds + (SignalledAfter - Seconds) * Rise;
	}

	// The fence had signalled by the time the sleep ended.
	void Overslept() { Seconds *= OversleptShrink; }

	double Seconds = 0.0;
};
