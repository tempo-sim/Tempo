// Copyright Tempo Simulation, LLC. All Rights Reserved

#pragma once

#include "TempoMeasurements.h"

#include "CoreMinimal.h"

// Which scan may answer a lidar's request.
namespace TempoLidarRequests
{
	inline bool NeedsMaterials(const FLidarScanRequest& Request)
	{
		return !Request.bExcludeReflectivities || !Request.bExcludeLabels || Request.bIncludeColor;
	}

	// Take from Pending the requests that a read with ReadSequenceId may answer, in order. The rest stay
	// pending, for a later scan: those made after this one was captured (see FLidarScanRequest::MinSequenceId),
	// and those that want what it was rendered without.
	inline TArray<FLidarScanRequest> TakeRequestsAnsweredBy(TArray<FLidarScanRequest>& Pending, int32 ReadSequenceId, bool bLabelsRendered, bool bDepthOnly)
	{
		TArray<FLidarScanRequest> Answered;
		TArray<FLidarScanRequest> Waiting;
		for (FLidarScanRequest& Request : Pending)
		{
			const bool bHasWhatItNeeds = bLabelsRendered || (bDepthOnly ? !NeedsMaterials(Request) : Request.bExcludeLabels);
			if (bHasWhatItNeeds && Request.MinSequenceId <= ReadSequenceId)
			{
				Answered.Add(MoveTemp(Request));
			}
			else
			{
				Waiting.Add(MoveTemp(Request));
			}
		}
		Pending = MoveTemp(Waiting);
		return Answered;
	}
}
