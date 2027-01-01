// Copyright Tempo Simulation, LLC. All Rights Reserved

#pragma once

#include "TempoMeasurements.h"
#include "TempoSceneCaptureComponent2D.h"

#include "CoreMinimal.h"

// A camera's readback buffers, reused from capture to capture. Thread safe.
class FTempoCameraSplitBuffers
{
public:
	FStagingBufferRHIRef Acquire();
	void Release(FStagingBufferRHIRef Buffer);

private:
	FCriticalSection Mutex;
	TArray<FStagingBufferRHIRef> Free;
};

// A read of the images a client is sent, which the GPU has already split out of the camera's packed image.
// It leaves them where the GPU wrote them: they are copied once, into the messages that answer it.
struct FTempoCameraSplitRead : FTextureRead
{
	struct FImages
	{
		bool bColor = false;
		bool bLabel = false;
		bool bDepth = false;
		// RGB8 or BGR8.
		ETempoColorFormat ColorFormat = ETempoColorFormat::BGR8;
		// Whether the camera's packed image has depth, wanted or not.
		bool bPackedDepth = false;
		// Centimeters.
		float MinDepth = 0.0f;
		float MaxDepth = 0.0f;
	};

	FTempoCameraSplitRead(const FIntPoint& ImageSizeIn, int32 SequenceIdIn, double CaptureTimeIn, const FString& OwnerNameIn,
		const FString& SensorNameIn, const FTransform& SensorTransformIn, const FImages& ImagesIn, const TSharedRef<FTempoCameraSplitBuffers>& BuffersIn);
	virtual ~FTempoCameraSplitRead() override;

	virtual FName GetType() const override { return TEXT("Split"); }
	virtual void Read() override;

	// Game thread, once Source's draws are queued. The split, its copy and RenderFence, in place of
	// EnqueueStagingCopy.
	static void EnqueueSplit(const TSharedRef<FTempoCameraSplitRead>& Read, FTextureRenderTargetResource* Source);

	// Once the read is complete. Null for an image the read doesn't have, or if the read failed.
	const uint8* GetColor() const { return GetImage(ColorOffset); }
	const uint8* GetLabels() const { return GetImage(LabelOffset); }
	const uint8* GetDepths() const { return GetImage(DepthOffset); }

	const FImages Images;

	// For checking the split: the packed image of the same capture, read with this.
	TSharedPtr<FTextureRead> Packed;

private:
	void Split_RenderThread(FRHICommandListImmediate& RHICmdList, FTextureRenderTargetResource* Source);
	const uint8* GetImage(uint32 Offset) const { return Data && Offset != MAX_uint32 ? Data + Offset : nullptr; }

	TSharedRef<FTempoCameraSplitBuffers> Buffers;
	FStagingBufferRHIRef Buffer;
	uint32 ColorOffset = MAX_uint32;
	uint32 LabelOffset = MAX_uint32;
	uint32 DepthOffset = MAX_uint32;
	uint32 NumBytes = 0;
	const uint8* Data = nullptr;
};
