// Copyright Tempo Simulation, LLC. All Rights Reserved

#pragma once

#include "TempoMeasurements.h"

#include "CoreMinimal.h"

#include <atomic>

class FRHICommandListImmediate;
class FRHIGPUBufferReadback;
class FTextureRenderTargetResource;

// Answers a camera's encoded image requests: the GPU writes each image as it will be sent, side by side in
// one buffer, and each request is handed its part of the mapped readback. Apart from the camera's queue of
// reads, which can evict one, or hold it for a stream that hasn't asked again: each of these requests is for
// one capture, and is answered from it.
class FTempoCameraEncodedImages : public TSharedFromThis<FTempoCameraEncodedImages, ESPMode::ThreadSafe>
{
public:
	struct FCapture
	{
		FIntPoint Size = FIntPoint::ZeroValue;
		FTempoMeasurementHeader Header;
		bool bHasDepth = false;
		// Centimeters.
		float MinDepth = 0.0f;
		float MaxDepth = 0.0f;
	};

	~FTempoCameraEncodedImages();

	// Game thread, once Target's draws are queued.
	void Enqueue(FTextureRenderTargetResource* Target, const FCapture& Capture, TArray<FEncodedImageRequest> Requests);

	// Whether any capture has yet to be answered.
	bool IsPending() const { return NumPending.load() > 0; }

	// Answers the captures the GPU has finished, oldest first, or with bWait all of them. Waiting submits
	// what is queued, so never from a callback that runs ahead of the frame's own submit.
	void Answer_RenderThread(FRHICommandListImmediate& RHICmdList, bool bWait);

private:
	struct FPending
	{
		FRHIGPUBufferReadback* Readback = nullptr;
		FCapture Capture;
		TArray<FEncodedImageRequest> Requests;
	};

	// Render thread.
	TArray<FPending> Pending;
	TArray<FRHIGPUBufferReadback*> FreeReadbacks;

	std::atomic<int32> NumPending = 0;
};
