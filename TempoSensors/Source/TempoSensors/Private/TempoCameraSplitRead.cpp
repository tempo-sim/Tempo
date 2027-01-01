// Copyright Tempo Simulation, LLC. All Rights Reserved

#include "TempoCameraSplitRead.h"

#include "TempoReadbackWatcher.h"
#include "TempoSensors.h"
#include "TempoSensorsConstants.h"
#include "TempoSplitImage.h"

#include "Misc/ScopeLock.h"
#include "RenderGraphBuilder.h"
#include "RenderGraphUtils.h"
#include "RenderingThread.h"
#include "TextureResource.h"

BEGIN_SHADER_PARAMETER_STRUCT(FTempoCameraSplitCopyParameters, )
	RDG_BUFFER_ACCESS(Source, ERHIAccess::CopySrc)
END_SHADER_PARAMETER_STRUCT()

FStagingBufferRHIRef FTempoCameraSplitBuffers::Acquire()
{
	{
		FScopeLock Lock(&Mutex);
		if (!Free.IsEmpty())
		{
			return Free.Pop(EAllowShrinking::No);
		}
	}
	return RHICreateStagingBuffer();
}

void FTempoCameraSplitBuffers::Release(FStagingBufferRHIRef Buffer)
{
	FScopeLock Lock(&Mutex);
	Free.Add(MoveTemp(Buffer));
}

FTempoCameraSplitRead::FTempoCameraSplitRead(const FIntPoint& ImageSizeIn, int32 SequenceIdIn, double CaptureTimeIn, const FString& OwnerNameIn,
	const FString& SensorNameIn, const FTransform& SensorTransformIn, const FImages& ImagesIn, const TSharedRef<FTempoCameraSplitBuffers>& BuffersIn)
	: FTextureRead(ImageSizeIn, SequenceIdIn, CaptureTimeIn, OwnerNameIn, SensorNameIn, SensorTransformIn), Images(ImagesIn), Buffers(BuffersIn)
{
	const uint32 NumPixels = Align(static_cast<uint32>(ImageSize.X) * ImageSize.Y, 4u);
	auto AddImage = [this, NumPixels](bool bWanted, uint32 BytesPerPixel, uint32& Offset)
	{
		if (bWanted)
		{
			Offset = NumBytes;
			NumBytes += NumPixels * BytesPerPixel;
		}
	};
	AddImage(Images.bDepth, sizeof(float), DepthOffset);
	AddImage(Images.bColor, 3, ColorOffset);
	AddImage(Images.bLabel, 1, LabelOffset);
}

FTempoCameraSplitRead::~FTempoCameraSplitRead()
{
	if (Data)
	{
		GDynamicRHI->RHIUnlockStagingBuffer(Buffer);
	}
	if (Buffer)
	{
		Buffers->Release(MoveTemp(Buffer));
	}
}

void FTempoCameraSplitRead::EnqueueSplit(const TSharedRef<FTempoCameraSplitRead>& Read, FTextureRenderTargetResource* Source)
{
	ENQUEUE_RENDER_COMMAND(TempoCameraSplit)(
		[Read, Source](FRHICommandListImmediate& RHICmdList)
		{
			Read->Split_RenderThread(RHICmdList, Source);
		});
}

void FTempoCameraSplitRead::Split_RenderThread(FRHICommandListImmediate& RHICmdList, FTextureRenderTargetResource* Source)
{
	TRACE_CPUPROFILER_EVENT_SCOPE(TempoCameraSplit);
	check(IsInRenderingThread());

	const FGPUFenceRHIRef Fence = RHICreateGPUFence(TEXT("TempoCameraSplitFence"));
	FRHITexture* const Texture = Source->GetRenderTargetTexture();
	if (Texture && Texture->GetSizeXY() == ImageSize)
	{
		Buffer = Buffers->Acquire();

		FRDGBuilder GraphBuilder(RHICmdList, RDG_EVENT_NAME("TempoCameraSplit"));
		const FRDGBufferRef Output = GraphBuilder.CreateBuffer(FRDGBufferDesc::CreateByteAddressDesc(NumBytes), TEXT("TempoCameraSplit.Output"));
		FTempoSplitImageParameters Parameters;
		Parameters.bInputHasDepth = Images.bPackedDepth;
		Parameters.bColorIsBGR = Images.ColorFormat == ETempoColorFormat::BGR8;
		Parameters.ColorOffset = ColorOffset;
		Parameters.LabelOffset = LabelOffset;
		Parameters.DepthOffset = DepthOffset;
		Parameters.MaxDepthCode = GTempoCamera_Max_Depth_Code;
		Parameters.MinDepth = Images.MinDepth;
		Parameters.MaxDepth = Images.MaxDepth;
		AddTempoSplitImagePass(GraphBuilder, GMaxRHIFeatureLevel, RegisterExternalTexture(GraphBuilder, Texture, TEXT("TempoCameraSplit.Input")), Parameters, GraphBuilder.CreateUAV(Output));

		FTempoCameraSplitCopyParameters* const CopyParameters = GraphBuilder.AllocParameters<FTempoCameraSplitCopyParameters>();
		CopyParameters->Source = Output;
		GraphBuilder.AddPass(RDG_EVENT_NAME("TempoCameraSplitCopy"), CopyParameters, ERDGPassFlags::Readback,
			[Output, Fence, Staging = Buffer, Size = NumBytes](FRDGAsyncTask, FRHICommandList& PassCmdList)
			{
				PassCmdList.CopyToStagingBuffer(Output->GetRHI(), Staging, 0, Size);
				PassCmdList.WriteGPUFence(Fence);
			});
		GraphBuilder.Execute();
	}
	else
	{
		// The read finds no buffer, and answers with a blank image.
		RHICmdList.WriteGPUFence(Fence);
	}
	RenderFence = Fence;

	if (FTempoReadbackWatcher::IsActive())
	{
		FTempoReadbackWatcher::Watch(AsShared());
	}
}

void FTempoCameraSplitRead::Read()
{
	TRACE_CPUPROFILER_EVENT_SCOPE(TempoCameraSplitRead);
	check(IsInRenderingThread() || FTempoReadbackWatcher::IsInWatcherThread());

	// As TTextureReadBase's.
	enum FTextureRead::State Expected = FTextureRead::State::EAwaitingRender;
	if (!State.CompareExchange(Expected, FTextureRead::State::EReading))
	{
		return;
	}

	if (RenderFence.IsValid() && !RenderFence->Poll())
	{
		// Only a blocking read, which is the render thread's, gets here before the fence has signalled. The
		// fence's wait does not submit what it waits for.
		TRACE_CPUPROFILER_EVENT_SCOPE(TempoCameraSplitReadWait);
		FRHICommandListImmediate& RHICmdList = FRHICommandListImmediate::Get();
		RHICmdList.ImmediateFlush(EImmediateFlushType::FlushRHIThread, ERHISubmitFlags::SubmitToGPU);
		RenderFence->Wait(RHICmdList, FRHIGPUMask::All());
	}
	if (Buffer)
	{
		// The fence has signalled, so this neither waits nor needs the command list.
		Data = static_cast<const uint8*>(GDynamicRHI->RHILockStagingBuffer(Buffer, RenderFence, 0, NumBytes));
	}
	if (!Data)
	{
		UE_LOG(LogTempoSensors, Warning, TEXT("Could not read back an image of %s/%s. Sending a blank one."), *OwnerName, *SensorName);
	}
	if (Packed)
	{
		Packed->Read();
		Packed->BlockUntilReadComplete();
	}

	State = State::EReadComplete;
}
