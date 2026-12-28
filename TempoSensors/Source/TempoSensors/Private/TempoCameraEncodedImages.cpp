// Copyright Tempo Simulation, LLC. All Rights Reserved

#include "TempoCameraEncodedImages.h"

#include "TempoEncodeImage.h"
#include "TempoSensorsConstants.h"

#include "Async/ParallelFor.h"
#include "RenderGraphBuilder.h"
#include "RenderGraphUtils.h"
#include "RenderingThread.h"
#include "RHIGPUReadback.h"
#include "TextureResource.h"

FTempoCameraEncodedImages::~FTempoCameraEncodedImages()
{
	// As FTempoCameraExposureMeter's: the RHI keeps what the GPU still uses.
	for (const FPending& Entry : Pending)
	{
		delete Entry.Readback;
	}
	for (FRHIGPUBufferReadback* const Readback : FreeReadbacks)
	{
		delete Readback;
	}
}

void FTempoCameraEncodedImages::Enqueue(FTextureRenderTargetResource* Target, const FCapture& Capture, TArray<FEncodedImageRequest> Requests)
{
	NumPending.fetch_add(1);
	ENQUEUE_RENDER_COMMAND(TempoCameraEncodeImages)(
		[Self = AsShared(), Target, Capture, Requests = MoveTemp(Requests)](FRHICommandListImmediate& RHICmdList) mutable
		{
			TRACE_CPUPROFILER_EVENT_SCOPE(TempoCameraEncodeImages);
			FRHITexture* const Texture = Target ? Target->GetRenderTargetTexture() : nullptr;
			if (!Texture || Texture->GetSizeXY() != Capture.Size)
			{
				Self->NumPending.fetch_sub(1);
				return;
			}

			FRHIGPUBufferReadback* const Readback = Self->FreeReadbacks.IsEmpty()
				? new FRHIGPUBufferReadback(TEXT("TempoCameraEncodedImages")) : Self->FreeReadbacks.Pop(EAllowShrinking::No);
			const uint32 ImageBytes = Capture.Size.X * Capture.Size.Y * sizeof(FColor);
			const uint32 NumBytes = ImageBytes * Requests.Num();

			FRDGBuilder GraphBuilder(RHICmdList, RDG_EVENT_NAME("TempoCameraEncodeImages"));
			const FRDGTextureRef Input = RegisterExternalTexture(GraphBuilder, Texture, TEXT("TempoCameraEncodedImages.Input"));
			const FRDGBufferRef Buffer = GraphBuilder.CreateBuffer(FRDGBufferDesc::CreateByteAddressDesc(NumBytes), TEXT("TempoCameraEncodedImages.Output"));
			// The passes write different parts of it.
			const FRDGBufferUAVRef Output = GraphBuilder.CreateUAV(FRDGBufferUAVDesc(Buffer), ERDGUnorderedAccessViewFlags::SkipBarrier);
			for (int32 Index = 0; Index < Requests.Num(); ++Index)
			{
				const FEncodedImageRequest& Request = Requests[Index];
				FTempoEncodeImageParameters Parameters;
				switch (Request.Kind)
				{
				case ETempoEncodedImageKind::Color: Parameters.Kind = ETempoEncodeImageKind::Color; break;
				case ETempoEncodedImageKind::Depth: Parameters.Kind = ETempoEncodeImageKind::Depth; break;
				case ETempoEncodedImageKind::Label: Parameters.Kind = ETempoEncodeImageKind::Label; break;
				}
				Parameters.bInputHasDepth = Capture.bHasDepth;
				Parameters.MaxDepthCode = GTempoCamera_Max_Depth_Code;
				Parameters.MinDepth = Capture.MinDepth;
				Parameters.MaxDepth = Capture.MaxDepth;
				Parameters.DepthRange = Request.DepthRangeMeters * 100.0f;
				Parameters.LabelMap = Request.LabelMap;
				Parameters.OutputOffset = Index * ImageBytes;
				AddTempoEncodeImagePass(GraphBuilder, GMaxRHIFeatureLevel, Input, Parameters, Output);
			}
			AddEnqueueCopyPass(GraphBuilder, Readback, Buffer, NumBytes);
			GraphBuilder.Execute();

			Self->Pending.Add({ Readback, Capture, MoveTemp(Requests) });
		});
}

void FTempoCameraEncodedImages::Answer_RenderThread(FRHICommandListImmediate& RHICmdList, bool bWait)
{
	check(IsInRenderingThread());
	if (Pending.IsEmpty())
	{
		return;
	}
	if (bWait)
	{
		// A fence wait does not submit what it waits for.
		RHICmdList.ImmediateFlush(EImmediateFlushType::FlushRHIThread, ERHISubmitFlags::SubmitToGPU);
	}
	int32 NumDone = 0;
	for (; NumDone < Pending.Num(); ++NumDone)
	{
		FPending& Entry = Pending[NumDone];
		if (!Entry.Readback->IsReady())
		{
			if (!bWait)
			{
				break;
			}
			TRACE_CPUPROFILER_EVENT_SCOPE(TempoCameraEncodedImagesWait);
			Entry.Readback->Wait(RHICmdList, FRHIGPUMask::All());
		}

		TRACE_CPUPROFILER_EVENT_SCOPE(TempoCameraEncodedImagesRespond);
		const FIntPoint Size = Entry.Capture.Size;
		const int32 NumPixels = Size.X * Size.Y;
		if (const FColor* const Pixels = static_cast<const FColor*>(Entry.Readback->Lock(NumPixels * sizeof(FColor) * Entry.Requests.Num())))
		{
			// Each copies a whole image, so side by side.
			ParallelFor(TEXT("TempoCameraEncodedImages"), Entry.Requests.Num(), 1, [&Entry, Size, NumPixels, Pixels](int32 Index)
			{
				FTempoEncodedImage Image;
				Image.Header = Entry.Capture.Header;
				Image.Width = Size.X;
				Image.Height = Size.Y;
				Image.Pixels = TConstArrayView<FColor>(Pixels + static_cast<int64>(Index) * NumPixels, NumPixels);
				Entry.Requests[Index].Respond(Image, FTempoMeasurementStatus());
			});
		}
		Entry.Readback->Unlock();
		FreeReadbacks.Add(Entry.Readback);
		NumPending.fetch_sub(1);
	}
	Pending.RemoveAt(0, NumDone, EAllowShrinking::No);
}
